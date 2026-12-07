// SPDX-License-Identifier: GPL-2.0
/*
 * A display for UML, served over VNC by the host program.
 *
 *   vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD]
 *
 * gives UML a KMS display device (/dev/dri/card0), a keyboard and an
 * absolute pointer (a tablet), and has the host listen on ADDR:PORT
 * (default 127.0.0.1) for VNC clients, who see the screen and drive the
 * keyboard and pointer.  Compositors (mutter, ...) use it as they would a
 * simple display with no GPU: they render in software into dumb buffers.
 * There is no text console on it (UML has no VTs).
 *
 * The display can instead come from another driver: with display=virtio
 * (the default when CONFIG_UML_VIRTIO_GPU is set), this driver keeps the
 * keyboard, pointer and VNC server, and the virtio-gpu device
 * (virtio_gpu_um.c) shows its scanout through vnc_display_*() (vnc_kern.h).
 *
 * The screen lives in the host (vnc_user.h): each commit copies the
 * damaged parts of the framebuffer there.
 *
 * Size: the display offers the usual monitor modes up to 3840x2400, and
 * a preferred one: WIDTHxHEIGHT at first, then the size a VNC client last
 * asked for (its window's, with ExtendedDesktopSize).  A mode change made
 * in the guest (GNOME's display settings) resizes the host's screen, and
 * clients follow it.  A client's request becomes a hotplug event that
 * makes the compositor take the preferred mode: the connector has
 * "hotplug_mode_update" set (as QEMU's virtual GPUs do), so mutter
 * reconfigures on hotplug rather than restore its stored configuration.
 * It still keeps its current mode while that is on offer, so for a short
 * while (until the new mode is set, or VNC_SWITCH_TIMEOUT) the display
 * offers the requested mode alone, then the full list again.
 */
#include <linux/init.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/iosys-map.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_file.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>
#include <init.h>
#include <irq_kern.h>
#include <os.h>
#include "vnc_user.h"
#include "vnc_kern.h"

#define DRIVER_NAME	"umvnc"
/* the largest of the usual monitor modes offered */
#define VNC_LIST_WIDTH	3840
#define VNC_LIST_HEIGHT	2400
/* the full mode list comes back this long after a client's request */
#define VNC_SWITCH_TIMEOUT	(10 * HZ)
/* the tablet's coordinates: 0..VNC_ABS_MAX across the screen */
#define VNC_ABS_MAX	0x7fff

static struct {
	char addr[64];
	int port;
	int width, height;
	char password[64];
	void *screen;		/* the host's */
	int fd;			/* events from the host */
	bool external;		/* another driver shows the display */
} vnc = {
	.width = 1280, .height = 800,
	.external = IS_ENABLED(CONFIG_UML_VIRTIO_GPU),
};

static int __init vnc_setup(char *str)
{
	char *opt, *colon;
	int w, h;

	opt = strsep(&str, ",");
	colon = strrchr(opt, ':');
	if (colon) {
		*colon = '\0';
		strscpy(vnc.addr, opt);
		opt = colon + 1;
	}
	if (kstrtoint(opt, 10, &vnc.port) || vnc.port <= 0 || vnc.port > 65535)
		goto bad;
	while ((opt = strsep(&str, ","))) {
		if (!strncmp(opt, "password=", 9)) {
			strscpy(vnc.password, opt + 9);
		} else if (!strcmp(opt, "display=umvnc")) {
			vnc.external = false;
		} else if (!strcmp(opt, "display=virtio") &&
			   IS_ENABLED(CONFIG_UML_VIRTIO_GPU)) {
			vnc.external = true;
		} else if (sscanf(opt, "%dx%d", &w, &h) == 2 &&
			   w >= VNC_MIN_WIDTH && h >= VNC_MIN_HEIGHT &&
			   w <= VNC_MAX_WIDTH && h <= VNC_MAX_HEIGHT) {
			vnc.width = w;
			vnc.height = h;
		} else {
			goto bad;
		}
	}
	return 1;
bad:
	pr_err("vnc: expected vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD][,display=umvnc|virtio]\n");
	vnc.port = 0;
	return 1;
}
__setup("vnc=", vnc_setup);
__uml_help(vnc_setup,
"vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD][,display=umvnc|virtio]\n"
"    A display (KMS device, keyboard, pointer) served to VNC clients on\n"
"    ADDR:PORT (default address 127.0.0.1); its preferred mode is\n"
"    WIDTHxHEIGHT (default 1280x800), or the size a client asks for.\n"
"    display=virtio (the default if built with CONFIG_UML_VIRTIO_GPU)\n"
"    shows the virtio-gpu device's screen; display=umvnc a simple KMS\n"
"    device of this driver's own.\n\n"
);

