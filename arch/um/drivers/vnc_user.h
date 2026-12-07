/* SPDX-License-Identifier: GPL-2.0 */
/*
 * UML display served over VNC: the interface between the kernel driver
 * (vnc_kern.c: a DRM/KMS device and two input devices) and the VNC server
 * in the host program (os-Darwin/vnc_user.c).
 *
 * The host owns the screen: width x height pixels of XRGB8888, a stride of
 * width * 4 bytes, in a buffer big enough for VNC_MAX_WIDTH x VNC_MAX_HEIGHT.
 * The kernel copies what changed into it and reports the rectangle with
 * vnc_user_damage(); when the display's mode changes it sets the new size
 * with vnc_user_resize() first.  Keyboard and pointer input from VNC
 * clients, and their requests for a screen size (their window's), come
 * back as struct vnc_event records on a pipe the kernel reads from an IRQ.
 */
#ifndef __UM_VNC_USER_H
#define __UM_VNC_USER_H

struct vnc_event {
	int type;
	int code;
	int value;
	int value2;
};

/* code: Linux key code (KEY_*), value: 1 pressed, 0 released */
#define VNC_EV_KEY	1
/* code: x, value: y, value2: RFB button mask (1 left, 2 middle, 4 right,
 * 8/16 wheel up/down, 32/64 wheel left/right) */
#define VNC_EV_POINTER	2
/* a client asks for a screen of code x value pixels (its window's size) */
#define VNC_EV_RESIZE	3

#define VNC_MIN_WIDTH	320
#define VNC_MIN_HEIGHT	200
#define VNC_MAX_WIDTH	8192
#define VNC_MAX_HEIGHT	8192
/* the largest cursor shape */
#define VNC_CURSOR_MAX	128

/*
 * Listen on addr:port (addr NULL: 127.0.0.1) for VNC clients of a screen
 * of width x height; with a password, clients must give it (VNC
 * authentication), otherwise none is asked.  Returns the read end of the
 * event pipe (non-blocking) and sets *fb to the screen, or a negative
 * errno.
 */
extern int vnc_user_start(const char *addr, int port, int width, int height,
			  const char *password, void **fb);
/* the kernel changed this part of the screen */
extern void vnc_user_damage(int x, int y, int w, int h);
/*
 * The screen is now width x height (a mode change): it starts black, and
 * clients are told the new size (or, if they cannot take a change of size,
 * disconnected).
 */
extern void vnc_user_resize(int width, int height);
/* the display was switched off (1) or on (0): clients see black when off */
extern void vnc_user_blank(int blank);
/*
 * The cursor's shape is w x h pixels of premultiplied ARGB8888 (copied),
 * with its hotspot at hot_x, hot_y; w or h 0: no cursor.  Clients that
 * take the Cursor pseudo-encoding draw it where their pointer is.
 */
extern void vnc_user_cursor(const unsigned int *argb, int w, int h,
			    int hot_x, int hot_y);

#endif
