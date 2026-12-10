// SPDX-License-Identifier: GPL-2.0
/*
 * The 3D renderer of the virtio-gpu device: virglrenderer on the Mac's
 * OpenGL (4.1 core, on Metal), in a host thread of its own.  See
 * drivers/virgl_user.h for the interface with the kernel.
 *
 * GL contexts are CGL ones without a drawable: virglrenderer renders into
 * textures through framebuffer objects, and the kernel reads the shown one
 * back into the VNC screen (VGL_READ).  All of them share objects with the
 * first, which lives as long as the program: even the ones virglrenderer
 * asks for unshared, as its main context after virgl_renderer_reset() (a
 * share group of its own would hide every resource it creates from the
 * guest's contexts).
 *
 * Fences: a fence is retired when the GPU is past the commands before it;
 * virglrenderer reports that from virgl_renderer_poll(), which this thread
 * calls after each request and, while fences are outstanding, every
 * VGL_POLL_US.
 *
 * The thread takes no signals (UML's are the kernel's) and never calls
 * the kernel: it reports through the pipe and logs to stderr (virglrenderer's
 * warnings; failed requests too with VGL_DEBUG set in the environment).
 */
#define GL_SILENCE_DEPRECATION
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/uio.h>
#include <OpenGL/OpenGL.h>
#include <epoxy/gl.h>
#include <virgl/virglrenderer.h>
#include "../drivers/virgl_user.h"

/* virglrenderer.h leaves it opaque; the layout is the protocol's */
struct virgl_box {
	uint32_t x, y, z, w, h, d;
};

#define VGL_POLL_US		500
#define VGL_CURSOR_MAX		128	/* VNC_CURSOR_MAX */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static struct vgl_req *next_req;	/* the kernel's, waiting */
static int wake_fd = -1;		/* write end of the pipe */

/* the render thread's own */
static CGLPixelFormatObj pixfmt;
static CGLContextObj share_ctx;
static unsigned int fence_last;		/* the last created */
static volatile unsigned int fence_done;	/* the last retired */
static bool debug;	/* VGL_DEBUG in the environment: log failed requests */

