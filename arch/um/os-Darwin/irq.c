// SPDX-License-Identifier: GPL-2.0
/*
 * IRQ event source for UML on macOS: kqueue in place of epoll.
 *
 * On Linux, UML learns that an fd is ready from SIGIO (O_ASYNC) and then
 * asks epoll which fds.  macOS only raises SIGIO for some kinds of fd, so a
 * watcher thread here waits on the kqueue itself and sends SIGIO to the
 * kernel thread whenever new events are queued.  The kernel-side IRQ code
 * then drains the kqueue through the os_*_epoll_* calls below.
 */
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/event.h>
#include <irq_user.h>
#include <os.h>
#include <um_malloc.h>

#define UM_EV_IN	0x1
#define UM_EV_OUT	0x4
#define UM_EV_HUP	0x10

static int kq = -1;
static int watch_kq = -1;
static pthread_t kernel_thread;
static pthread_t watcher;

#define MAX_EVENTS 64

static struct kevent events[MAX_EVENTS];

void *os_epoll_get_data_pointer(int index)
{
	return events[index].udata;
}

int os_epoll_triggered(int index, int mask)
{
	struct kevent *ev = &events[index];
	int got = 0;

	if (ev->filter == EVFILT_READ)
		got = UM_EV_IN;
	else if (ev->filter == EVFILT_WRITE)
		got = UM_EV_OUT;
	if (ev->flags & (EV_EOF | EV_ERROR))
		got |= UM_EV_HUP;
	return got & mask;
}

int os_event_mask(enum um_irq_type irq_type)
{
	if (irq_type == IRQ_READ)
		return UM_EV_IN | UM_EV_HUP;
	if (irq_type == IRQ_WRITE)
		return UM_EV_OUT;
	return 0;
}

/* Runs with every signal blocked: os_setup_epoll() creates it so */
static void *kq_watcher(void *unused)
{
	struct kevent ev;

	for (;;) {
		int n = kevent(watch_kq, NULL, 0, &ev, 1, NULL);

		if (n > 0)
			pthread_kill(kernel_thread, SIGIO);
		else if (n < 0 && errno != EINTR)
			break;
	}
	return NULL;
}

int os_setup_epoll(void)
{
	struct kevent ev;
	sigset_t all, old;
	int err;

	kq = kqueue();
	if (kq < 0)
		return -errno;
	watch_kq = kqueue();
	if (watch_kq < 0)
		return -errno;
	EV_SET(&ev, kq, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
	if (kevent(watch_kq, &ev, 1, NULL, 0, NULL) < 0)
		return -errno;
	kernel_thread = pthread_self();
	/*
	 * A thread starts with its creator's signal mask.  Create the watcher
	 * with everything blocked, or a process-directed SIGALRM can reach it
	 * before it could block it, and UML's (per-thread) signal state then
	 * loses the timer tick.
	 */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	err = pthread_create(&watcher, NULL, kq_watcher, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (err)
		return -um_darwin_to_linux_errno(err);
	return kq;
}

int os_waiting_for_events_epoll(void)
{
	struct timespec zero = { 0, 0 };
	int n;

	n = kevent(kq, NULL, 0, events, MAX_EVENTS, &zero);
	if (n < 0) {
		int err = -errno;

		if (err != -EINTR)
			printk(UM_KERN_ERR "os_waiting_for_events: kevent "
			       "returned %d, error = %d\n", n, -err);
		return err;
	}
	return n;
}

static int kq_change(int fd, int filter, int flags, void *data)
{
	struct kevent ev;

	EV_SET(&ev, fd, filter, flags, 0, 0, data);
	return kevent(kq, &ev, 1, NULL, 0, NULL);
}

int os_add_epoll_fd(int mask, int fd, void *data)
{
	/* edge-triggered, like the EPOLLET UML uses on Linux */
	int flags = EV_ADD | EV_CLEAR;

	if (kq_change(fd, EVFILT_READ, (mask & UM_EV_IN) ? flags : EV_DELETE,
		      data) < 0 && (mask & UM_EV_IN)) {
		printk(UM_KERN_ERR "kevent add read err fd %d, %d\n", fd, errno);
		return -errno;
	}
	if (kq_change(fd, EVFILT_WRITE, (mask & UM_EV_OUT) ? flags : EV_DELETE,
		      data) < 0 && (mask & UM_EV_OUT)) {
		printk(UM_KERN_ERR "kevent add write err fd %d, %d\n", fd, errno);
		return -errno;
	}
	return 0;
}

int os_mod_epoll_fd(int mask, int fd, void *data)
{
	return os_add_epoll_fd(mask, fd, data);
}

int os_del_epoll_fd(int fd)
{
	/* quiet: used as IO off on fds that may not be registered */
	kq_change(fd, EVFILT_READ, EV_DELETE, NULL);
	kq_change(fd, EVFILT_WRITE, EV_DELETE, NULL);
	return 0;
}

void os_set_ioignore(void)
{
	signal(SIGIO, SIG_IGN);
}

void os_close_epoll_fd(void)
{
	/* Needed so we do not leak an fd when rebooting */
	os_close_file(kq);
}
