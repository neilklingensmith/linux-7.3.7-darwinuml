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
 * 2D: resources whose contents are guest memory (attached backing), a
 * scanout, flushes, and a cursor.  A 2D resource's "host" copy is its
 * backing itself: TRANSFER_TO_HOST_2D does nothing, and a flush copies from
 * the backing to the screen (a guest that draws between transfer and flush
 * shows the newer picture, which no guest can tell from a host that copied
 * later).
 *
 * 3D (CONFIG_UML_VIRTIO_GPU_3D, with virtio_gpu_um.virgl=1 on the command
 * line, unless the Mac has no usable OpenGL): the device offers VIRTIO_GPU_F_VIRGL, and every
 * resource lives in virglrenderer, in the host program (virgl_user.h):
 * Mesa's virgl driver in the guest renders on the Mac's GPU.  A flush of
 * the scanout reads the shown part back into the VNC screen.  A command
 * with a fence is answered when virglrenderer retires the fence: its reply
 * is written at once and held back from the used ring until then.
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
#include <irq_kern.h>
#include <os.h>
#include "vnc_user.h"
#include "vnc_kern.h"
#include "virgl_user.h"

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
/* the largest capset taken from the renderer */
#define VGPU_CAPSET_MAX		4096

#ifdef CONFIG_UML_VIRTIO_GPU_3D
static bool vgpu_virgl_param;
module_param_named(virgl, vgpu_virgl_param, bool, 0444);
MODULE_PARM_DESC(virgl, "3D on the Mac's GPU, if it can (default: off)");
#endif

struct vgpu_resource {
	u32 id, format, width, height;
	struct page **pages;	/* the backing, */
	unsigned int npages;
	void *vaddr;		/* mapped */
	size_t size;
	struct vgl_iov *iov;	/* 3D: the backing, as the renderer has it */
	unsigned int niov;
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
		struct virtio_gpu_resp_capset_info capset_info;
		u8 capset[sizeof(struct virtio_gpu_resp_capset) +
			  VGPU_CAPSET_MAX];
	} resp;
	u32 cursor[VNC_CURSOR_MAX * VNC_CURSOR_MAX];

	/* 3D */
	bool virgl;			/* resources live in the renderer */
	int vgl_fd, vgl_irq;
	struct vgl_info vgl_info;
	struct vgl_req vreq;		/* the worker's request */
	struct vgl_req *vgl_cur;	/* the one the host carries out */
	struct completion vgl_done;
	/* replies held back until their fence is retired, in order */
	struct vgpu_held {
		u16 head;
		u32 len;
		u32 fence;
	} held[VGPU_QUEUE_SIZE];
	unsigned int nheld;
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

static void vgl_show(struct vgpu *g, struct vgpu_resource *res,
		     u32 x1, u32 y1, u32 x2, u32 y2);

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

	if (x1 >= x2 || y1 >= y2 || !vgpu_format_ok(res->format))
		return;
	if (g->virgl) {
		vgl_show(g, res, x1, y1, x2, y2);
		vnc_display_damage(x1 - s->x, y1 - s->y, x2 - x1, y2 - y1);
		return;
	}
	if (!res->vaddr || (y2 - 1) * stride + x2 * 4 > res->size)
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
	res->id = id;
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

/* ---- 3D: the renderer in the host program ---- */

#ifdef CONFIG_UML_VIRTIO_GPU_3D

static void *vgpu_phys(u64 addr, u32 len);

static struct vgl_req *vgl_req(struct vgpu *g, int op)
{
	memset(&g->vreq, 0, sizeof(g->vreq));
	g->vreq.op = op;
	return &g->vreq;
}

/* have the host's renderer carry out g->vreq; sleep until it has */
static int vgl_call(struct vgpu *g)
{
	reinit_completion(&g->vgl_done);
	WRITE_ONCE(g->vgl_cur, &g->vreq);
	vgl_user_queue(&g->vreq);
	wait_for_completion(&g->vgl_done);
	return g->vreq.result;
}