struct vnc_device {
	struct drm_device dev;
	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct drm_property *hotplug_mode_update;
	struct input_dev *keyboard;
	struct input_dev *pointer;
	int buttons;
	struct work_struct hotplug_work;	/* a hotplug event */
	struct delayed_work restore_work;	/* the full mode list back */
	spinlock_t lock;			/* the fields below */
	int cur_width, cur_height;		/* the host's screen */
	int pref_width, pref_height;		/* the preferred mode */
	bool switching;				/* offering only that */
	const struct vnc_display_ops *ext_ops;	/* the external display */
	void *ext_data;
};

static struct vnc_device *vnc_vd;

static inline struct vnc_device *to_vnc(struct drm_device *dev)
{
	return container_of(dev, struct vnc_device, dev);
}

/*
 * The host side takes a pthread mutex: hold it with interrupts off, so that
 * no UML task switch on this host thread can come in and take it again.
 */
static void vnc_damage(int x, int y, int w, int h)
{
	unsigned long flags;

	local_irq_save(flags);
	vnc_user_damage(x, y, w, h);
	local_irq_restore(flags);
}

static void vnc_blank(int blank)
{
	unsigned long flags;

	local_irq_save(flags);
	vnc_user_blank(blank);
	local_irq_restore(flags);
}

/*
 * A mode of width x height is being set: resize the host's screen to it.
 * Once the mode a client asked for is set, offer the full list again.
 */
static void vnc_set_size(struct vnc_device *vd, int width, int height)
{
	unsigned long flags;
	bool restore = false;

	spin_lock_irqsave(&vd->lock, flags);
	if (width != vd->cur_width || height != vd->cur_height) {
		vd->cur_width = width;
		vd->cur_height = height;
		vnc_user_resize(width, height);
	}
	if (vd->switching && width == vd->pref_width &&
	    height == vd->pref_height)
		restore = true;
	spin_unlock_irqrestore(&vd->lock, flags);
	if (restore)
		mod_delayed_work(system_wq, &vd->restore_work, HZ);
}

/* ---- display ---- */

static const u32 vnc_formats[] = {
	DRM_FORMAT_XRGB8888,
};

static const u64 vnc_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

static int vnc_plane_atomic_check(struct drm_plane *plane,
				  struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state = NULL;

	if (plane_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state,
							   plane_state->crtc);
	/* the plane covers the screen exactly: no scaling, no positioning */
	return drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   false, false);
}

static void vnc_plane_atomic_update(struct drm_plane *plane,
				    struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow =
		to_drm_shadow_plane_state(plane_state);
	struct drm_framebuffer *fb = plane_state->fb;
	struct vnc_device *vd = to_vnc(plane->dev);
	struct drm_atomic_helper_damage_iter iter;
	struct drm_crtc_state *crtc_state;
	unsigned int pitch;
	struct drm_rect damage;
	int dx, dy, idx, width, height;

	if (!fb || !plane_state->visible || !plane_state->crtc)
		return;
	if (!drm_dev_enter(plane->dev, &idx))
		return;

	/* planes are updated before CRTCs are enabled: the mode may be new */
	crtc_state = drm_atomic_get_new_crtc_state(state, plane_state->crtc);
	width = crtc_state->mode.hdisplay;
	height = crtc_state->mode.vdisplay;
	vnc_set_size(vd, width, height);
	pitch = width * 4;

	/* framebuffer -> screen coordinates */
	dx = plane_state->dst.x1 - (plane_state->src.x1 >> 16);
	dy = plane_state->dst.y1 - (plane_state->src.y1 >> 16);
	drm_atomic_helper_damage_iter_init(&iter, old_state, plane_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		struct drm_rect dst = damage;
		struct iosys_map map;

		drm_rect_translate(&dst, dx, dy);
		if (dst.x1 < 0 || dst.y1 < 0 || dst.x2 > width ||
		    dst.y2 > height || !drm_rect_visible(&dst))
			continue;
		iosys_map_set_vaddr(&map, vnc.screen + dst.y1 * pitch +
				    dst.x1 * 4);
		drm_fb_memcpy(&map, &pitch, shadow->data, fb, &damage);
		vnc_damage(dst.x1, dst.y1, drm_rect_width(&dst),
			   drm_rect_height(&dst));
	}
	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs vnc_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = vnc_plane_atomic_check,
	.atomic_update = vnc_plane_atomic_update,
};

