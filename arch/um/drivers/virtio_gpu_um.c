// SPDX-License-Identifier: GPL-2.0
/*
 * A virtio-gpu device inside the UML kernel, shown on the VNC display.
 *
 * The guest's driver is the upstream one (drivers/gpu/drm/virtio): it
 * gives /dev/dri/card0 and renderD128, and talks to this device over two
 * virtqueues, as it would to QEMU's.  Both ends live in the kernel, so
 * there is no host process or socket between them:
 *
 *  - the transport (virtio_config_ops) keeps the config space, status and
 *    features in memory, and creates split virtqueues in guest memory;
 *  - a notification queues work on an ordered workqueue, which reads the
 *    queues as the device would (descriptors hold physical addresses: the
 *    device does not offer VIRTIO_F_ACCESS_PLATFORM, so the driver does
 *    not use the DMA API), carries out the commands, puts the replies in
 *    the used ring and calls the driver's callback;
 *  - the scanout is copied into the VNC server's screen (vnc_kern.h), and
 *    the cursor plane's image goes to VNC clients as a cursor shape.
 *
 * Only the 2D commands exist so far: resources whose contents are guest
 * memory (attached backing), a scanout, flushes, and a cursor.  A 2D
 * resource's "host" copy is its backing itself: TRANSFER_TO_HOST_2D does
 * nothing, and a flush copies from the backing to the screen (a guest that
 * draws between transfer and flush shows the newer picture, which no
 * guest can tell from a host that copied later).
 *
 * Size: the display's preferred mode is the size of the VNC screen, or the
 * size a VNC client last asked for, which raises a display event.  As with
 * vnc_kern.c's own display, while such a request is new (until it is set,
 * or VGPU_SWITCH_TIMEOUT) the EDID offers that mode alone, so that the
 * compositor takes it; then the usual modes again.
 */
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <uapi/linux/virtio_gpu.h>
#include <uapi/linux/virtio_ids.h>
#include "vnc_user.h"
#include "vnc_kern.h"

#define VGPU_NAME		"uml-virtio-gpu"
#define VGPU_QUEUE_SIZE		256
/* the largest request (command and data) taken */
#define VGPU_MAX_REQUEST	(1 << 20)
#define VGPU_MAX_DIM		16384
#define VGPU_SWITCH_TIMEOUT	(10 * HZ)
#define VGPU_EDID_SIZE		128
/* the largest of the usual modes offered, as vnc_kern.c's */
#define VGPU_LIST_WIDTH		3840
#define VGPU_LIST_HEIGHT	2400

struct vgpu_resource {
	u32 format, width, height;
	struct page **pages;	/* the backing, */
	unsigned int npages;
	void *vaddr;		/* mapped */
	size_t size;
};

struct vgpu_queue {
	struct virtqueue *vq;
	u16 last_avail, used_idx;	/* the device's own */
};

/* a request: its device-readable part copied, its writable part's places */
#define VGPU_MAX_IN	8
struct vgpu_chain {
	u16 head;
	size_t out_len;
	int nin;
	void *in[VGPU_MAX_IN];
	u32 in_len[VGPU_MAX_IN];
};

struct vgpu {
	struct virtio_device vdev;
	u8 status;
	struct vgpu_queue queue[2];	/* control, cursor */
	struct workqueue_struct *wq;
	struct work_struct work;
	struct delayed_work restore_work;

	spinlock_t lock;		/* these: */
	struct virtio_gpu_config config;
	int pref_width, pref_height;	/* the preferred mode */
	bool switching;			/* the EDID offers it alone */

	/* the worker's own */
	struct xarray resources;
	u32 scanout_id;			/* the resource shown, or 0 */
	struct virtio_gpu_rect scanout;	/* the part of it */
	void *screen;			/* VNC's */
	int width, height;		/* the screen's size */
	void *req;			/* the request being carried out */
	union {
		struct virtio_gpu_ctrl_hdr hdr;
		struct virtio_gpu_resp_display_info display_info;
		struct virtio_gpu_resp_edid edid;
	} resp;
	u32 cursor[VNC_CURSOR_MAX * VNC_CURSOR_MAX];
};

static inline struct vgpu *to_vgpu(struct virtio_device *vdev)
{
	return container_of(vdev, struct vgpu, vdev);
}

/* ---- EDID ---- */

