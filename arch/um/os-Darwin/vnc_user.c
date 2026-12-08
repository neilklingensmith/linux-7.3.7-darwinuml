// SPDX-License-Identifier: GPL-2.0
/*
 * Host side of the UML VNC display (see ../drivers/vnc_user.h): a VNC
 * (RFB 3.8) server for the screen the kernel's KMS driver draws into.
 *
 * Threads: one accepts connections; each client has its own, which reads
 * the client's messages and sends it the parts of the screen that changed.
 * They never call into the kernel: input goes to it as struct vnc_event
 * records on a pipe it reads from an IRQ, and the kernel tells them about
 * changes through vnc_user_damage(), which wakes each client thread
 * through a pipe of its own.  All signals are blocked in these threads, so
 * UML's (SIGALRM, SIGIO, ...) go to the kernel's.
 *
 * Encoding: Raw only, in whatever true-colour pixel format the client
 * asks for.  Cursor: when the kernel gives one (vnc_user_cursor(), from a
 * display with a cursor plane), clients that take the Cursor
 * pseudo-encoding get its shape and draw it themselves; others see none.  Authentication: none, or VNC authentication (DES, from
 * CommonCrypto) when a password is set.
 *
 * Size: when the kernel changes the screen's size (vnc_user_resize()),
 * clients are told with the DesktopSize or ExtendedDesktopSize
 * pseudo-encoding, whichever they take; one that takes neither is
 * disconnected, to reconnect at the new size.  A client's SetDesktopSize
 * (its window was resized) goes to the kernel as a VNC_EV_RESIZE event:
 * the guest's compositor may or may not switch to that size, so the reply
 * waits for the change, or for RESIZE_TIMEOUT_MS, and gives the size the
 * screen then has.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <CommonCrypto/CommonCryptor.h>
#include <linux/input-event-codes.h>
#include <os.h>
#include "../drivers/vnc_user.h"

#define MAX_CLIENTS	8
#define DESKTOP_NAME	"UML"
#define RESIZE_TIMEOUT_MS	5000

/* pseudo-encodings */
#define ENC_DESKTOP_SIZE		(-223)
#define ENC_EXTENDED_DESKTOP_SIZE	(-308)
#define ENC_CURSOR			(-239)

/* ExtendedDesktopSize reasons and results */
#define EDS_SERVER	0	/* the server changed the size */
#define EDS_CLIENT	1	/* reply to this client's request */
#define EDS_OTHER	2	/* another client's request */
#define EDS_OK		0
#define EDS_INVALID	3

struct pixfmt {
	uint8_t bpp, depth, big_endian, true_colour;
	uint16_t rmax, gmax, bmax;
	uint8_t rshift, gshift, bshift;
};

/* the screen's own format: XRGB8888, little-endian */
static const struct pixfmt native_pf = {
	32, 24, 0, 1, 255, 255, 255, 16, 8, 0
};

struct rect {
	int x1, y1, x2, y2;	/* x2, y2 exclusive; empty if x1 >= x2 */
};