static const struct drm_plane_funcs vnc_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static int vnc_crtc_atomic_check(struct drm_crtc *crtc,
				 struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);

	if (!crtc_state->enable)
		return 0;
	return drm_atomic_helper_check_crtc_primary_plane(crtc_state);
}

static void vnc_crtc_atomic_enable(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);

	vnc_set_size(to_vnc(crtc->dev), crtc_state->mode.hdisplay,
		     crtc_state->mode.vdisplay);
	vnc_blank(0);
	drm_crtc_vblank_on(crtc);
}

static void vnc_crtc_atomic_disable(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	drm_crtc_vblank_atomic_disable(crtc, state);
	vnc_blank(1);
}

static const struct drm_crtc_helper_funcs vnc_crtc_helper_funcs = {
	.atomic_check = vnc_crtc_atomic_check,
	.atomic_flush = drm_crtc_vblank_atomic_flush,
	.atomic_enable = vnc_crtc_atomic_enable,
	.atomic_disable = vnc_crtc_atomic_disable,
};

static const struct drm_crtc_funcs vnc_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	DRM_CRTC_VBLANK_TIMER_FUNCS,
};

static const struct drm_encoder_funcs vnc_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

/* a mode of w x h at 60 Hz */
static struct drm_display_mode *vnc_mode(struct drm_device *dev, int w, int h)
{
	struct drm_display_mode *mode = drm_mode_create(dev);

	if (!mode)
		return NULL;
	mode->hdisplay = w;
	mode->hsync_start = w + 48;
	mode->hsync_end = w + 80;
	mode->htotal = w + 160;
	mode->vdisplay = h;
	mode->vsync_start = h + 3;
	mode->vsync_end = h + 9;
	mode->vtotal = h + 23;
	mode->clock = mode->htotal * mode->vtotal * 60 / 1000;
	mode->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_set_name(mode);
	return mode;
}

/*
 * The preferred mode, and (unless a client's request is being switched to)
 * the usual monitor modes but those of its size
 */
static int vnc_connector_get_modes(struct drm_connector *connector)
{
	struct vnc_device *vd = to_vnc(connector->dev);
	struct drm_display_mode *mode, *t;
	int w, h, count = 0;
	bool switching;

	spin_lock_irq(&vd->lock);
	w = vd->pref_width;
	h = vd->pref_height;
	switching = vd->switching;
	spin_unlock_irq(&vd->lock);

	if (!switching) {
		count = drm_add_modes_noedid(connector, VNC_LIST_WIDTH,
					     VNC_LIST_HEIGHT);
		list_for_each_entry_safe(mode, t, &connector->probed_modes,
					 head) {
			if (mode->hdisplay == w && mode->vdisplay == h) {
				list_del(&mode->head);
				drm_mode_destroy(connector->dev, mode);
				count--;
			}
		}
	}
	mode = vnc_mode(connector->dev, w, h);
	if (mode) {
		mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}
	/* 96 dpi */
	connector->display_info.width_mm = w * 254 / 960;
	connector->display_info.height_mm = h * 254 / 960;
	return count;
}

static const struct drm_connector_helper_funcs vnc_connector_helper_funcs = {
	.get_modes = vnc_connector_get_modes,
};

static const struct drm_connector_funcs vnc_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static enum drm_mode_status vnc_mode_valid(struct drm_device *dev,
					   const struct drm_display_mode *mode)
{
	if (mode->hdisplay < VNC_MIN_WIDTH || mode->vdisplay < VNC_MIN_HEIGHT)
		return MODE_BAD;
	if (mode->hdisplay > VNC_MAX_WIDTH || mode->vdisplay > VNC_MAX_HEIGHT)
		return MODE_BAD;
	return MODE_OK;
}