/* the timing of a w x h mode, as vnc_kern.c's: 60 Hz, or 30 if too fast */
static void vgpu_put_dtd(u8 *d, int w, int h, int wmm, int hmm)
{
	int hb = 160, hso = 48, hsw = 32, vb = 23, vso = 3, vsw = 6;
	u32 clock = (w + hb) * (h + vb) * 60 / 10000;	/* 10 kHz units */

	if (clock > 0xffff)
		clock /= 2;
	d[0] = clock;
	d[1] = clock >> 8;
	d[2] = w;
	d[3] = hb;
	d[4] = (w >> 8) << 4 | hb >> 8;
	d[5] = h;
	d[6] = vb;
	d[7] = (h >> 8) << 4 | vb >> 8;
	d[8] = hso;
	d[9] = hsw;
	d[10] = vso << 4 | vsw;
	d[11] = (hso >> 8) << 6 | (hsw >> 8) << 4 | (vso >> 4) << 2 | vsw >> 4;
	d[12] = wmm;
	d[13] = hmm;
	d[14] = (wmm >> 8) << 4 | hmm >> 8;
	d[17] = 0x1e;	/* digital separate sync, both positive */
}

/*
 * EDID 1.4 for a monitor whose preferred mode is w x h at 96 dpi.  Unless
 * "alone", it is a continuous-frequency monitor with range limits wide
 * enough for the usual modes, and a second timing of the largest of them
 * (VGPU_LIST_WIDTH x VGPU_LIST_HEIGHT): the kernel then infers the usual
 * modes up to that size.  0 if w x h cannot be written (wider or taller
 * than 4095).
 */
static int vgpu_edid(u8 *e, int w, int h, bool alone)
{
	static const u8 header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	/* sRGB's chromaticity */
	static const u8 srgb[10] = {
		0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54
	};
	int wmm = w * 254 / 960, hmm = h * 254 / 960, i;
	u8 *d, sum = 0;

	if (w > 4095 || h > 4095)
		return 0;
	memset(e, 0, VGPU_EDID_SIZE);
	memcpy(e, header, 8);
	e[8] = 0x55;		/* "UML" */
	e[9] = 0xac;
	e[10] = 1;		/* product */
	e[17] = 2026 - 1990;	/* year */
	e[18] = 1;		/* EDID 1.4 */
	e[19] = 4;
	e[20] = 0x80;		/* digital */
	e[21] = DIV_ROUND_CLOSEST(wmm, 10);
	e[22] = DIV_ROUND_CLOSEST(hmm, 10);
	e[23] = 120;		/* gamma 2.2 */
	/* sRGB, preferred mode native, continuous frequency */
	e[24] = 0x04 | 0x02 | (alone ? 0 : 0x01);
	memcpy(e + 25, srgb, sizeof(srgb));
	for (i = 38; i < 54; i++)
		e[i] = 1;	/* no standard timings */

	vgpu_put_dtd(e + 54, w, h, wmm, hmm);

	d = e + 72;		/* range limits, or a dummy */
	d[3] = alone ? 0x10 : 0xfd;
	if (!alone) {
		d[5] = 24;	/* 24-75 Hz */
		d[6] = 75;
		d[7] = 15;	/* 15-255 kHz */
		d[8] = 255;
		d[9] = 70;	/* 700 MHz */
		d[10] = 0;	/* default GTF */
		d[11] = 0x0a;
		memset(d + 12, 0x20, 6);
	}

	d = e + 90;		/* the name */
	d[3] = 0xfc;
	memcpy(d + 5, "UML VNC\n     ", 13);

	d = e + 108;		/* the largest of the usual modes, or a dummy */
	if (!alone && (w < VGPU_LIST_WIDTH || h < VGPU_LIST_HEIGHT))
		vgpu_put_dtd(d, VGPU_LIST_WIDTH, VGPU_LIST_HEIGHT, wmm, hmm);
	else
		d[3] = 0x10;

	for (i = 0; i < VGPU_EDID_SIZE - 1; i++)
		sum += e[i];
	e[VGPU_EDID_SIZE - 1] = -sum;
	return VGPU_EDID_SIZE;
}

/* ---- size requests ---- */

/* the config space says the display changed */
static void vgpu_display_event(struct vgpu *g)
{
	unsigned long flags;
	bool ok;

	spin_lock_irqsave(&g->lock, flags);
	g->config.events_read |= cpu_to_le32(VIRTIO_GPU_EVENT_DISPLAY);
	ok = g->status & VIRTIO_CONFIG_S_DRIVER_OK;
	spin_unlock_irqrestore(&g->lock, flags);
	if (ok)
		virtio_config_changed(&g->vdev);
}