static void vgl_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("virgl: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

static void wake_kernel(void)
{
	char c = 0;

	/* a full pipe already has the kernel's attention */
	if (write(wake_fd, &c, 1) < 0 && errno != EAGAIN)
		vgl_log("can't wake the kernel: %s\n", strerror(errno));
}

/* ---- virglrenderer's callbacks ---- */

static virgl_renderer_gl_context create_gl_context(void *cookie, int scanout,
		struct virgl_renderer_gl_ctx_param *param)
{
	CGLContextObj ctx;
	CGLError err;

	/* the Mac's OpenGL is 4.1 core: say no to more, virglrenderer asks
	 * for less */
	if (param->major_ver > 4 ||
	    (param->major_ver == 4 && param->minor_ver > 1) ||
	    param->compat_ctx)
		return NULL;
	err = CGLCreateContext(pixfmt, share_ctx, &ctx);
	if (err) {
		vgl_log("CGLCreateContext: %s\n", CGLErrorString(err));
		return NULL;
	}
	if (!share_ctx)
		share_ctx = ctx;
	return ctx;
}

static void destroy_gl_context(void *cookie, virgl_renderer_gl_context ctx)
{
	if (ctx == share_ctx)
		return;		/* the share group's root lives on */
	if (CGLGetCurrentContext() == ctx) {
		glFlush();
		CGLSetCurrentContext(NULL);
	}
	CGLDestroyContext(ctx);
}

/*
 * Apple's GL shows another context of the share group what one context did
 * to a shared object (a texture a client drew, then composited by
 * gnome-shell's context or read back for the screen) only once that context
 * has flushed: virglrenderer, made for drivers that need no such flush,
 * switches without one, so flush the context left here.
 */
static int make_current(void *cookie, int scanout, virgl_renderer_gl_context ctx)
{
	CGLContextObj cur = CGLGetCurrentContext();

	if (cur == ctx)
		return 0;
	if (cur)
		glFlush();
	return CGLSetCurrentContext(ctx) ? -1 : 0;
}

static void write_fence(void *cookie, uint32_t fence)
{
	__atomic_store_n(&fence_done, fence, __ATOMIC_RELEASE);
	wake_kernel();
}

static void log_cb(enum virgl_log_level_flags level, const char *msg, void *u)
{
	if (level >= VIRGL_LOG_LEVEL_WARNING)
		vgl_log("%s", msg);
}

static struct virgl_renderer_callbacks callbacks = {
	.version = 1,
	.write_fence = write_fence,
	.create_gl_context = create_gl_context,
	.destroy_gl_context = destroy_gl_context,
	.make_current = make_current,
};

/* ---- requests ---- */

/* virglrenderer's errors (+-errno, the Mac's) as the kernel's -errno */
static int linux_err(int err)
{
	if (err < 0)
		err = -err;
	return err ? -um_darwin_to_linux_errno(err) : 0;
}

static void read_cursor(struct vgl_req *r)
{
	uint32_t w, h, y, cw, ch;
	uint32_t *data = virgl_renderer_get_cursor_data(r->res, &w, &h);

	if (!data) {
		r->result = -EINVAL;
		return;
	}
	cw = w < VGL_CURSOR_MAX ? w : VGL_CURSOR_MAX;
	ch = h < VGL_CURSOR_MAX ? h : VGL_CURSOR_MAX;
	for (y = 0; y < ch; y++)
		memcpy((uint32_t *)r->data + y * cw, data + y * w, cw * 4);
	free(data);
	r->w = cw;
	r->h = ch;
}

static void carry_out(struct vgl_req *r)
{
	struct virgl_box box = { r->box.x, r->box.y, r->box.z,
				 r->box.w, r->box.h, r->box.d };
	struct iovec iov;
	int err = 0;

	switch (r->op) {
	case VGL_CTX_CREATE:
		err = virgl_renderer_context_create(r->ctx, r->len, r->data);
		break;
	case VGL_CTX_DESTROY:
		virgl_renderer_context_destroy(r->ctx);
		break;
	case VGL_CTX_ATTACH:
		virgl_renderer_ctx_attach_resource(r->ctx, r->res);
		break;
	case VGL_CTX_DETACH:
		virgl_renderer_ctx_detach_resource(r->ctx, r->res);
		break;
	case VGL_RES_CREATE: {
		struct virgl_renderer_resource_create_args a = {
			.handle = r->res,
			.target = r->create.target,
			.format = r->create.format,
			.bind = r->create.bind,
			.width = r->create.width,
			.height = r->create.height,
			.depth = r->create.depth,
			.array_size = r->create.array_size,
			.last_level = r->create.last_level,
			.nr_samples = r->create.nr_samples,
			.flags = r->create.flags,
		};
		err = virgl_renderer_resource_create(&a, NULL, 0);
		break;
	}
	case VGL_RES_UNREF:
	case VGL_DETACH: {
		struct iovec *old;
		int n;

		virgl_renderer_resource_detach_iov(r->res, &old, &n);
		if (r->op == VGL_RES_UNREF)
			virgl_renderer_resource_unref(r->res);
		break;
	}
	case VGL_ATTACH:
		err = virgl_renderer_resource_attach_iov(r->res,
				(struct iovec *)r->iov, r->niov);
		break;
	case VGL_TRANSFER_TO:
		err = virgl_renderer_transfer_write_iov(r->res, r->ctx,
				r->level, r->stride, r->layer_stride, &box,
				r->offset, NULL, 0);
		break;
	case VGL_TRANSFER_FROM:
		err = virgl_renderer_transfer_read_iov(r->res, r->ctx,
				r->level, r->stride, r->layer_stride, &box,
				r->offset, NULL, 0);
		break;
	case VGL_SUBMIT:
		err = virgl_renderer_submit_cmd(r->data, r->ctx, r->len / 4);
		break;
	case VGL_FENCE:
		err = virgl_renderer_create_fence(r->fence, r->ctx);
		if (!err)
			fence_last = r->fence;
		break;
	case VGL_READ:
		iov.iov_base = r->data;
		iov.iov_len = (size_t)(box.h - 1) * r->stride + box.w * 4;
		err = virgl_renderer_transfer_read_iov(r->res, 0, 0, r->stride,
				0, &box, 0, &iov, 1);
		break;
	case VGL_CURSOR:
		read_cursor(r);
		break;
	case VGL_CAPSET:
		virgl_renderer_fill_caps(r->set, r->version, r->data);
		/* it asks GL for limits the Mac's doesn't know, and the
		 * GL_INVALID_ENUM left would fail whichever guest command
		 * virglrenderer checks next in the current context */
		while (glGetError() != GL_NO_ERROR)
			;
		break;
	case VGL_RESET:
		virgl_renderer_reset();
		fence_last = fence_done;
		break;
	default:
		err = EINVAL;
	}
	if (!err)
		return;
	r->result = linux_err(err);
	if (debug)
		vgl_log("request %d (resource %u, context %u) failed: %d\n",
			r->op, r->res, r->ctx, err);
}

static bool fences_outstanding(void)
{
	return fence_last != __atomic_load_n(&fence_done, __ATOMIC_ACQUIRE);
}

static void *render_thread(void *arg)
{
	struct vgl_req *r;
	struct timespec ts;

	for (;;) {
		pthread_mutex_lock(&lock);
		while (!next_req) {
			if (!fences_outstanding()) {
				pthread_cond_wait(&cond, &lock);
				continue;
			}
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += VGL_POLL_US * 1000;
			if (ts.tv_nsec >= 1000000000) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000;
			}
			/* E* names are Linux ones here (linux_errno.h) */
			if (um_darwin_to_linux_errno(pthread_cond_timedwait(&cond,
					&lock, &ts)) == ETIMEDOUT) {
				pthread_mutex_unlock(&lock);
				virgl_renderer_poll();
				pthread_mutex_lock(&lock);
			}
		}
		r = next_req;
		next_req = NULL;
		pthread_mutex_unlock(&lock);

		r->result = 0;
		carry_out(r);
		__atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
		wake_kernel();
		if (fences_outstanding())
			virgl_renderer_poll();
	}
	return NULL;
}