/* the renderer finished a request, or retired a fence */
static irqreturn_t vgl_interrupt(int irq, void *data)
{
	struct vgpu *g = data;
	struct vgl_req *r;
	char buf[64];

	while (os_read_file(g->vgl_fd, buf, sizeof(buf)) > 0)
		;
	r = READ_ONCE(g->vgl_cur);
	if (r && smp_load_acquire(&r->done)) {
		WRITE_ONCE(g->vgl_cur, NULL);
		complete(&g->vgl_done);
	}
	if (READ_ONCE(g->nheld))
		queue_work(g->wq, &g->work);
	return IRQ_HANDLED;
}

/* the part x1,y1 - x2,y2 of res (the scanout) read into the screen */
static void vgl_show(struct vgpu *g, struct vgpu_resource *res,
		     u32 x1, u32 y1, u32 x2, u32 y2)
{
	const struct virtio_gpu_rect *s = &g->scanout;
	struct vgl_req *r = vgl_req(g, VGL_READ);

	r->res = res->id;
	r->box = (struct vgl_box){ x1, y1, 0, x2 - x1, y2 - y1, 1 };
	r->stride = g->width * 4;
	r->data = g->screen + ((size_t)(y1 - s->y) * g->width + x1 - s->x) * 4;
	if (vgl_call(g))
		pr_warn_once(VGPU_NAME ": can't read resource %u back: %d\n",
			     res->id, r->result);
}