/* a VNC client asks for w x h (from the IRQ) */
static void vgpu_request_size(void *data, int w, int h)
{
	struct vgpu *g = data;

	spin_lock(&g->lock);
	g->pref_width = w;
	g->pref_height = h;
	g->switching = true;
	spin_unlock(&g->lock);
	vgpu_display_event(g);
	mod_delayed_work(system_wq, &g->restore_work, VGPU_SWITCH_TIMEOUT);
}

static const struct vnc_display_ops vgpu_display_ops = {
	.request_size = vgpu_request_size,
};

/* the usual modes are back on offer */
static void vgpu_restore_work(struct work_struct *work)
{
	struct vgpu *g = container_of(to_delayed_work(work), struct vgpu,
				      restore_work);
	bool was;

	spin_lock_irq(&g->lock);
	was = g->switching;
	g->switching = false;
	spin_unlock_irq(&g->lock);
	if (was)
		vgpu_display_event(g);
}

/* ---- resources and the screen ---- */

static void vgpu_detach(struct vgpu_resource *res)
{
	if (res->vaddr)
		vunmap(res->vaddr);
	kvfree(res->pages);
	res->vaddr = NULL;
	res->pages = NULL;
	res->npages = 0;
	res->size = 0;
}

static void vgpu_free_resources(struct vgpu *g)
{
	struct vgpu_resource *res;
	unsigned long id;

	xa_for_each(&g->resources, id, res) {
		xa_erase(&g->resources, id);
		vgpu_detach(res);
		kfree(res);
	}
	g->scanout_id = 0;
}

static bool vgpu_format_ok(u32 format)
{
	/* XRGB8888 and ARGB8888 in memory order, as the screen's */
	return format == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM ||
	       format == VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
}

/* copy the part r (resource coordinates) of the scanout to the screen */
static void vgpu_show(struct vgpu *g, struct vgpu_resource *res,
		      const struct virtio_gpu_rect *r)
{
	const struct virtio_gpu_rect *s = &g->scanout;
	u32 x1 = max(r->x, s->x), y1 = max(r->y, s->y);
	u32 x2 = min(r->x + r->width, s->x + s->width);
	u32 y2 = min(r->y + r->height, s->y + s->height);
	size_t stride = (size_t)res->width * 4, len;
	u32 y;

	if (x1 >= x2 || y1 >= y2 || !res->vaddr || !vgpu_format_ok(res->format))
		return;
	if ((y2 - 1) * stride + x2 * 4 > res->size)
		return;
	len = (x2 - x1) * 4;
	for (y = y1; y < y2; y++)
		memcpy(g->screen + ((size_t)(y - s->y) * g->width +
				    x1 - s->x) * 4,
		       res->vaddr + y * stride + x1 * 4, len);
	vnc_display_damage(x1 - s->x, y1 - s->y, x2 - x1, y2 - y1);
}

/* ---- commands ---- */

#define NEED(type)						\
	do {							\
		if (len < sizeof(type))				\
			return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;	\
	} while (0)

static u32 vgpu_display_info(struct vgpu *g, size_t *rlen)
{
	struct virtio_gpu_resp_display_info *di = &g->resp.display_info;

	memset(di, 0, sizeof(*di));
	spin_lock_irq(&g->lock);
	di->pmodes[0].r.width = cpu_to_le32(g->pref_width);
	di->pmodes[0].r.height = cpu_to_le32(g->pref_height);
	spin_unlock_irq(&g->lock);
	di->pmodes[0].enabled = cpu_to_le32(1);
	*rlen = sizeof(*di);
	return VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
}

static u32 vgpu_get_edid(struct vgpu *g, size_t len, size_t *rlen)
{
	struct virtio_gpu_cmd_get_edid *cmd = g->req;
	struct virtio_gpu_resp_edid *re = &g->resp.edid;
	int w, h, size;
	bool alone;

	NEED(*cmd);
	if (le32_to_cpu(cmd->scanout))
		return VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
	spin_lock_irq(&g->lock);
	w = g->pref_width;
	h = g->pref_height;
	alone = g->switching;
	spin_unlock_irq(&g->lock);
	memset(re, 0, sizeof(*re));
	size = vgpu_edid(re->edid, w, h, alone);
	if (!size)
		return VIRTIO_GPU_RESP_ERR_UNSPEC;
	re->size = cpu_to_le32(size);
	*rlen = sizeof(*re);
	return VIRTIO_GPU_RESP_OK_EDID;
}

