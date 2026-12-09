/* SPDX-License-Identifier: GPL-2.0 */
/*
 * 3D for the virtio-gpu device (virtio_gpu_um.c): the interface to its
 * renderer in the host program (os-Darwin/virgl_user.c), virglrenderer on
 * the Mac's OpenGL.
 *
 * virglrenderer is not thread-safe and wants its GL contexts current on
 * one thread, so a host thread of its own carries out every request, in
 * order.  The kernel's worker hands one over with vgl_user_queue() and
 * sleeps; the host thread sets its "done" and writes a byte to the pipe
 * whose read end vgl_user_start() returns, so the kernel finishes it from
 * an IRQ.  The same byte reports retired fences: vgl_user_fence() is the
 * last fence retired.
 *
 * Memory: iovecs and data pointers are the kernel's own addresses (guest
 * physical memory is mapped in the host program at the same addresses).
 * An iovec array given with VGL_ATTACH must stay until VGL_DETACH or
 * VGL_RES_UNREF has been carried out.
 */
#ifndef __UM_VIRGL_USER_H
#define __UM_VIRGL_USER_H

/* laid out as struct iovec */
struct vgl_iov {
	void *base;
	unsigned long len;
};

struct vgl_box {
	unsigned int x, y, z, w, h, d;
};

/* the fields of virtio_gpu_resource_create_3d */
struct vgl_create {
	unsigned int target, format, bind, width, height, depth;
	unsigned int array_size, last_level, nr_samples, flags;
};

enum {
	VGL_CTX_CREATE = 1,	/* ctx, data/len: debug name */
	VGL_CTX_DESTROY,	/* ctx */
	VGL_CTX_ATTACH,		/* ctx, res */
	VGL_CTX_DETACH,		/* ctx, res */
	VGL_RES_CREATE,		/* res, create */
	VGL_RES_UNREF,		/* res (its backing detached first) */
	VGL_ATTACH,		/* res, iov/niov */
	VGL_DETACH,		/* res */
	VGL_TRANSFER_TO,	/* res, ctx, level, stride, layer_stride, box, offset */
	VGL_TRANSFER_FROM,	/* as VGL_TRANSFER_TO */
	VGL_SUBMIT,		/* ctx, data/len (bytes, a multiple of 4) */
	VGL_FENCE,		/* ctx, fence */
	/* res's box to data (the screen's), rows stride bytes apart */
	VGL_READ,
	/* res's cursor image to data (ARGB, VNC_CURSOR_MAX square at
	 * most, rows w apart): w and h set */
	VGL_CURSOR,
	VGL_CAPSET,		/* set, version: its caps to data (len) */
	VGL_RESET,		/* drop every context and resource */
};

struct vgl_req {
	int op;
	unsigned int ctx, res;
	unsigned int level, stride, layer_stride;
	unsigned long long offset;
	struct vgl_box box;
	struct vgl_create create;
	struct vgl_iov *iov;
	unsigned int niov;
	void *data;
	unsigned int len;
	unsigned int set, version;
	unsigned int fence;
	/* out */
	int result;		/* 0, or a negative Linux errno */
	int w, h;
	int done;		/* set (release) when carried out */
};

#define VGL_NCAPSETS	2	/* VIRGL and VIRGL2 */
struct vgl_info {
	unsigned int capset_max_ver[VGL_NCAPSETS];
	unsigned int capset_max_size[VGL_NCAPSETS];
	char renderer[128];	/* GL vendor, renderer, version */
};

/* the renderer's thread started: the pipe's read end, or a negative errno */
int vgl_user_start(struct vgl_info *info);
void vgl_user_queue(struct vgl_req *req);
unsigned int vgl_user_fence(void);

#endif