static u32 vgl_create(struct vgpu *g, u32 id, const struct vgl_create *c)
{
	struct vgpu_resource *res;
	struct vgl_req *r;

	if (!id || xa_load(&g->resources, id))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	if (!c->width || !c->height)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	res = kzalloc_obj(*res);
	if (!res)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	res->id = id;
	res->format = c->format;
	res->width = c->width;
	res->height = c->height;
	if (xa_err(xa_store(&g->resources, id, res, GFP_KERNEL))) {
		kfree(res);
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	}
	r = vgl_req(g, VGL_RES_CREATE);
	r->res = id;
	r->create = *c;
	if (vgl_call(g)) {
		xa_erase(&g->resources, id);
		kfree(res);
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	}
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_create_2d(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_create_2d *cmd = g->req;
	struct vgl_create c = {
		.target = 2,		/* PIPE_TEXTURE_2D */
		.bind = 1 << 1,		/* VIRGL_BIND_RENDER_TARGET */
		.depth = 1,
		.array_size = 1,
		.flags = VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP,
	};

	NEED(*cmd);
	c.format = le32_to_cpu(cmd->format);
	c.width = le32_to_cpu(cmd->width);
	c.height = le32_to_cpu(cmd->height);
	if (c.width > VGPU_MAX_DIM || c.height > VGPU_MAX_DIM)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	return vgl_create(g, le32_to_cpu(cmd->resource_id), &c);
}

static u32 vgl_create_3d(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_create_3d *cmd = g->req;
	struct vgl_create c;

	NEED(*cmd);
	c.target = le32_to_cpu(cmd->target);
	c.format = le32_to_cpu(cmd->format);
	c.bind = le32_to_cpu(cmd->bind);
	c.width = le32_to_cpu(cmd->width);
	c.height = le32_to_cpu(cmd->height);
	c.depth = le32_to_cpu(cmd->depth);
	c.array_size = le32_to_cpu(cmd->array_size);
	c.last_level = le32_to_cpu(cmd->last_level);
	c.nr_samples = le32_to_cpu(cmd->nr_samples);
	c.flags = le32_to_cpu(cmd->flags);
	return vgl_create(g, le32_to_cpu(cmd->resource_id), &c);
}

/* the renderer lets go of res's backing */
static void vgl_drop_backing(struct vgpu *g, struct vgpu_resource *res, int op)
{
	struct vgl_req *r = vgl_req(g, op);

	r->res = res->id;
	vgl_call(g);
	kfree(res->iov);
	res->iov = NULL;
	res->niov = 0;
}

static u32 vgl_unref(struct vgpu *g, size_t len)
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
	vgl_drop_backing(g, res, VGL_RES_UNREF);
	kfree(res);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

/* the backing: guest memory, an iovec an entry (physically contiguous) */
static u32 vgl_attach(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_attach_backing *cmd = g->req;
	struct virtio_gpu_mem_entry *ents = (void *)(cmd + 1);
	struct vgpu_resource *res;
	struct vgl_iov *iov;
	struct vgl_req *r;
	unsigned int n, i;

	NEED(*cmd);
	res = xa_load(&g->resources, le32_to_cpu(cmd->resource_id));
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	n = le32_to_cpu(cmd->nr_entries);
	if (!n || n > (len - sizeof(*cmd)) / sizeof(*ents) || res->iov)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	iov = kmalloc_array(n, sizeof(*iov), GFP_KERNEL);
	if (!iov)
		return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
	for (i = 0; i < n; i++) {
		u32 elen = le32_to_cpu(ents[i].length);

		iov[i].base = vgpu_phys(le64_to_cpu(ents[i].addr), elen);
		iov[i].len = elen;
		if (!iov[i].base) {
			kfree(iov);
			return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
		}
	}
	r = vgl_req(g, VGL_ATTACH);
	r->res = res->id;
	r->iov = iov;
	r->niov = n;
	if (vgl_call(g)) {
		kfree(iov);
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	}
	res->iov = iov;
	res->niov = n;
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_detach_backing(struct vgpu *g, size_t len)
{
	struct virtio_gpu_resource_detach_backing *cmd = g->req;
	struct vgpu_resource *res;

	NEED(*cmd);
	res = xa_load(&g->resources, le32_to_cpu(cmd->resource_id));
	if (!res)
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	vgl_drop_backing(g, res, VGL_DETACH);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_transfer_2d(struct vgpu *g, size_t len)
{
	struct virtio_gpu_transfer_to_host_2d *cmd = g->req;
	struct vgl_req *r;

	NEED(*cmd);
	r = vgl_req(g, VGL_TRANSFER_TO);
	r->res = le32_to_cpu(cmd->resource_id);
	if (!xa_load(&g->resources, r->res))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	r->box = (struct vgl_box){ le32_to_cpu(cmd->r.x), le32_to_cpu(cmd->r.y),
				   0, le32_to_cpu(cmd->r.width),
				   le32_to_cpu(cmd->r.height), 1 };
	r->offset = le64_to_cpu(cmd->offset);
	return vgl_call(g) ? VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER :
			     VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_transfer_3d(struct vgpu *g, size_t len, int op)
{
	struct virtio_gpu_transfer_host_3d *cmd = g->req;
	struct vgl_req *r;

	NEED(*cmd);
	r = vgl_req(g, op);
	r->res = le32_to_cpu(cmd->resource_id);
	if (!xa_load(&g->resources, r->res))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	r->ctx = le32_to_cpu(cmd->hdr.ctx_id);
	r->level = le32_to_cpu(cmd->level);
	r->stride = le32_to_cpu(cmd->stride);
	r->layer_stride = le32_to_cpu(cmd->layer_stride);
	r->offset = le64_to_cpu(cmd->offset);
	r->box = (struct vgl_box){ le32_to_cpu(cmd->box.x),
				   le32_to_cpu(cmd->box.y),
				   le32_to_cpu(cmd->box.z),
				   le32_to_cpu(cmd->box.w),
				   le32_to_cpu(cmd->box.h),
				   le32_to_cpu(cmd->box.d) };
	return vgl_call(g) ? VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER :
			     VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_submit(struct vgpu *g, size_t len)
{
	struct virtio_gpu_cmd_submit *cmd = g->req;
	struct vgl_req *r;
	u32 size;

	NEED(*cmd);
	size = le32_to_cpu(cmd->size);
	if (size > len - sizeof(*cmd) || size % 4)
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	r = vgl_req(g, VGL_SUBMIT);
	r->ctx = le32_to_cpu(cmd->hdr.ctx_id);
	r->data = cmd + 1;
	r->len = size;
	return vgl_call(g) ? VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER :
			     VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_ctx_create(struct vgpu *g, size_t len)
{
	struct virtio_gpu_ctx_create *cmd = g->req;
	struct vgl_req *r;

	NEED(*cmd);
	r = vgl_req(g, VGL_CTX_CREATE);
	r->ctx = le32_to_cpu(cmd->hdr.ctx_id);
	r->len = min(le32_to_cpu(cmd->nlen), (u32)sizeof(cmd->debug_name));
	r->data = cmd->debug_name;
	if (!r->ctx)
		return VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID;
	return vgl_call(g) ? VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID :
			     VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_ctx_destroy(struct vgpu *g, size_t len)
{
	struct virtio_gpu_ctrl_hdr *hdr = g->req;
	struct vgl_req *r = vgl_req(g, VGL_CTX_DESTROY);

	r->ctx = le32_to_cpu(hdr->ctx_id);
	vgl_call(g);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_ctx_resource(struct vgpu *g, size_t len, int op)
{
	struct virtio_gpu_ctx_resource *cmd = g->req;
	struct vgl_req *r;

	NEED(*cmd);
	r = vgl_req(g, op);
	r->ctx = le32_to_cpu(cmd->hdr.ctx_id);
	r->res = le32_to_cpu(cmd->resource_id);
	if (!xa_load(&g->resources, r->res))
		return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
	vgl_call(g);
	return VIRTIO_GPU_RESP_OK_NODATA;
}

static u32 vgl_capset_info(struct vgpu *g, size_t len, size_t *rlen)
{
	struct virtio_gpu_get_capset_info *cmd = g->req;
	struct virtio_gpu_resp_capset_info *ci = &g->resp.capset_info;
	u32 i;

	NEED(*cmd);
	i = le32_to_cpu(cmd->capset_index);
	if (i >= le32_to_cpu(g->config.num_capsets))
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	memset(ci, 0, sizeof(*ci));
	ci->capset_id = cpu_to_le32(i + 1);	/* VIRGL, VIRGL2 */
	ci->capset_max_version = cpu_to_le32(g->vgl_info.capset_max_ver[i]);
	ci->capset_max_size = cpu_to_le32(g->vgl_info.capset_max_size[i]);
	*rlen = sizeof(*ci);
	return VIRTIO_GPU_RESP_OK_CAPSET_INFO;
}

static u32 vgl_capset(struct vgpu *g, size_t len, size_t *rlen)
{
	struct virtio_gpu_get_capset *cmd = g->req;
	struct virtio_gpu_resp_capset *rc = (void *)g->resp.capset;
	u32 id, version, size;
	struct vgl_req *r;

	NEED(*cmd);
	id = le32_to_cpu(cmd->capset_id);
	version = le32_to_cpu(cmd->capset_version);
	if (!id || id > le32_to_cpu(g->config.num_capsets) ||
	    version > g->vgl_info.capset_max_ver[id - 1])
		return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
	size = g->vgl_info.capset_max_size[id - 1];
	memset(rc->capset_data, 0, size);
	r = vgl_req(g, VGL_CAPSET);
	r->set = id;
	r->version = version;
	r->data = rc->capset_data;
	r->len = size;
	vgl_call(g);
	*rlen = sizeof(*rc) + size;
	return VIRTIO_GPU_RESP_OK_CAPSET;
}

/* the 3D device's commands; 0 for those it shares with the 2D one */
static u32 vgl_command(struct vgpu *g, u32 type, size_t len, size_t *rlen)
{
	switch (type) {
	case VIRTIO_GPU_CMD_GET_CAPSET_INFO:
		return vgl_capset_info(g, len, rlen);
	case VIRTIO_GPU_CMD_GET_CAPSET:
		return vgl_capset(g, len, rlen);
	case VIRTIO_GPU_CMD_CTX_CREATE:
		return vgl_ctx_create(g, len);
	case VIRTIO_GPU_CMD_CTX_DESTROY:
		return vgl_ctx_destroy(g, len);
	case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
		return vgl_ctx_resource(g, len, VGL_CTX_ATTACH);
	case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE:
		return vgl_ctx_resource(g, len, VGL_CTX_DETACH);
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
		return vgl_create_2d(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_3D:
		return vgl_create_3d(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_UNREF:
		return vgl_unref(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
		return vgl_attach(g, len);
	case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
		return vgl_detach_backing(g, len);
	case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
		return vgl_transfer_2d(g, len);
	case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D:
		return vgl_transfer_3d(g, len, VGL_TRANSFER_TO);
	case VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D:
		return vgl_transfer_3d(g, len, VGL_TRANSFER_FROM);
	case VIRTIO_GPU_CMD_SUBMIT_3D:
		return vgl_submit(g, len);
	}
	return 0;
}

/* the cursor from a 3D resource */
static void vgl_cursor(struct vgpu *g, u32 id, u32 hot_x, u32 hot_y)
{
	struct vgl_req *r = vgl_req(g, VGL_CURSOR);

	r->res = id;
	r->data = g->cursor;
	if (!id || !xa_load(&g->resources, id) || vgl_call(g))
		vnc_display_cursor(NULL, 0, 0, 0, 0);
	else
		vnc_display_cursor(g->cursor, r->w, r->h, hot_x, hot_y);
}

/* the renderer starts again from nothing */
static void vgl_reset(struct vgpu *g)
{
	struct vgpu_resource *res;
	unsigned long id;

	vgl_req(g, VGL_RESET);
	vgl_call(g);
	xa_for_each(&g->resources, id, res) {
		kfree(res->iov);
		res->iov = NULL;
	}
	g->nheld = 0;
}

static int vgl_start(struct vgpu *g)
{
	int fd, irq, i, n = 0;

	if (!vgpu_virgl_param)
		return -ENODEV;
	fd = vgl_user_start(&g->vgl_info);
	if (fd < 0) {
		pr_info(VGPU_NAME ": no 3D (%d): the Mac's OpenGL is not usable\n",
			fd);
		return fd;
	}
	init_completion(&g->vgl_done);
	g->vgl_fd = fd;
	irq = um_request_irq(UM_IRQ_ALLOC, fd, IRQ_READ, vgl_interrupt, 0,
			     "virgl", g);
	if (irq < 0)
		return irq;	/* the renderer's thread stays, idle */
	g->vgl_irq = irq;
	for (i = 0; i < VGL_NCAPSETS; i++) {
		if (!g->vgl_info.capset_max_ver[i] ||
		    g->vgl_info.capset_max_size[i] > VGPU_CAPSET_MAX)
			break;
		n++;
	}
	g->config.num_capsets = cpu_to_le32(n);
	g->virgl = true;
	pr_info(VGPU_NAME ": 3D on %s\n", g->vgl_info.renderer);
	return 0;
}

#else /* !CONFIG_UML_VIRTIO_GPU_3D */

static void vgl_show(struct vgpu *g, struct vgpu_resource *res,
		     u32 x1, u32 y1, u32 x2, u32 y2) { }
static u32 vgl_command(struct vgpu *g, u32 type, size_t len, size_t *rlen)
{
	return 0;
}
static void vgl_cursor(struct vgpu *g, u32 id, u32 hot_x, u32 hot_y) { }
static void vgl_reset(struct vgpu *g) { }
static int vgl_start(struct vgpu *g)
{
	return -ENODEV;
}

#endif

static u32 vgpu_command(struct vgpu *g, size_t len, size_t *rlen)
{
	struct virtio_gpu_ctrl_hdr *hdr = g->req;
	u32 type;

	*rlen = sizeof(struct virtio_gpu_ctrl_hdr);
	if (len < sizeof(*hdr))
		return VIRTIO_GPU_RESP_ERR_UNSPEC;
	if (g->virgl) {
		type = vgl_command(g, le32_to_cpu(hdr->type), len, rlen);
		if (type)
			return type;
	}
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
	if (g->virgl) {
		vgl_cursor(g, id, le32_to_cpu(cmd->hot_x),
			   le32_to_cpu(cmd->hot_y));
		return;
	}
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

/*
 * 3D: hold back the reply to a fenced command until virglrenderer retires
 * the fence (true), or answer it now (false: no fence, it failed, or the
 * renderer took no fence)
 */
static bool vgpu_hold(struct vgpu *g, struct vgpu_chain *ch, u32 type,
		      u32 written)
{
#ifdef CONFIG_UML_VIRTIO_GPU_3D
	struct virtio_gpu_ctrl_hdr *hdr = g->req;
	struct vgl_req *r;

	if (!g->virgl || ch->out_len < sizeof(*hdr) ||
	    type >= VIRTIO_GPU_RESP_ERR_UNSPEC ||
	    !(le32_to_cpu(hdr->flags) & VIRTIO_GPU_FLAG_FENCE) ||
	    g->nheld == ARRAY_SIZE(g->held))
		return false;
	r = vgl_req(g, VGL_FENCE);
	r->fence = (u32)le64_to_cpu(hdr->fence_id);
	r->ctx = le32_to_cpu(hdr->ctx_id);
	if (vgl_call(g))
		return false;
	g->held[g->nheld].head = ch->head;
	g->held[g->nheld].len = written;
	g->held[g->nheld].fence = r->fence;
	WRITE_ONCE(g->nheld, g->nheld + 1);
	return true;
#else
	return false;
#endif
}

/* answer the held replies whose fences are retired: whether there were any */
static bool vgpu_release_held(struct vgpu *g)
{
#ifdef CONFIG_UML_VIRTIO_GPU_3D
	u32 done = vgl_user_fence();
	unsigned int i, k = 0;
	bool any = false;

	for (i = 0; i < g->nheld; i++) {
		if ((s32)(done - g->held[i].fence) >= 0) {
			vgpu_push(&g->queue[0], g->held[i].head,
				  g->held[i].len);
			any = true;
		} else {
			g->held[k++] = g->held[i];
		}
	}
	WRITE_ONCE(g->nheld, k);
	return any;
#else
	return false;
#endif
}

/* carry out what is on queue i: whether there was any */
static bool vgpu_serve(struct vgpu *g, int i)
{
	struct vgpu_queue *q = &g->queue[i];
	struct vgpu_chain ch;
	bool any = false, pushed = false;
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
			if (vgpu_hold(g, &ch, type, written))
				continue;
		} else {
			vgpu_cursor_command(g, ch.out_len);
		}
		vgpu_push(q, ch.head, written);
		pushed = true;
	}
	if (i == 0 && g->nheld && vgpu_release_held(g))
		pushed = true;
	if (pushed)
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
	if (g->nheld && g->queue[0].vq && vgpu_release_held(g))
		vgpu_interrupt(&g->queue[0]);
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
	if (g->virgl)
		vgl_reset(g);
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
	u64 f = BIT_ULL(VIRTIO_F_VERSION_1) | BIT_ULL(VIRTIO_GPU_F_EDID);

	if (to_vgpu(vdev)->virgl)
		f |= BIT_ULL(VIRTIO_GPU_F_VIRGL);
	return f;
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
	vgl_start(g);		/* else 2D */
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