static u32 vgpu_create_2d(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_create_2d *cmd = g->req;
	struct vgpu_resource *res;
	u32 id;

	NEED(*cmd);
	id = le32_to_cpu(cmd->resource_id);
	if (!id || xa_load(&g->resources, id))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	res = kzalloc_obj(*res);
	if (!res)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	res->format = le32_to_cpu(cmd->format);
	res->width = le32_to_cpu(cmd->width);
	res->height = le32_to_cpu(cmd->height);
	if (!res->width || !res->height || res->width > VGPU_MAX_DIM ||
	    res->height > VGPU_MAX_DIM) {
		kfree(res);
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	}
	if (xa_err(xa_store(&g->resources, id, res, GFP_KERNEL))) {
		kfree(res);
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	}
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgpu_unref(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_unref *cmd = g->req;
	struct vgpu_resource *res;
	u32 id;

	NEED(*cmd);
	id = le32_to_cpu(cmd->resource_id);
	res = xa_erase(&g->resources, id);
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (g->scanout_id == id)
		g->scanout_id = 0;
	vgpu_detach(res);
	kfree(res);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

/* the backing: whole pages of guest memory, mapped as one */
static u32 vgpu_attach(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_attach_backing *cmd = g->req;
	struct virtio_gpu_mem_entry *ents = (void *)(cmd + 1);
	struct vgpu_resource *res;
	unsigned int n, i, npages = 0;
	struct page **pages;
	u64 size = 0;

	NEED(*cmd);
	res = xa_load(&g->resources, le32_to_cpu(cmd->resource_id));
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	n = le32_to_cpu(cmd->nr_entries);
	if (!n || n > (len - sizeof(*cmd)) / sizeof(*ents) || res->pages)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	for (i = 0; i < n; i++) {
		u64 addr = le64_to_cpu(ents[i].addr);
		u32 elen = le32_to_cpu(ents[i].length);

		if (!elen || !PAGE_ALIGNED(addr) ||
		    !pfn_valid(PHYS_PFN(addr)) ||
		    !pfn_valid(PHYS_PFN(addr + elen - 1)))
			return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
		npages += DIV_ROUND_UP(elen, PAGE_SIZE);
		size += elen;
	}
	pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	npages = 0;
	for (i = 0; i < n; i++) {
		unsigned long pfn = PHYS_PFN(le64_to_cpu(ents[i].addr));
		unsigned int k = DIV_ROUND_UP(le32_to_cpu(ents[i].length),
					      PAGE_SIZE);

		while (k--)
			pages[npages++] = pfn_to_page(pfn++);
	}
	res->vaddr = vmap(pages, npages, VM_MAP, PAGE_KERNEL);
	if (!res->vaddr) {
		kvfree(pages);
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	}
	res->pages = pages;
	res->npages = npages;
	res->size = size;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgpu_detach_backing(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_detach_backing *cmd = g->req;
	struct vgpu_resource *res;

	NEED(*cmd);
	res = xa_load(&g->resources, le32_to_cpu(cmd->resource_id));
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	vgpu_detach(res);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgpu_set_scanout(struct vgpu *g, size_t len)
{
	struct virtio_gpu_set_scanout *cmd = g->req;
	struct vgpu_resource *res;
	struct virtio_gpu_rect r;
	u32 id = le32_to_cpu(cmd->resource_id);
	bool restore;

	NEED(*cmd);
	if (le32_to_cpu(cmd->scanout_id))
		return VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
	if (!id) {
		g->scanout_id = 0;
		vnc_display_blank(1);
		return VIRTIO_GPU_RESP_OK_NODATA;
	}
	res = xa_load(&g->resources, id);
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	r.x = le32_to_cpu(cmd->r.x);
	r.y = le32_to_cpu(cmd->r.y);
	r.width = le32_to_cpu(cmd->r.width);
	r.height = le32_to_cpu(cmd->r.height);
	if (r.width < VNC_MIN_WIDTH || r.height < VNC_MIN_HEIGHT ||
	    r.width > VNC_MAX_WIDTH || r.height > VNC_MAX_HEIGHT ||
	    r.x > res->width || r.width > res->width - r.x ||
	    r.y > res->height || r.height > res->height - r.y)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	if (r.width != g->width || r.height != g->height) {
		vnc_display_set_size(r.width, r.height);
		g->width = r.width;
		g->height = r.height;
	}
	g->scanout_id = id;
	g->scanout = r;
	vnc_display_blank(0);
	vgpu_show(g, res, &r);

	/* the mode a client asked for is set: the usual ones come back */
	spin_lock_irq(&g->lock);
	restore = g->switching && r.width == g->pref_width &&
		  r.height == g->pref_height;
	spin_unlock_irq(&g->lock);
	if (restore)
		mod_delayed_work(system_wq, &g->restore_work, HZ);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgpu_transfer_2d(struct vgpu *g, size_t len)
{
	struct virtio_gpu_transfer_to_host_2d *cmd = g->req;

	NEED(*cmd);
	if (!xa_load(&g->resources, le32_to_cpu(cmd->resource_id)))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	return VIRTIO_GPU_RESP_OK_NODATA;	/* the backing is the copy */
}

static u32 vgpu_flush(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_flush *cmd = g->req;
	struct vgpu_resource *res;
	struct virtio_gpu_rect r;
	u32 id;

	NEED(*cmd);
	id = le32_to_cpu(cmd->resource_id);
	res = xa_load(&g->resources, id);
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (id != g->scanout_id)
		return VIRTIO_GPU_RESP_OK_NODATA;
	r.x = le32_to_cpu(cmd->r.x);
	r.y = le32_to_cpu(cmd->r.y);
	r.width = min(le32_to_cpu(cmd->r.width), (u32)VGPU_MAX_DIM);
	r.height = min(le32_to_cpu(cmd->r.height), (u32)VGPU_MAX_DIM);
	if (r.x < VGPU_MAX_DIM && r.y < VGPU_MAX_DIM)
		vgpu_show(g, res, &r);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgpu_command(struct vgpu *g, size_t len, size_t *rlen)
{
	struct virtio_gpu_ctrl_hdr *hdr = g->req;

	*rlen = sizeof(struct virtio_gpu_ctrl_hdr);
	if (len < sizeof(*hdr))
		return VIRTIO_GPU_RESP_ERR_UNSPEC;
	switch (le32_to_cpu(hdr->type)) {
	case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
		return vgpu_display_info(g, rlen);
	case VIRTIO_GPU_CMD_GET_EDID:
		return vgpu_get_edid(g, len, rlen);
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
		return vgpu_create_2d(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_UNREF:
		return vgpu_unref(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
		return vgpu_attach(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
		return vgpu_detach_backing(g, len);
	case VIRTIO_GPU_CMD_SET_SCANOUT:
		return vgpu_set_scanout(g, len);
	case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
		return vgpu_transfer_2d(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
		return vgpu_flush(g, len);
	}
	pr_warn_once(VGPU_NAME ": command %#x not supported\n",
		     le32_to_cpu(hdr->type));
	return VIRTIO_GPU_RESP_ERR_UNSPEC;
}

/* the cursor queue's commands, which have no reply */
static void vgpu_cursor_command(struct vgpu *g, size_t len)
{
	struct virtio_gpu_update_cursor *cmd = g->req;
	struct vgpu_resource *res;
	u32 id, w, h, y;

	if (len < sizeof(*cmd) ||
	    le32_to_cpu(cmd->hdr.type) != VIRTIO_GPU_CMD_UPDATE_CURSOR)
		return;	/* a move: VNC clients draw it at their pointer */
	id = le32_to_cpu(cmd->resource_id);
	res = id ? xa_load(&g->resources, id) : NULL;
	if (!res || !res->vaddr || !vgpu_format_ok(res->format)) {
		vnc_display_cursor(NULL, 0, 0, 0, 0);
		return;
	}
	w = min(res->width, (u32)VNC_CURSOR_MAX);
	h = min(res->height, (u32)VNC_CURSOR_MAX);
	if ((size_t)res->width * 4 * h > res->size)
		return;
	for (y = 0; y < h; y++)
		memcpy(g->cursor + y * w, res->vaddr + y * res->width * 4,
		       w * 4);
	vnc_display_cursor(g->cursor, w, h, le32_to_cpu(cmd->hot_x),
			   le32_to_cpu(cmd->hot_y));
}

/* ---- the device's side of the virtqueues ---- */

static void *vgpu_phys(u64 addr, u32 len)
{
	if (!len || addr + len < addr || !pfn_valid(PHYS_PFN(addr)) ||
	    !pfn_valid(PHYS_PFN(addr + len - 1)))
		return NULL;
	return __va(addr);
}

/*
 * The next request on q: its readable part copied to g->req, the places
 * of its writable part noted.  0 if there is none, 1 if there is, a
 * negative errno if it is malformed (it is then answered with nothing).
 */
static int vgpu_pop(struct vgpu *g, struct vgpu_queue *q,
		    struct vgpu_chain *ch)
{
	const struct vring *vr = virtqueue_get_vring(q->vq);
	u16 avail, i;
	unsigned int n;

	avail = le16_to_cpu((__force __le16)smp_load_acquire(&vr->avail->idx));
	if (avail == q->last_avail)
		return 0;
	ch->head = le16_to_cpu((__force __le16)
			       READ_ONCE(vr->avail->ring[q->last_avail % vr->num]));
	q->last_avail++;
	ch->out_len = 0;
	ch->nin = 0;
	if (ch->head >= vr->num)
		return -EINVAL;
	for (i = ch->head, n = 0; n < vr->num; n++) {
		const struct vring_desc *d = &vr->desc[i];
		u64 addr = le64_to_cpu((__force __le64)d->addr);
		u32 len = le32_to_cpu((__force __le32)d->len);
		u16 flags = le16_to_cpu((__force __le16)d->flags);
		void *p = vgpu_phys(addr, len);

		if (!p)
			return -EFAULT;
		if (flags & VRING_DESC_F_WRITE) {
			if (ch->nin == VGPU_MAX_IN)
				return -E2BIG;
			ch->in[ch->nin] = p;
			ch->in_len[ch->nin++] = len;
		} else {
			if (ch->nin || len > VGPU_MAX_REQUEST - ch->out_len)
				return -EINVAL;
			memcpy(g->req + ch->out_len, p, len);
			ch->out_len += len;
		}
		if (!(flags & VRING_DESC_F_NEXT))
			return 1;
		i = le16_to_cpu((__force __le16)d->next);
		if (i >= vr->num)
			return -EINVAL;
	}
	return -ELOOP;
}

/* write the reply into the request's writable part: the length written */
static u32 vgpu_reply(struct vgpu_chain *ch, const void *resp, size_t len)
{
	size_t done = 0;
	int i;

	for (i = 0; i < ch->nin && done < len; i++) {
		size_t k = min_t(size_t, len - done, ch->in_len[i]);

		memcpy(ch->in[i], resp + done, k);
		done += k;
	}
	return done;
}

static void vgpu_push(struct vgpu_queue *q, u16 head, u32 len)
{
	struct vring *vr = (struct vring *)virtqueue_get_vring(q->vq);
	struct vring_used_elem *e = &vr->used->ring[q->used_idx % vr->num];

	e->id = (__force __virtio32)cpu_to_le32(head);
	e->len = (__force __virtio32)cpu_to_le32(len);
	q->used_idx++;
	smp_store_release(&vr->used->idx,
			  (__force __virtio16)cpu_to_le16(q->used_idx));
}

/* tell the driver about used buffers, unless it asked not to be told */
static void vgpu_interrupt(struct vgpu_queue *q)
{
	const struct vring *vr = virtqueue_get_vring(q->vq);
	unsigned long flags;

	smp_mb();
	if (le16_to_cpu((__force __le16)READ_ONCE(vr->avail->flags)) &
	    VRING_AVAIL_F_NO_INTERRUPT)
		return;
	local_irq_save(flags);
	vring_interrupt(0, q->vq);
	local_irq_restore(flags);
}

/* carry out what is on queue i: whether there was any */
static bool vgpu_serve(struct vgpu *g, int i)
{
	struct vgpu_queue *q = &g->queue[i];
	struct vgpu_chain ch;
	bool any = false;
	int ret;

	if (!q->vq)
		return false;
	while ((ret = vgpu_pop(g, q, &ch))) {
		struct virtio_gpu_ctrl_hdr *hdr = g->req;
		u32 written = 0;

		any = true;
		if (ret < 0) {
			pr_warn_ratelimited(VGPU_NAME ": bad request on queue %d: %d\n",
					    i, ret);
		} else if (i == 0) {
			size_t rlen;
			u32 type = vgpu_command(g, ch.out_len, &rlen);

			/* the reply's header echoes the request's fence */
			g->resp.hdr.type = cpu_to_le32(type);
			g->resp.hdr.flags = 0;
			g->resp.hdr.fence_id = 0;
			g->resp.hdr.ctx_id = 0;
			g->resp.hdr.ring_idx = 0;
			memset(g->resp.hdr.padding, 0,
			       sizeof(g->resp.hdr.padding));
			if (ch.out_len >= sizeof(*hdr)) {
				g->resp.hdr.flags = hdr->flags &
					cpu_to_le32(VIRTIO_GPU_FLAG_FENCE |
						    VIRTIO_GPU_FLAG_INFO_RING_IDX);
				g->resp.hdr.fence_id = hdr->fence_id;
				g->resp.hdr.ctx_id = hdr->ctx_id;
				g->resp.hdr.ring_idx = hdr->ring_idx;
			}
			written = vgpu_reply(&ch, &g->resp, rlen);
		} else {
			vgpu_cursor_command(g, ch.out_len);
		}
		vgpu_push(q, ch.head, written);
	}
	if (any)
		vgpu_interrupt(q);
	return any;
}

static void vgpu_work(struct work_struct *work)
{
	struct vgpu *g = container_of(work, struct vgpu, work);
	bool any;

	do {
		any = vgpu_serve(g, 0);
		any |= vgpu_serve(g, 1);
	} while (any);
}

/* ---- the transport ---- */

static bool vgpu_notify(struct virtqueue *vq)
{
	struct vgpu *g = to_vgpu(vq->vdev);

	queue_work(g->wq, &g->work);
	return true;
}

static void vgpu_get(struct virtio_device *vdev, unsigned int offset,
		     void *buf, unsigned int len)
{
	struct vgpu *g = to_vgpu(vdev);
	unsigned long flags;

	if (offset > sizeof(g->config) || len > sizeof(g->config) - offset) {
		memset(buf, 0, len);
		return;
	}
	spin_lock_irqsave(&g->lock, flags);
	memcpy(buf, (u8 *)&g->config + offset, len);
	spin_unlock_irqrestore(&g->lock, flags);
}

/* only events_clear is writable: it clears those events */
static void vgpu_set(struct virtio_device *vdev, unsigned int offset,
		     const void *buf, unsigned int len)
{
	struct vgpu *g = to_vgpu(vdev);
	unsigned int at = offsetof(struct virtio_gpu_config, events_clear);
	unsigned long flags;
	__le32 clear;

	if (offset != at || len != sizeof(clear))
		return;
	memcpy(&clear, buf, sizeof(clear));
	spin_lock_irqsave(&g->lock, flags);
	g->config.events_read &= ~clear;
	spin_unlock_irqrestore(&g->lock, flags);
}

static u8 vgpu_get_status(struct virtio_device *vdev)
{
	return to_vgpu(vdev)->status;
}

static void vgpu_set_status(struct virtio_device *vdev, u8 status)
{
	struct vgpu *g = to_vgpu(vdev);
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	g->status = status;
	spin_unlock_irqrestore(&g->lock, flags);
}

static void vgpu_reset(struct virtio_device *vdev)
{
	struct vgpu *g = to_vgpu(vdev);

	spin_lock_irq(&g->lock);
	g->status = 0;
	g->config.events_read = 0;
	spin_unlock_irq(&g->lock);
	cancel_work_sync(&g->work);
	vgpu_free_resources(g);
	vnc_display_cursor(NULL, 0, 0, 0, 0);
}

static void vgpu_del_vqs(struct virtio_device *vdev)
{
	struct vgpu *g = to_vgpu(vdev);
	struct virtqueue *vq, *n;
	int i;

	for (i = 0; i < ARRAY_SIZE(g->queue); i++)
		g->queue[i].vq = NULL;
	cancel_work_sync(&g->work);
	list_for_each_entry_safe(vq, n, &vdev->vqs, list)
		vring_del_virtqueue(vq);
}

static int vgpu_find_vqs(struct virtio_device *vdev, unsigned int nvqs,
			 struct virtqueue *vqs[],
			 struct virtqueue_info vqs_info[],
			 struct irq_affinity *desc)
{
	static const char * const names[] = { "control", "cursor" };
	struct vgpu *g = to_vgpu(vdev);
	unsigned int i, index = 0;

	for (i = 0; i < nvqs; i++) {
		struct virtqueue *vq;

		if (!vqs_info[i].name) {
			vqs[i] = NULL;
			continue;
		}
		if (index >= ARRAY_SIZE(g->queue))
			goto fail;
		vq = vring_create_virtqueue(index, VGPU_QUEUE_SIZE, PAGE_SIZE,
					    vdev, true, true, vqs_info[i].ctx,
					    vgpu_notify, vqs_info[i].callback,
					    names[index]);
		if (!vq)
			goto fail;
		g->queue[index].vq = vq;
		g->queue[index].last_avail = 0;
		g->queue[index].used_idx = 0;
		vqs[i] = vq;
		index++;
	}
	return 0;
fail:
	vgpu_del_vqs(vdev);
	return -ENOMEM;
}

static u64 vgpu_get_features(struct virtio_device *vdev)
{
	return BIT_ULL(VIRTIO_F_VERSION_1) | BIT_ULL(VIRTIO_GPU_F_EDID);
}

static int vgpu_finalize_features(struct virtio_device *vdev)
{
	vring_transport_features(vdev);
	return 0;
}

static const char *vgpu_bus_name(struct virtio_device *vdev)
{
	return VGPU_NAME;
}

static const struct virtio_config_ops vgpu_config_ops = {
	.get = vgpu_get,
	.set = vgpu_set,
	.get_status = vgpu_get_status,
	.set_status = vgpu_set_status,
	.reset = vgpu_reset,
	.find_vqs = vgpu_find_vqs,
	.del_vqs = vgpu_del_vqs,
	.get_features = vgpu_get_features,
	.finalize_features = vgpu_finalize_features,
	.bus_name = vgpu_bus_name,
};

/* ---- the device ---- */

static void vgpu_release(struct device *dev)
{
	struct vgpu *g = to_vgpu(container_of(dev, struct virtio_device, dev));

	if (g->wq)
		destroy_workqueue(g->wq);
	xa_destroy(&g->resources);
	kvfree(g->req);
	kfree(g);
}

static int vgpu_probe(struct platform_device *pdev)
{
	struct vgpu *g;
	int ret;

	g = kzalloc_obj(*g);
	if (!g)
		return -ENOMEM;
	spin_lock_init(&g->lock);
	INIT_WORK(&g->work, vgpu_work);
	INIT_DELAYED_WORK(&g->restore_work, vgpu_restore_work);
	xa_init(&g->resources);
	g->config.num_scanouts = cpu_to_le32(1);
	g->vdev.dev.parent = &pdev->dev;
	g->vdev.dev.release = vgpu_release;
	g->vdev.config = &vgpu_config_ops;
	g->vdev.id.device = VIRTIO_ID_GPU;
	g->vdev.id.vendor = VIRTIO_DEV_ANY_ID;
	g->req = kvmalloc(VGPU_MAX_REQUEST, GFP_KERNEL);
	g->wq = alloc_ordered_workqueue("virtio-gpu-um", 0);
	if (!g->req || !g->wq) {
		ret = -ENOMEM;
		goto free;
	}
	/* the driver maps buffers for its parent: any physical address */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		goto free;
	g->screen = vnc_display_attach(&vgpu_display_ops, g, &g->pref_width,
				       &g->pref_height);
	if (!g->screen) {
		ret = -ENODEV;
		goto free;
	}
	platform_set_drvdata(pdev, g);
	ret = register_virtio_device(&g->vdev);
	if (ret) {
		vnc_display_detach();
		put_device(&g->vdev.dev);
		return ret;
	}
	return 0;
free:
	vgpu_release(&g->vdev.dev);
	return ret;
}

static void vgpu_remove(struct platform_device *pdev)
{
	struct vgpu *g = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&g->restore_work);
	vnc_display_detach();
	unregister_virtio_device(&g->vdev);
}

static struct platform_driver vgpu_platform_driver = {
	.probe = vgpu_probe,
	.remove = vgpu_remove,
	.driver = {
		.name = VGPU_NAME,
	},
};

static struct platform_device *vgpu_pdev;

static int __init vgpu_init(void)
{
	int ret;

	if (!vnc_display_wanted())
		return 0;
	ret = platform_driver_register(&vgpu_platform_driver);
	if (ret)
		return ret;
	vgpu_pdev = platform_device_register_simple(VGPU_NAME, -1, NULL, 0);
	if (IS_ERR(vgpu_pdev)) {
		platform_driver_unregister(&vgpu_platform_driver);
		return PTR_ERR(vgpu_pdev);
	}
	return 0;
}
/* after the VNC display (a late_initcall) */
late_initcall_sync(vgpu_init);

static void __exit vgpu_exit(void)
{
	if (!vgpu_pdev)
		return;
	platform_device_unregister(vgpu_pdev);
	platform_driver_unregister(&vgpu_platform_driver);
}
module_exit(vgpu_exit);

MODULE_DESCRIPTION("virtio-gpu device for UML's VNC display");
MODULE_LICENSE("GPL");
