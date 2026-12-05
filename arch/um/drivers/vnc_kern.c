// SPDX-License-Identifier: GPL-2.0
/*
 * A display for UML, served over VNC by the host program.
 *
 *   vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD]
 *
 * gives UML a KMS display device (/dev/dri/card0) of one fixed mode, a
 * keyboard and an absolute pointer (a tablet), and has the host listen on
 * ADDR:PORT (default 127.0.0.1) for VNC clients, who see the screen and
 * drive the keyboard and pointer.  Compositors (mutter, ...) use it as
 * they would a simple display with no GPU: they render in software into
 * dumb buffers.  There is no text console on it (UML has no VTs).
 *
 * The screen lives in the host (vnc_user.h): each commit copies the
 * damaged parts of the framebuffer there.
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

#define DRIVER_NAME	"umvnc"

static struct {
	char addr[64];
	int port;
	int width, height;
	char password[64];
	void *screen;		/* the host's */
	int fd;			/* events from the host */
} vnc = { .width = 1280, .height = 800 };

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
		} else if (sscanf(opt, "%dx%d", &w, &h) == 2 &&
			   w >= 320 && h >= 200 && w <= 8192 && h <= 8192) {
			vnc.width = w;
			vnc.height = h;
		} else {
			goto bad;
		}
	}
	return 1;
bad:
	pr_err("vnc: expected vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD]\n");
	vnc.port = 0;
	return 1;
}
__setup("vnc=", vnc_setup);
__uml_help(vnc_setup,
"vnc=[ADDR:]PORT[,WIDTHxHEIGHT][,password=PASSWORD]\n"
"    A display (KMS device, keyboard, pointer) served to VNC clients on\n"
"    ADDR:PORT (default address 127.0.0.1, size 1280x800).\n\n"
);

struct vnc_device {
	struct drm_device dev;
	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct input_dev *keyboard;
	struct input_dev *pointer;
	int buttons;
};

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
	struct drm_atomic_helper_damage_iter iter;
	const unsigned int pitch = vnc.width * 4;
	struct drm_rect damage;
	int dx, dy, idx;

	if (!fb || !plane_state->visible)
		return;
	if (!drm_dev_enter(plane->dev, &idx))
		return;

	/* framebuffer -> screen coordinates */
	dx = plane_state->dst.x1 - (plane_state->src.x1 >> 16);
	dy = plane_state->dst.y1 - (plane_state->src.y1 >> 16);
	drm_atomic_helper_damage_iter_init(&iter, old_state, plane_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		struct drm_rect dst = damage;
		struct iosys_map map;

		drm_rect_translate(&dst, dx, dy);
		if (dst.x1 < 0 || dst.y1 < 0 || dst.x2 > vnc.width ||
		    dst.y2 > vnc.height || !drm_rect_visible(&dst))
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

/* the one mode: the screen's size at 60 Hz */
static int vnc_connector_get_modes(struct drm_connector *connector)
{
	struct drm_display_mode *mode = drm_mode_create(connector->dev);
	int w = vnc.width, h = vnc.height;

	if (!mode)
		return 0;
	mode->hdisplay = w;
	mode->hsync_start = w + 48;
	mode->hsync_end = w + 80;
	mode->htotal = w + 160;
	mode->vdisplay = h;
	mode->vsync_start = h + 3;
	mode->vsync_end = h + 9;
	mode->vtotal = h + 23;
	mode->clock = mode->htotal * mode->vtotal * 60 / 1000;
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	/* 96 dpi */
	connector->display_info.width_mm = w * 254 / 960;
	connector->display_info.height_mm = h * 254 / 960;
	return 1;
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
	if (mode->hdisplay != vnc.width || mode->vdisplay != vnc.height)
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
	dev->mode_config.min_width = vnc.width;
	dev->mode_config.min_height = vnc.height;
	dev->mode_config.max_width = vnc.width;
	dev->mode_config.max_height = vnc.height;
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

/* ---- input ---- */

static void vnc_pointer(struct vnc_device *vd, struct vnc_event *ev)
{
	struct input_dev *in = vd->pointer;
	int mask = ev->value2, pressed = mask & ~vd->buttons;

	if (ev->code >= 0 && ev->value >= 0) {
		input_report_abs(in, ABS_X, ev->code);
		input_report_abs(in, ABS_Y, ev->value);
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
	input_set_abs_params(ptr, ABS_X, 0, vnc.width - 1, 0, 0);
	input_set_abs_params(ptr, ABS_Y, 0, vnc.height - 1, 0, 0);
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

	vd = devm_drm_dev_alloc(&pdev->dev, &vnc_driver, struct vnc_device,
				dev);
	if (IS_ERR(vd))
		return PTR_ERR(vd);
	ret = vnc_display_init(vd);
	if (ret)
		return ret;
	ret = vnc_input_init(&pdev->dev, vd);
	if (ret)
		return ret;
	ret = um_request_irq(UM_IRQ_ALLOC, vnc.fd, IRQ_READ, vnc_interrupt, 0,
			     "vnc", vd);
	if (ret < 0)
		return ret;
	platform_set_drvdata(pdev, vd);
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