struct client {
	int sock;
	int wake[2];		/* damage -> this client's thread */
	/* under lock */
	struct rect dirty;	/* changed since last sent */
	bool desktop_size;	/* takes DesktopSize */
	bool ext_desktop_size;	/* takes ExtendedDesktopSize */
	bool size_pending;	/* tell it the size */
	int size_reason, size_status;	/* ExtendedDesktopSize's */
	bool gone;		/* cannot follow a size change: disconnect */
	bool cursor_enc;	/* takes the Cursor pseudo-encoding */
	bool cursor_pending;	/* send it the cursor */
	/* the rest is the client thread's own */
	uint64_t resize_deadline;	/* its SetDesktopSize waits until */
	struct pixfmt pf;
	bool want_update;	/* an update request is outstanding */
	bool mac_keys;		/* Apple's Screen Sharing: Alt is Command */
	struct rect requested;
	unsigned char keys[(KEY_MAX + 1) / 8];	/* pressed, to release on exit */
	int buttons;
	unsigned char *out;	/* encoding buffer */
	size_t out_size;
	unsigned char *cbuf;	/* the cursor, encoded */
	size_t cbuf_size;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct client *clients[MAX_CLIENTS];
static uint32_t *screen;	/* room for VNC_MAX_WIDTH x VNC_MAX_HEIGHT */
static int width, height;	/* written under lock */
/* the cursor (under lock): ARGB8888, premultiplied; none if cur_w is 0 */
static uint32_t cur_pix[VNC_CURSOR_MAX * VNC_CURSOR_MAX];
static int cur_w, cur_h, cur_hot_x, cur_hot_y;
static struct client *resizer;	/* whose SetDesktopSize waits (under lock) */
static int listen_sock = -1;
static int event_fd = -1;		/* write end of the event pipe */
static unsigned char des_key[8];
static bool use_password;

/*
 * For the server's threads: printk is the kernel's, and must only be called
 * from the kernel's thread (UML finds the current task from the stack).
 */
static void note(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("vnc: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

static void rect_union(struct rect *r, const struct rect *a)
{
	if (a->x1 >= a->x2 || a->y1 >= a->y2)
		return;
	if (r->x1 >= r->x2 || r->y1 >= r->y2) {
		*r = *a;
		return;
	}
	if (a->x1 < r->x1)
		r->x1 = a->x1;
	if (a->y1 < r->y1)
		r->y1 = a->y1;
	if (a->x2 > r->x2)
		r->x2 = a->x2;
	if (a->y2 > r->y2)
		r->y2 = a->y2;
}

static bool rect_empty(const struct rect *r)
{
	return r->x1 >= r->x2 || r->y1 >= r->y2;
}

static void rect_clip(struct rect *r, const struct rect *to)
{
	if (r->x1 < to->x1)
		r->x1 = to->x1;
	if (r->y1 < to->y1)
		r->y1 = to->y1;
	if (r->x2 > to->x2)
		r->x2 = to->x2;
	if (r->y2 > to->y2)
		r->y2 = to->y2;
}

/* ---- I/O ---- */

static int read_full(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;

	while (len) {
		ssize_t n = read(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

static void put16(unsigned char *p, unsigned int v)
{
	p[0] = v >> 8;
	p[1] = v;
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

static unsigned int get16(const unsigned char *p)
{
	return (p[0] << 8) | p[1];
}

static uint32_t get32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

/* ---- input ---- */

static void send_event(int type, int code, int value, int value2)
{
	struct vnc_event ev = { type, code, value, value2 };

	write_full(event_fd, &ev, sizeof(ev));
}

/* X keysym -> Linux key code (US layout; 0: none) */
static int keysym_to_key(uint32_t ks)
{
	static const unsigned char ascii[0x60] = {
		/* 0x20 */ KEY_SPACE, KEY_1, KEY_APOSTROPHE, KEY_3, KEY_4,
		KEY_5, KEY_7, KEY_APOSTROPHE, KEY_9, KEY_0, KEY_8, KEY_EQUAL,
		KEY_COMMA, KEY_MINUS, KEY_DOT, KEY_SLASH,
		/* 0x30 */ KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6,
		KEY_7, KEY_8, KEY_9, KEY_SEMICOLON, KEY_SEMICOLON, KEY_COMMA,
		KEY_EQUAL, KEY_DOT, KEY_SLASH,
		/* 0x40 */ KEY_2, KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F,
		KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O,
		/* 0x50 */ KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V,
		KEY_W, KEY_X, KEY_Y, KEY_Z, KEY_LEFTBRACE, KEY_BACKSLASH,
		KEY_RIGHTBRACE, KEY_6, KEY_MINUS,
		/* 0x60 */ KEY_GRAVE, KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F,
		KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O,
		/* 0x70 */ KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V,
		KEY_W, KEY_X, KEY_Y, KEY_Z, KEY_LEFTBRACE, KEY_BACKSLASH,
		KEY_RIGHTBRACE, KEY_GRAVE, 0,
	};
	static const struct { uint16_t ks; uint16_t key; } special[] = {
		{ 0xff08, KEY_BACKSPACE }, { 0xff09, KEY_TAB },
		{ 0xff0d, KEY_ENTER }, { 0xff13, KEY_PAUSE },
		{ 0xff14, KEY_SCROLLLOCK }, { 0xff15, KEY_SYSRQ },
		{ 0xff1b, KEY_ESC }, { 0xff50, KEY_HOME }, { 0xff51, KEY_LEFT },
		{ 0xff52, KEY_UP }, { 0xff53, KEY_RIGHT }, { 0xff54, KEY_DOWN },
		{ 0xff55, KEY_PAGEUP }, { 0xff56, KEY_PAGEDOWN },
		{ 0xff57, KEY_END }, { 0xff61, KEY_SYSRQ },
		{ 0xff63, KEY_INSERT }, { 0xff67, KEY_COMPOSE },
		{ 0xff7f, KEY_NUMLOCK }, { 0xff8d, KEY_KPENTER },
		{ 0xff95, KEY_KP7 }, { 0xff96, KEY_KP4 }, { 0xff97, KEY_KP8 },
		{ 0xff98, KEY_KP6 }, { 0xff99, KEY_KP2 }, { 0xff9a, KEY_KP9 },
		{ 0xff9b, KEY_KP3 }, { 0xff9c, KEY_KP1 }, { 0xff9d, KEY_KP5 },
		{ 0xff9e, KEY_KP0 }, { 0xff9f, KEY_KPDOT },
		{ 0xffaa, KEY_KPASTERISK }, { 0xffab, KEY_KPPLUS },
		{ 0xffad, KEY_KPMINUS }, { 0xffae, KEY_KPDOT },
		{ 0xffaf, KEY_KPSLASH }, { 0xffb0, KEY_KP0 }, { 0xffb1, KEY_KP1 },
		{ 0xffb2, KEY_KP2 }, { 0xffb3, KEY_KP3 }, { 0xffb4, KEY_KP4 },
		{ 0xffb5, KEY_KP5 }, { 0xffb6, KEY_KP6 }, { 0xffb7, KEY_KP7 },
		{ 0xffb8, KEY_KP8 }, { 0xffb9, KEY_KP9 }, { 0xffbd, KEY_KPEQUAL },
		{ 0xffbe, KEY_F1 }, { 0xffbf, KEY_F2 }, { 0xffc0, KEY_F3 },
		{ 0xffc1, KEY_F4 }, { 0xffc2, KEY_F5 }, { 0xffc3, KEY_F6 },
		{ 0xffc4, KEY_F7 }, { 0xffc5, KEY_F8 }, { 0xffc6, KEY_F9 },
		{ 0xffc7, KEY_F10 }, { 0xffc8, KEY_F11 }, { 0xffc9, KEY_F12 },
		{ 0xffe1, KEY_LEFTSHIFT }, { 0xffe2, KEY_RIGHTSHIFT },
		{ 0xffe3, KEY_LEFTCTRL }, { 0xffe4, KEY_RIGHTCTRL },
		/*
		 * Meta_L/R are Alt, as in X's PC keymaps.  Super_L/R are the
		 * logo key.  (The Mac's Screen Sharing sends Option as Meta_L
		 * and Command as Alt_L: see key_event().)
		 */
		{ 0xffe5, KEY_CAPSLOCK }, { 0xffe7, KEY_LEFTALT },
		{ 0xffe8, KEY_RIGHTALT }, { 0xffe9, KEY_LEFTALT },
		{ 0xffea, KEY_RIGHTALT }, { 0xffeb, KEY_LEFTMETA },
		{ 0xffec, KEY_RIGHTMETA }, { 0xffff, KEY_DELETE },
		{ 0xfe03, KEY_RIGHTALT },	/* ISO_Level3_Shift (AltGr) */
	};
	unsigned int i;

	if (ks >= 0x20 && ks < 0x80)
		return ascii[ks - 0x20];
	for (i = 0; i < sizeof(special) / sizeof(special[0]); i++)
		if (special[i].ks == ks)
			return special[i].key;
	return 0;
}

static void key_event(struct client *c, int down, uint32_t keysym)
{
	int key = keysym_to_key(keysym);

	/*
	 * Apple's Screen Sharing sends Command (left or right) as Alt_L and
	 * Option as Meta_L: make Command the logo key (Super), as on a PC
	 * keyboard's key in the same place; Option is then Alt (Meta_L's
	 * mapping).
	 */
	if (c->mac_keys && (keysym == 0xffe9 || keysym == 0xffea))
		key = keysym == 0xffe9 ? KEY_LEFTMETA : KEY_RIGHTMETA;
	if (!key)
		return;
	if (down)
		c->keys[key / 8] |= 1 << (key % 8);
	else
		c->keys[key / 8] &= ~(1 << (key % 8));
	send_event(VNC_EV_KEY, key, down ? 1 : 0, 0);
}

static void pointer_event(struct client *c, int mask, int x, int y)
{
	int w, h;

	pthread_mutex_lock(&lock);
	w = width;
	h = height;
	pthread_mutex_unlock(&lock);
	if (x >= w)
		x = w - 1;
	if (y >= h)
		y = h - 1;
	c->buttons = mask;
	send_event(VNC_EV_POINTER, x, y, mask);
}

/* a client is gone: let go of what it held down */
static void release_input(struct client *c)
{
	int key;

	for (key = 0; key <= KEY_MAX; key++)
		if (c->keys[key / 8] & (1 << (key % 8)))
			send_event(VNC_EV_KEY, key, 0, 0);
	if (c->buttons)
		send_event(VNC_EV_POINTER, -1, -1, 0);
}

/* ---- screen updates ---- */

static void wake(struct client *c)
{
	char b = 0;

	(void)write(c->wake[1], &b, 1);	/* full: it is awake anyway */
}

void vnc_user_damage(int x, int y, int w, int h)
{
	struct rect r = { x, y, x + w, y + h };
	int i;

	pthread_mutex_lock(&lock);
	for (i = 0; i < MAX_CLIENTS; i++) {
		if (!clients[i])
			continue;
		rect_union(&clients[i]->dirty, &r);
		wake(clients[i]);
	}
	pthread_mutex_unlock(&lock);
}

void vnc_user_blank(int blank)
{
	static int on;
	int w, h;

	/*
	 * Say when the guest first shows something (its compositor set a
	 * mode): a launcher waits for this before it opens a viewer.
	 */
	if (on != !blank) {
		on = !blank;
		note("display %s\n", on ? "on" : "off");
	}
	if (!blank)
		return;	/* the kernel redraws everything when it switches on */
	pthread_mutex_lock(&lock);
	w = width;
	h = height;
	memset(screen, 0, (size_t)w * h * 4);
	pthread_mutex_unlock(&lock);
	vnc_user_damage(0, 0, w, h);
}

/* under lock: tell c the size (an ExtendedDesktopSize reason and result) */
static void size_news(struct client *c, int reason, int status)
{
	c->size_pending = true;
	c->size_reason = reason;
	c->size_status = status;
	wake(c);
}

void vnc_user_cursor(const unsigned int *argb, int w, int h, int hot_x,
		     int hot_y)
{
	int i;

	if (w <= 0 || h <= 0 || w > VNC_CURSOR_MAX || h > VNC_CURSOR_MAX)
		w = h = 0;
	pthread_mutex_lock(&lock);
	cur_w = w;
	cur_h = h;
	cur_hot_x = hot_x < 0 ? 0 : hot_x >= w ? w - 1 : hot_x;
	cur_hot_y = hot_y < 0 ? 0 : hot_y >= h ? h - 1 : hot_y;
	if (w)
		memcpy(cur_pix, argb, (size_t)w * h * 4);
	for (i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = clients[i];

		if (c && c->cursor_enc) {
			c->cursor_pending = true;
			wake(c);
		}
	}
	pthread_mutex_unlock(&lock);
}

void vnc_user_resize(int w, int h)
{
	int i;

	if (w < VNC_MIN_WIDTH || h < VNC_MIN_HEIGHT || w > VNC_MAX_WIDTH ||
	    h > VNC_MAX_HEIGHT)
		return;
	pthread_mutex_lock(&lock);
	width = w;
	height = h;
	memset(screen, 0, (size_t)w * h * 4);
	for (i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = clients[i];

		if (!c)
			continue;
		c->dirty = (struct rect){ 0, 0, w, h };
		if (c->ext_desktop_size)
			size_news(c, c == resizer ? EDS_CLIENT :
				  resizer ? EDS_OTHER : EDS_SERVER, EDS_OK);
		else if (c->desktop_size)
			size_news(c, EDS_SERVER, EDS_OK);
		else
			c->gone = true;
		wake(c);
	}
	resizer = NULL;
	pthread_mutex_unlock(&lock);
}

static unsigned int scale(unsigned int v, unsigned int max)
{
	return max == 255 ? v : (v * max + 127) / 255;
}

/*
 * Convert a rectangle of the screen (stride pixels a row) to the client's
 * pixel format.  The kernel may resize the screen meanwhile: the buffer
 * stays big enough, and clients get the new size and contents next.
 */
/* one XRGB8888 pixel in the client's format */
static unsigned char *put_pixel(const struct pixfmt *pf, uint32_t p,
				unsigned char *out)
{
	uint32_t v = scale((p >> 16) & 0xff, pf->rmax) << pf->rshift |
		scale((p >> 8) & 0xff, pf->gmax) << pf->gshift |
		scale(p & 0xff, pf->bmax) << pf->bshift;

	switch (pf->bpp / 8) {
	case 1:
		*out++ = v;
		break;
	case 2:
		if (pf->big_endian) {
			*out++ = v >> 8;
			*out++ = v;
		} else {
			*out++ = v;
			*out++ = v >> 8;
		}
		break;
	default:
		if (pf->big_endian) {
			put32(out, v);
		} else {
			out[0] = v;
			out[1] = v >> 8;
			out[2] = v >> 16;
			out[3] = v >> 24;
		}
		out += 4;
	}
	return out;
}

/*
 * The cursor as a Cursor pseudo-rectangle: its hotspot, size, pixels in
 * the client's format, then a bitmask of the visible ones (a row's bits
 * from the most significant, rows padded to a byte).  No cursor is sent
 * as a transparent one of a pixel.  Under lock.
 */
static size_t cursor_size(const struct client *c)
{
	int w = cur_w ? cur_w : 1, h = cur_w ? cur_h : 1;

	return 12 + (size_t)w * h * (c->pf.bpp / 8) + (size_t)(w + 7) / 8 * h;
}

static unsigned char *put_cursor(struct client *c, unsigned char *p)
{
	int w = cur_w ? cur_w : 1, h = cur_w ? cur_h : 1;
	int x, y, mrow = (w + 7) / 8;
	unsigned char *mask;

	put16(p, cur_w ? cur_hot_x : 0);
	put16(p + 2, cur_w ? cur_hot_y : 0);
	put16(p + 4, w);
	put16(p + 6, h);
	put32(p + 8, (uint32_t)ENC_CURSOR);
	p += 12;
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			p = put_pixel(&c->pf, cur_w ? cur_pix[y * w + x] : 0, p);
	mask = p;
	memset(mask, 0, (size_t)mrow * h);
	for (y = 0; cur_w && y < h; y++)
		for (x = 0; x < w; x++)
			if (cur_pix[y * w + x] >> 24 >= 0x80)
				mask[y * mrow + x / 8] |= 0x80 >> (x % 8);
	return mask + (size_t)mrow * h;
}

static unsigned char *encode_raw(struct client *c, const struct rect *r,
				 int stride, unsigned char *out)
{
	const struct pixfmt *pf = &c->pf;
	int x, y;

	for (y = r->y1; y < r->y2; y++) {
		const uint32_t *row = screen + (size_t)y * stride;

		if (!memcmp(pf, &native_pf, sizeof(*pf))) {
			memcpy(out, row + r->x1, (r->x2 - r->x1) * 4);
			out += (r->x2 - r->x1) * 4;
			continue;
		}
		for (x = r->x1; x < r->x2; x++)
			out = put_pixel(pf, row[x], out);
	}
	return out;
}

/* the screen's size, as a DesktopSize or ExtendedDesktopSize rectangle */
static unsigned char *put_size(struct client *c, unsigned char *p, int w,
			       int h, int reason, int status)
{
	if (!c->ext_desktop_size) {
		put16(p, 0);
		put16(p + 2, 0);
		put16(p + 4, w);
		put16(p + 6, h);
		put32(p + 8, (uint32_t)ENC_DESKTOP_SIZE);
		return p + 12;
	}
	put16(p, reason);
	put16(p + 2, status);
	put16(p + 4, w);
	put16(p + 6, h);
	put32(p + 8, (uint32_t)ENC_EXTENDED_DESKTOP_SIZE);
	p[12] = 1;		/* one screen */
	p[13] = p[14] = p[15] = 0;
	put32(p + 16, 0);	/* its id */
	put16(p + 20, 0);	/* x, y */
	put16(p + 22, 0);
	put16(p + 24, w);
	put16(p + 26, h);
	put32(p + 28, 0);	/* flags */
	return p + 32;
}

/* send the size if it is news, and what changed in the requested area */
static int send_update(struct client *c)
{
	struct rect r;
	size_t size;
	unsigned char *p;
	bool size_pending;
	size_t clen = 0;
	int w, h, reason, status, n;

	pthread_mutex_lock(&lock);
	if (c->gone) {
		pthread_mutex_unlock(&lock);
		return -1;
	}
	w = width;
	h = height;
	size_pending = c->size_pending;
	reason = c->size_reason;
	status = c->size_status;
	c->size_pending = false;
	if (size_pending) {
		/*
		 * The size goes alone, as the update's last (only)
		 * rectangle, as RFB says it must: the client then asks for
		 * the new screen, all of which is news.  (The Mac's Screen
		 * Sharing reset the connection when screen contents followed
		 * the size in the same update.)
		 */
		r = (struct rect){ 0, 0, 0, 0 };
		c->dirty = (struct rect){ 0, 0, w, h };
	} else {
		rect_clip(&c->requested, &(struct rect){ 0, 0, w, h });
		r = c->dirty;
		rect_clip(&r, &c->requested);
		/* what is outside the requested area stays dirty for later */
		if (r.x1 == c->dirty.x1 && r.y1 == c->dirty.y1 &&
		    r.x2 == c->dirty.x2 && r.y2 == c->dirty.y2)
			c->dirty = (struct rect){ 0, 0, 0, 0 };
		/* a new cursor goes with the next update that is not a size */
		if (c->cursor_pending) {
			size = cursor_size(c);
			if (size > c->cbuf_size) {
				free(c->cbuf);
				c->cbuf = malloc(size);
				c->cbuf_size = c->cbuf ? size : 0;
			}
			if (c->cbuf) {
				clen = put_cursor(c, c->cbuf) - c->cbuf;
				c->cursor_pending = false;
			}
		}
	}
	pthread_mutex_unlock(&lock);
	if (rect_empty(&r) && !size_pending && !clen)
		return 0;

	size = 4 + 32 + clen + 12 +
		(size_t)(r.x2 - r.x1) * (r.y2 - r.y1) * (c->pf.bpp / 8);
	if (size > c->out_size) {
		free(c->out);
		c->out = malloc(size);
		if (!c->out)
			return -1;
		c->out_size = size;
	}
	p = c->out;
	p[0] = 0;	/* FramebufferUpdate */
	p[1] = 0;
	n = 0;
	p += 4;
	if (size_pending) {
		p = put_size(c, p, w, h, reason, status);
		n++;
	}
	if (clen) {
		memcpy(p, c->cbuf, clen);
		p += clen;
		n++;
	}
	if (!rect_empty(&r)) {
		put16(p, r.x1);
		put16(p + 2, r.y1);
		put16(p + 4, r.x2 - r.x1);
		put16(p + 6, r.y2 - r.y1);
		put32(p + 8, 0);	/* Raw */
		p = encode_raw(c, &r, w, p + 12);
		n++;
	}
	put16(c->out + 2, n);
	c->want_update = false;
	return write_full(c->sock, c->out, p - c->out);
}

/* ---- protocol ---- */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* its SetDesktopSize was not followed in time: reply with the size as is */
static void resize_timeout(struct client *c)
{
	c->resize_deadline = 0;
	pthread_mutex_lock(&lock);
	if (resizer == c) {
		resizer = NULL;
		size_news(c, EDS_CLIENT, EDS_OK);
	}
	pthread_mutex_unlock(&lock);
}

static bool pixfmt_ok(const struct pixfmt *pf)
{
	return pf->true_colour &&
		(pf->bpp == 8 || pf->bpp == 16 || pf->bpp == 32) &&
		pf->rmax && pf->gmax && pf->bmax &&
		pf->rshift < 32 && pf->gshift < 32 && pf->bshift < 32;
}

static int handle_message(struct client *c)
{
	unsigned char b[20];

	if (read_full(c->sock, b, 1))
		return -1;
	switch (b[0]) {
	case 0:		/* SetPixelFormat */
		if (read_full(c->sock, b + 1, 19))
			return -1;
		{
			struct pixfmt pf = {
				b[4], b[5], b[6], b[7], get16(b + 8),
				get16(b + 10), get16(b + 12), b[14], b[15], b[16]
			};

			if (!pixfmt_ok(&pf)) {
				note("unsupported pixel format (%d bpp, true colour %d)\n",
				     pf.bpp, pf.true_colour);
				return -1;
			}
			c->pf = pf;
		}
		return 0;
	case 2: {	/* SetEncodings: we send Raw, which all clients take */
		unsigned int n;
		unsigned char e[4];
		bool ds = false, eds = false, cur = false, mac = false;
		char list[256];
		int len = 0;

		if (read_full(c->sock, b + 1, 3))
			return -1;
		for (n = get16(b + 2); n; n--) {
			int32_t enc;

			if (read_full(c->sock, e, 4))
				return -1;
			enc = (int32_t)get32(e);
			ds |= enc == ENC_DESKTOP_SIZE;
			eds |= enc == ENC_EXTENDED_DESKTOP_SIZE;
			cur |= enc == ENC_CURSOR;
			/* Apple's own encodings: the Mac's Screen Sharing */
			mac |= enc == 1002 || enc == 1011;
			if (len < (int)sizeof(list) - 16)
				len += snprintf(list + len, sizeof(list) - len,
						" %d", enc);
		}
		note("client encodings:%s\n", len ? list : " none");
		if (mac && !c->mac_keys)
			note("client is the Mac's Screen Sharing: Command is Super, Option is Alt\n");
		c->mac_keys = mac;
		pthread_mutex_lock(&lock);
		c->desktop_size = ds;
		/* the first time: confirm we take SetDesktopSize */
		if (eds && !c->ext_desktop_size)
			size_news(c, EDS_SERVER, EDS_OK);
		c->ext_desktop_size = eds;
		c->cursor_pending = cur && (cur_w || c->cursor_enc);
		c->cursor_enc = cur;
		pthread_mutex_unlock(&lock);
		return 0;
	}
	case 3: {	/* FramebufferUpdateRequest */
		struct rect r;

		if (read_full(c->sock, b + 1, 9))
			return -1;
		r.x1 = get16(b + 2);
		r.y1 = get16(b + 4);
		r.x2 = r.x1 + get16(b + 6);
		r.y2 = r.y1 + get16(b + 8);
		pthread_mutex_lock(&lock);
		rect_clip(&r, &(struct rect){ 0, 0, width, height });
		c->requested = r;
		c->want_update = true;
		if (!b[1])	/* not incremental: send it all */
			rect_union(&c->dirty, &r);
		pthread_mutex_unlock(&lock);
		return 0;
	}
	case 4:		/* KeyEvent */
		if (read_full(c->sock, b + 1, 7))
			return -1;
		key_event(c, b[1], get32(b + 4));
		return 0;
	case 5:		/* PointerEvent */
		if (read_full(c->sock, b + 1, 5))
			return -1;
		pointer_event(c, b[1], get16(b + 2), get16(b + 4));
		return 0;
	case 6: {	/* ClientCutText: no clipboard, skip it */
		uint32_t len;
		char skip[256];

		if (read_full(c->sock, b + 1, 7))
			return -1;
		len = get32(b + 4);
		if (len & 0x80000000)	/* extended clipboard format */
			len = -len;
		while (len) {
			uint32_t n = len < sizeof(skip) ? len : sizeof(skip);

			if (read_full(c->sock, skip, n))
				return -1;
			len -= n;
		}
		return 0;
	}
	case 251: {	/* SetDesktopSize */
		unsigned char screen_rec[16];
		int w, h, n, status = EDS_OK;
		bool now = false;

		if (read_full(c->sock, b + 1, 7))
			return -1;
		w = get16(b + 2);
		h = get16(b + 4);
		for (n = b[6]; n; n--)	/* the layout: one screen here */
			if (read_full(c->sock, screen_rec, 16))
				return -1;
		if (w < VNC_MIN_WIDTH || h < VNC_MIN_HEIGHT ||
		    w > VNC_MAX_WIDTH || h > VNC_MAX_HEIGHT || !b[6])
			status = EDS_INVALID;
		pthread_mutex_lock(&lock);
		if (status != EDS_OK || (w == width && h == height)) {
			size_news(c, EDS_CLIENT, status);
			now = true;
		} else {
			resizer = c;
		}
		pthread_mutex_unlock(&lock);
		if (!now) {
			c->resize_deadline = now_ms() + RESIZE_TIMEOUT_MS;
			send_event(VNC_EV_RESIZE, w, h, 0);
		}
		return 0;
	}
	default:
		note("unknown client message %d\n", b[0]);
		return -1;
	}
}

/* VNC authentication: the challenge, DES-encrypted with the password */
static bool vnc_auth(struct client *c)
{
	unsigned char challenge[16], response[16], expect[16];
	size_t moved;

	arc4random_buf(challenge, sizeof(challenge));
	if (write_full(c->sock, challenge, 16) ||
	    read_full(c->sock, response, 16))
		return false;
	if (CCCrypt(kCCEncrypt, kCCAlgorithmDES, kCCOptionECBMode, des_key,
		    kCCKeySizeDES, NULL, challenge, 16, expect, 16,
		    &moved) != kCCSuccess || moved != 16)
		return false;
	return !memcmp(expect, response, 16);
}

static int handshake(struct client *c)
{
	static const char reason[] = "authentication failed";
	unsigned char b[32];
	int minor, type = use_password ? 2 : 1;
	bool ok = true;

	if (write_full(c->sock, "RFB 003.008\n", 12) || read_full(c->sock, b, 12))
		return -1;
	if (memcmp(b, "RFB 003.", 8))
		return -1;
	minor = (b[8] - '0') * 100 + (b[9] - '0') * 10 + (b[10] - '0');
	if (minor >= 7) {
		b[0] = 1;
		b[1] = type;
		if (write_full(c->sock, b, 2) || read_full(c->sock, b, 1))
			return -1;
		if (b[0] != type)
			return -1;
	} else {	/* 3.3: the server picks */
		put32(b, type);
		if (write_full(c->sock, b, 4))
			return -1;
	}
	if (type == 2)
		ok = vnc_auth(c);
	if (type == 2 || minor >= 8) {	/* SecurityResult */
		put32(b, ok ? 0 : 1);
		if (write_full(c->sock, b, 4))
			return -1;
		if (!ok && minor >= 8) {
			put32(b, sizeof(reason) - 1);
			write_full(c->sock, b, 4);
			write_full(c->sock, reason, sizeof(reason) - 1);
		}
	}
	if (!ok)
		return -1;
	if (read_full(c->sock, b, 1))	/* ClientInit: shared flag */
		return -1;
	/* ServerInit */
	pthread_mutex_lock(&lock);
	put16(b, width);
	put16(b + 2, height);
	pthread_mutex_unlock(&lock);
	b[4] = native_pf.bpp;
	b[5] = native_pf.depth;
	b[6] = native_pf.big_endian;
	b[7] = native_pf.true_colour;
	put16(b + 8, native_pf.rmax);
	put16(b + 10, native_pf.gmax);
	put16(b + 12, native_pf.bmax);
	b[14] = native_pf.rshift;
	b[15] = native_pf.gshift;
	b[16] = native_pf.bshift;
	b[17] = b[18] = b[19] = 0;
	put32(b + 20, sizeof(DESKTOP_NAME) - 1);
	memcpy(b + 24, DESKTOP_NAME, sizeof(DESKTOP_NAME) - 1);
	return write_full(c->sock, b, 24 + sizeof(DESKTOP_NAME) - 1);
}

static void *client_thread(void *arg)
{
	struct client *c = arg;
	int i;

	c->pf = native_pf;
	if (handshake(c))
		goto out;
	for (;;) {
		struct pollfd p[2] = {
			{ .fd = c->sock, .events = POLLIN },
			{ .fd = c->wake[0], .events = POLLIN },
		};
		int timeout = -1;

		if (c->resize_deadline) {
			uint64_t t = now_ms();

			if (t >= c->resize_deadline)
				resize_timeout(c);
			else
				timeout = c->resize_deadline - t;
		}
		if (poll(p, 2, timeout) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents) {
			char buf[64];

			while (read(c->wake[0], buf, sizeof(buf)) > 0)
				;
		}
		if (p[0].revents && handle_message(c))
			break;
		if (c->want_update && send_update(c))
			break;
	}
	release_input(c);
out:
	pthread_mutex_lock(&lock);
	for (i = 0; i < MAX_CLIENTS; i++)
		if (clients[i] == c)
			clients[i] = NULL;
	if (resizer == c)
		resizer = NULL;
	pthread_mutex_unlock(&lock);
	close(c->sock);
	close(c->wake[0]);
	close(c->wake[1]);
	free(c->out);
	free(c->cbuf);
	free(c);
	return NULL;
}

static void *accept_thread(void *arg)
{
	for (;;) {
		struct client *c;
		pthread_t t;
		int sock, one = 1, i;

		sock = accept(listen_sock, NULL, NULL);
		if (sock < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			note("accept: error %d\n", errno);
			return NULL;
		}
		setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
		c = calloc(1, sizeof(*c));
		if (!c || pipe(c->wake)) {
			free(c);
			close(sock);
			continue;
		}
		c->sock = sock;
		fcntl(sock, F_SETFD, FD_CLOEXEC);
		for (i = 0; i < 2; i++) {
			fcntl(c->wake[i], F_SETFL, O_NONBLOCK);
			fcntl(c->wake[i], F_SETFD, FD_CLOEXEC);
		}
		pthread_mutex_lock(&lock);
		for (i = 0; i < MAX_CLIENTS && clients[i]; i++)
			;
		if (i < MAX_CLIENTS)
			clients[i] = c;
		pthread_mutex_unlock(&lock);
		if (i == MAX_CLIENTS ||
		    pthread_create(&t, NULL, client_thread, c)) {
			pthread_mutex_lock(&lock);
			if (i < MAX_CLIENTS)
				clients[i] = NULL;
			pthread_mutex_unlock(&lock);
			close(sock);
			close(c->wake[0]);
			close(c->wake[1]);
			free(c);
			continue;
		}
		pthread_detach(t);
	}
	return NULL;
}

static unsigned char bit_reverse(unsigned char b)
{
	b = (b & 0xf0) >> 4 | (b & 0x0f) << 4;
	b = (b & 0xcc) >> 2 | (b & 0x33) << 2;
	return (b & 0xaa) >> 1 | (b & 0x55) << 1;
}

int vnc_user_start(const char *addr, int port, int w, int h,
		   const char *password, void **fb)
{
	struct sockaddr_in sin = { .sin_len = sizeof(sin),
				   .sin_family = AF_INET };
	int fds[2], one = 1, err, i;
	sigset_t all, old;
	pthread_t t;

	if (w < VNC_MIN_WIDTH || h < VNC_MIN_HEIGHT || w > VNC_MAX_WIDTH ||
	    h > VNC_MAX_HEIGHT || port <= 0 || port > 65535)
		return -EINVAL;
	sin.sin_port = htons(port);
	if (!addr || !strcmp(addr, "localhost"))
		addr = "127.0.0.1";
	if (inet_pton(AF_INET, addr, &sin.sin_addr) != 1) {
		printk(UM_KERN_ERR "vnc: bad address %s\n", addr);
		return -EINVAL;
	}
	if (password) {
		/* VNC's DES key: the password's first 8 bytes, bits reversed */
		for (i = 0; i < 8 && password[i]; i++)
			des_key[i] = bit_reverse(password[i]);
		use_password = true;
	}

	width = w;
	height = h;
	/* the largest screen: pages are only used as far as it reaches */
	screen = mmap(NULL, (size_t)VNC_MAX_WIDTH * VNC_MAX_HEIGHT * 4,
		      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (screen == MAP_FAILED)
		return -ENOMEM;

	listen_sock = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_sock < 0)
		return -errno;
	setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(listen_sock, (struct sockaddr *)&sin, sizeof(sin)) ||
	    listen(listen_sock, 4)) {
		err = -errno;
		printk(UM_KERN_ERR "vnc: can't listen on %s:%d: %d\n", addr,
		       port, -err);
		close(listen_sock);
		return err;
	}
	if (pipe(fds)) {
		err = -errno;
		close(listen_sock);
		return err;
	}
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	fcntl(listen_sock, F_SETFD, FD_CLOEXEC);
	event_fd = fds[1];

	/* the server's threads take no signals: UML's are the kernel's */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	err = pthread_create(&t, NULL, accept_thread, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (err) {
		close(fds[0]);
		close(fds[1]);
		close(listen_sock);
		return -EAGAIN;
	}
	pthread_detach(t);
	*fb = screen;
	printk(UM_KERN_INFO "vnc: %dx%d screen on %s:%d%s\n", w, h, addr, port,
	       use_password ? ", password required" : "");
	return fds[0];
}