void vgl_user_queue(struct vgl_req *req)
{
	pthread_mutex_lock(&lock);
	next_req = req;
	pthread_cond_signal(&cond);
	pthread_mutex_unlock(&lock);
}

unsigned int vgl_user_fence(void)
{
	return __atomic_load_n(&fence_done, __ATOMIC_ACQUIRE);
}

/* ---- start ---- */

struct start {
	struct vgl_info *info;
	int result;
	bool started;
};

static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start_cond = PTHREAD_COND_INITIALIZER;

static int start_renderer(struct vgl_info *info)
{
	CGLPixelFormatAttribute attrs[] = {
		kCGLPFAOpenGLProfile,
		(CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
		kCGLPFAAccelerated,
		kCGLPFAAllowOfflineRenderers,
		0
	};
	GLint n;
	CGLError err;
	int i, ret;

	err = CGLChoosePixelFormat(attrs, &pixfmt, &n);
	if (err || !pixfmt) {
		vgl_log("no accelerated OpenGL 4.1: %s\n", CGLErrorString(err));
		return -ENODEV;
	}
	virgl_set_log_callback(log_cb, NULL, NULL);
	/* virglrenderer wants a cookie, though these callbacks need none */
	ret = virgl_renderer_init(&callbacks, 0, &callbacks);
	if (ret) {
		vgl_log("virgl_renderer_init: %d\n", ret);
		return -ENODEV;
	}
	for (i = 0; i < VGL_NCAPSETS; i++)
		virgl_renderer_get_cap_set(i + 1, &info->capset_max_ver[i],
					   &info->capset_max_size[i]);
	snprintf(info->renderer, sizeof(info->renderer), "%s %s, OpenGL %s",
		 glGetString(GL_VENDOR), glGetString(GL_RENDERER),
		 glGetString(GL_VERSION));
	return 0;
}

static void *start_thread(void *arg)
{
	struct start *s = arg;
	int ret = start_renderer(s->info);

	pthread_mutex_lock(&start_lock);
	s->result = ret;
	s->started = true;
	pthread_cond_signal(&start_cond);
	pthread_mutex_unlock(&start_lock);
	if (!ret)
		render_thread(NULL);
	return NULL;
}

int vgl_user_start(struct vgl_info *info)
{
	struct start s = { .info = info };
	sigset_t all, old;
	pthread_t t;
	int fds[2], err;

	debug = getenv("VGL_DEBUG") != NULL;
	if (pipe(fds))
		return -um_darwin_to_linux_errno(errno);
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	fcntl(fds[1], F_SETFL, O_NONBLOCK);
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	wake_fd = fds[1];

	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	err = pthread_create(&t, NULL, start_thread, &s);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (err) {
		close(fds[0]);
		close(fds[1]);
		return -EAGAIN;
	}
	pthread_detach(t);
	pthread_mutex_lock(&start_lock);
	while (!s.started)
		pthread_cond_wait(&start_cond, &start_lock);
	pthread_mutex_unlock(&start_lock);
	if (s.result) {
		close(fds[0]);
		close(fds[1]);
		wake_fd = -1;
		return s.result;
	}
	return fds[0];
}
