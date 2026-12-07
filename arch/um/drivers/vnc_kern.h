/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The VNC display's screen, for a display driver other than vnc_kern.c's
 * own (vnc=...,display=virtio): the virtio-gpu device of virtio_gpu_um.c.
 * The VNC driver keeps the keyboard, the pointer and the server.
 *
 * vnc_display_attach() hands over the screen (XRGB8888, a stride of
 * width * 4, room for VNC_MAX_WIDTH x VNC_MAX_HEIGHT) and the preferred
 * size, and from then on calls ops->request_size(), from an IRQ, when a
 * VNC client asks for a size (its window's).  The display driver copies
 * what changed into the screen and reports it with vnc_display_damage();
 * it sets a new size with vnc_display_set_size() before drawing at it.
 */
#ifndef __UM_VNC_KERN_H
#define __UM_VNC_KERN_H

#include <linux/types.h>

struct vnc_display_ops {
	void (*request_size)(void *data, int width, int height);
};

/* VNC is running and wants an external display */
bool vnc_display_wanted(void);
/* the screen, or NULL if VNC wants no external display or has one */
void *vnc_display_attach(const struct vnc_display_ops *ops, void *data,
			 int *width, int *height);
void vnc_display_detach(void);
void vnc_display_set_size(int width, int height);
void vnc_display_damage(int x, int y, int w, int h);
/* 1: off (black), 0: on */
void vnc_display_blank(int blank);
/* premultiplied ARGB8888, w x h (at most VNC_CURSOR_MAX); w 0: none */
void vnc_display_cursor(const u32 *argb, int w, int h, int hot_x, int hot_y);

#endif