static const struct drm_mode_config_funcs vnc_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.mode_valid = vnc_mode_valid,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static int vnc_display_init(struct vnc_device *vd)
{
	struct drm_device *dev = &vd->dev;
	int ret;

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;
	dev->mode_config.min_width = VNC_MIN_WIDTH;
	dev->mode_config.min_height = VNC_MIN_HEIGHT;
	dev->mode_config.max_width = VNC_MAX_WIDTH;
	dev->mode_config.max_height = VNC_MAX_HEIGHT;
	dev->mode_config.preferred_depth = 24;
	dev->mode_config.funcs = &vnc_mode_config_funcs;

	ret = drm_universal_plane_init(dev, &vd->plane, 0, &vnc_plane_funcs,
				       vnc_formats, ARRAY_SIZE(vnc_formats),
				       vnc_modifiers, DRM_PLANE_TYPE_PRIMARY,
				       NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&vd->plane, &vnc_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&vd->plane);

	ret = drm_crtc_init_with_planes(dev, &vd->crtc, &vd->plane, NULL,
					&vnc_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&vd->crtc, &vnc_crtc_helper_funcs);

	ret = drm_encoder_init(dev, &vd->encoder, &vnc_encoder_funcs,
			       DRM_MODE_ENCODER_VIRTUAL, NULL);
	if (ret)
		return ret;
	vd->encoder.possible_crtcs = drm_crtc_mask(&vd->crtc);

	ret = drm_connector_init(dev, &vd->connector, &vnc_connector_funcs,
				 DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;
	drm_connector_helper_add(&vd->connector, &vnc_connector_helper_funcs);
	ret = drm_connector_attach_encoder(&vd->connector, &vd->encoder);
	if (ret)
		return ret;
	/* what qxl and vmwgfx call it; mutter looks for it by name */
	vd->hotplug_mode_update =
		drm_property_create_range(dev, DRM_MODE_PROP_IMMUTABLE,
					  "hotplug_mode_update", 0, 1);
	if (!vd->hotplug_mode_update)
		return -ENOMEM;
	drm_object_attach_property(&vd->connector.base,
				   vd->hotplug_mode_update, 1);

	ret = drm_vblank_init(dev, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(dev);
	return 0;
}

DEFINE_DRM_GEM_FOPS(vnc_fops);

static const struct drm_driver vnc_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = DRIVER_NAME,
	.desc = "UML VNC display",
	.major = 1,
	.minor = 0,
	.fops = &vnc_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
};

/* ---- size requests ---- */

static void vnc_hotplug_work(struct work_struct *work)
{
	struct vnc_device *vd = container_of(work, struct vnc_device,
					     hotplug_work);

	drm_kms_helper_hotplug_event(&vd->dev);
}

static void vnc_restore_work(struct work_struct *work)
{
	struct vnc_device *vd = container_of(to_delayed_work(work),
					     struct vnc_device, restore_work);
	bool was;

	spin_lock_irq(&vd->lock);
	was = vd->switching;
	vd->switching = false;
	spin_unlock_irq(&vd->lock);
	if (was)
		drm_kms_helper_hotplug_event(&vd->dev);
}

/* a client asks for a screen of w x h (from the IRQ) */
static void vnc_request_size(struct vnc_device *vd, int w, int h)
{
	if (w < VNC_MIN_WIDTH || h < VNC_MIN_HEIGHT ||
	    w > VNC_MAX_WIDTH || h > VNC_MAX_HEIGHT)
		return;
	if (vnc.external) {
		spin_lock(&vd->lock);
		vd->pref_width = w;
		vd->pref_height = h;
		if (vd->ext_ops)
			vd->ext_ops->request_size(vd->ext_data, w, h);
		spin_unlock(&vd->lock);
		return;
	}
	spin_lock(&vd->lock);
	vd->pref_width = w;
	vd->pref_height = h;
	vd->switching = true;
	spin_unlock(&vd->lock);
	schedule_work(&vd->hotplug_work);
	mod_delayed_work(system_wq, &vd->restore_work, VNC_SWITCH_TIMEOUT);
}

/* ---- an external display ---- */

bool vnc_display_wanted(void)
{
	return vnc.external && vnc_vd;
}
EXPORT_SYMBOL_GPL(vnc_display_wanted);

void *vnc_display_attach(const struct vnc_display_ops *ops, void *data,
			 int *width, int *height)
{
	struct vnc_device *vd = vnc_vd;
	void *screen = NULL;

	if (!vnc_display_wanted())
		return NULL;
	spin_lock_irq(&vd->lock);
	if (!vd->ext_ops) {
		vd->ext_ops = ops;
		vd->ext_data = data;
		*width = vd->pref_width;
		*height = vd->pref_height;
		screen = vnc.screen;
	}
	spin_unlock_irq(&vd->lock);
	return screen;
}
EXPORT_SYMBOL_GPL(vnc_display_attach);

void vnc_display_detach(void)
{
	struct vnc_device *vd = vnc_vd;

	spin_lock_irq(&vd->lock);
	vd->ext_ops = NULL;
	vd->ext_data = NULL;
	spin_unlock_irq(&vd->lock);
	vnc_blank(1);
}
EXPORT_SYMBOL_GPL(vnc_display_detach);

void vnc_display_set_size(int width, int height)
{
	struct vnc_device *vd = vnc_vd;
	unsigned long flags;

	spin_lock_irqsave(&vd->lock, flags);
	if (width != vd->cur_width || height != vd->cur_height) {
		vd->cur_width = width;
		vd->cur_height = height;
		vnc_user_resize(width, height);
	}
	spin_unlock_irqrestore(&vd->lock, flags);
}
EXPORT_SYMBOL_GPL(vnc_display_set_size);

void vnc_display_damage(int x, int y, int w, int h)
{
	vnc_damage(x, y, w, h);
}
EXPORT_SYMBOL_GPL(vnc_display_damage);

void vnc_display_blank(int blank)
{
	vnc_blank(blank);
}
EXPORT_SYMBOL_GPL(vnc_display_blank);

void vnc_display_cursor(const u32 *argb, int w, int h, int hot_x, int hot_y)
{
	unsigned long flags;

	local_irq_save(flags);
	vnc_user_cursor(argb, w, h, hot_x, hot_y);
	local_irq_restore(flags);
}
EXPORT_SYMBOL_GPL(vnc_display_cursor);

/* ---- input ---- */

static void vnc_pointer(struct vnc_device *vd, struct vnc_event *ev)
{
	struct input_dev *in = vd->pointer;
	int mask = ev->value2, pressed = mask & ~vd->buttons;
	int w, h;

	if (ev->code >= 0 && ev->value >= 0) {
		/* screen -> tablet coordinates */
		spin_lock(&vd->lock);
		w = vd->cur_width;
		h = vd->cur_height;
		spin_unlock(&vd->lock);
		input_report_abs(in, ABS_X, min(ev->code, w - 1) *
				 VNC_ABS_MAX / (w - 1));
		input_report_abs(in, ABS_Y, min(ev->value, h - 1) *
				 VNC_ABS_MAX / (h - 1));
	}
	input_report_key(in, BTN_LEFT, mask & 1);
	input_report_key(in, BTN_MIDDLE, mask & 2);
	input_report_key(in, BTN_RIGHT, mask & 4);
	/* the wheel "buttons" are pressed and released once a notch */
	if (pressed & 8)
		input_report_rel(in, REL_WHEEL, 1);
	if (pressed & 16)
		input_report_rel(in, REL_WHEEL, -1);
	if (pressed & 32)
		input_report_rel(in, REL_HWHEEL, -1);
	if (pressed & 64)
		input_report_rel(in, REL_HWHEEL, 1);
	input_sync(in);
	vd->buttons = mask;
}

static irqreturn_t vnc_interrupt(int irq, void *data)
{
	struct vnc_device *vd = data;
	struct vnc_event ev;

	while (os_read_file(vnc.fd, &ev, sizeof(ev)) == sizeof(ev)) {
		switch (ev.type) {
		case VNC_EV_KEY:
			if (ev.code > 0 && ev.code < KEY_CNT) {
				input_report_key(vd->keyboard, ev.code,
						 ev.value);
				input_sync(vd->keyboard);
			}
			break;
		case VNC_EV_POINTER:
			vnc_pointer(vd, &ev);
			break;
		case VNC_EV_RESIZE:
			vnc_request_size(vd, ev.code, ev.value);
			break;
		}
	}
	return IRQ_HANDLED;
}

static int vnc_input_init(struct device *parent, struct vnc_device *vd)
{
	struct input_dev *kb, *ptr;
	int key, ret;

	kb = devm_input_allocate_device(parent);
	ptr = devm_input_allocate_device(parent);
	if (!kb || !ptr)
		return -ENOMEM;

	kb->name = "UML VNC keyboard";
	kb->phys = "vnc/input0";
	kb->id.bustype = BUS_VIRTUAL;
	__set_bit(EV_KEY, kb->evbit);
	for (key = KEY_ESC; key <= KEY_MICMUTE; key++)
		__set_bit(key, kb->keybit);
	ret = input_register_device(kb);
	if (ret)
		return ret;

	ptr->name = "UML VNC tablet";
	ptr->phys = "vnc/input1";
	ptr->id.bustype = BUS_VIRTUAL;
	input_set_capability(ptr, EV_KEY, BTN_LEFT);
	input_set_capability(ptr, EV_KEY, BTN_MIDDLE);
	input_set_capability(ptr, EV_KEY, BTN_RIGHT);
	input_set_capability(ptr, EV_REL, REL_WHEEL);
	input_set_capability(ptr, EV_REL, REL_HWHEEL);
	/* a fixed range, whatever the screen's size */
	input_set_abs_params(ptr, ABS_X, 0, VNC_ABS_MAX, 0, 0);
	input_set_abs_params(ptr, ABS_Y, 0, VNC_ABS_MAX, 0, 0);
	ret = input_register_device(ptr);
	if (ret)
		return ret;

	vd->keyboard = kb;
	vd->pointer = ptr;
	return 0;
}

/* ---- device ---- */

static int vnc_probe(struct platform_device *pdev)
{
	struct vnc_device *vd;
	int ret;

	/* with another driver's display, no DRM device of its own */
	if (vnc.external)
		vd = devm_kzalloc(&pdev->dev, sizeof(*vd), GFP_KERNEL) ?:
			ERR_PTR(-ENOMEM);
	else
		vd = devm_drm_dev_alloc(&pdev->dev, &vnc_driver,
					struct vnc_device, dev);
	if (IS_ERR(vd))
		return PTR_ERR(vd);
	spin_lock_init(&vd->lock);
	INIT_WORK(&vd->hotplug_work, vnc_hotplug_work);
	INIT_DELAYED_WORK(&vd->restore_work, vnc_restore_work);
	vd->cur_width = vd->pref_width = vnc.width;
	vd->cur_height = vd->pref_height = vnc.height;
	if (!vnc.external) {
		ret = vnc_display_init(vd);
		if (ret)
			return ret;
	}
	ret = vnc_input_init(&pdev->dev, vd);
	if (ret)
		return ret;
	ret = um_request_irq(UM_IRQ_ALLOC, vnc.fd, IRQ_READ, vnc_interrupt, 0,
			     "vnc", vd);
	if (ret < 0)
		return ret;
	platform_set_drvdata(pdev, vd);
	vnc_vd = vd;
	if (vnc.external) {
		pr_info("vnc: the display is the virtio-gpu device's\n");
		return 0;
	}
	return drm_dev_register(&vd->dev, 0);
}

static struct platform_driver vnc_platform_driver = {
	.probe = vnc_probe,
	.driver = {
		.name = "uml-vnc",
		.suppress_bind_attrs = true,
	},
};

static int __init vnc_init(void)
{
	struct platform_device *pdev;
	int ret;

	if (!vnc.port)
		return 0;
	ret = vnc_user_start(vnc.addr[0] ? vnc.addr : NULL, vnc.port,
			     vnc.width, vnc.height,
			     vnc.password[0] ? vnc.password : NULL,
			     &vnc.screen);
	if (ret < 0) {
		pr_err("vnc: no display: %d\n", ret);
		return 0;
	}
	vnc.fd = ret;
	ret = platform_driver_register(&vnc_platform_driver);
	if (ret)
		return ret;
	pdev = platform_device_register_simple("uml-vnc", -1, NULL, 0);
	return PTR_ERR_OR_ZERO(pdev);
}
/* after the DRM core (drivers/gpu links after arch/um) */
late_initcall(vnc_init);
