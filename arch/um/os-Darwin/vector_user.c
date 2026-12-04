// SPDX-License-Identifier: GPL-2.0
/*
 * Host side of the vector network driver (arch/um/drivers/vector_kern.c)
 * on macOS, in place of arch/um/drivers/vector_user.c.
 *
 * The Linux transports (tap, raw, hybrid: tun devices and AF_PACKET; gre,
 * l2tpv3; bess and vde: AF_UNIX SOCK_SEQPACKET) have no macOS counterpart.
 * Instead, a network is a datagram socket that carries one Ethernet frame
 * per datagram, and a program on the other end (gvproxy, say) does the
 * networking:
 *
 *   transport=unixgram,dst=PATH[,src=PATH]
 *	An AF_UNIX datagram socket bound to src (by default a path made up
 *	in /tmp, removed at exit) and connected to dst.  This is the
 *	protocol gvproxy speaks with "-listen-vfkit unixgram://PATH", which
 *	expects the magic datagram "VFKT" first, to learn our address.
 *
 *   transport=fd,fd=N
 *	A datagram socket UML inherited as file descriptor N.
 *
 * The kernel side hands us its own struct user_msghdr and struct mmsghdr,
 * whose layout differs from macOS's struct msghdr, and macOS has no
 * sendmmsg/recvmmsg: each message is converted and sent or received on its
 * own.  struct iovec is the same on both.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <os.h>
#include <um_malloc.h>
#include "../drivers/vector_user.h"

#define TRANS_UNIXGRAM "unixgram"
#define TRANS_FD "fd"

/* the magic first datagram of gvproxy's (and vfkit's) unixgram protocol */
#define VFKIT_MAGIC "VFKT"

/* the kernel's struct user_msghdr and struct mmsghdr (linux/socket.h) */
struct linux_msghdr {
	void *msg_name;
	int msg_namelen;
	struct iovec *msg_iov;
	size_t msg_iovlen;
	void *msg_control;
	size_t msg_controllen;
	unsigned int msg_flags;
};

struct linux_mmsghdr {
	struct linux_msghdr msg_hdr;
	unsigned int msg_len;
};

char *uml_vector_fetch_arg(struct arglist *ifspec, char *token)
{
	int i;

	for (i = 0; i < ifspec->numargs; i++) {
		if (strcmp(ifspec->tokens[i], token) == 0)
			return ifspec->values[i];
	}
	return NULL;
}

/* "token=value,token=value...", as in arch/um/drivers/vector_user.c */
struct arglist *uml_parse_vector_ifspec(char *arg)
{
	struct arglist *result;
	int pos, len;
	bool parsing_token = true, next_starts = true;

	if (arg == NULL)
		return NULL;
	result = uml_kmalloc(sizeof(struct arglist), UM_GFP_KERNEL);
	if (result == NULL)
		return NULL;
	result->numargs = 0;
	len = strlen(arg);
	for (pos = 0; pos < len; pos++) {
		if (next_starts) {
			if (parsing_token) {
				if (result->numargs == MAXVARGS)
					goto cleanup;
				result->tokens[result->numargs] = arg + pos;
			} else {
				result->values[result->numargs] = arg + pos;
				result->numargs++;
			}
			next_starts = false;
		}
		if (arg[pos] == '=') {
			if (!parsing_token)
				goto cleanup;
			parsing_token = false;
			next_starts = true;
			arg[pos] = '\0';
		}
		if (arg[pos] == ',') {
			parsing_token = true;
			next_starts = true;
			arg[pos] = '\0';
		}
	}
	return result;
cleanup:
	printk(UM_KERN_ERR "vector_setup - Couldn't parse '%s'\n", arg);
	kfree(result);
	return NULL;
}

/* our socket paths, removed at exit */
#define MAX_BOUND 8
static char bound_paths[MAX_BOUND][sizeof(((struct sockaddr_un *)0)->sun_path)];
static int n_bound;

static void unlink_bound(void)
{
	int i;

	for (i = 0; i < n_bound; i++)
		unlink(bound_paths[i]);
}

static int set_path(struct sockaddr_un *sun, const char *path)
{
	memset(sun, 0, sizeof(*sun));
	sun->sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(sun->sun_path))
		return -ENAMETOOLONG;
	strcpy(sun->sun_path, path);
	sun->sun_len = SUN_LEN(sun);
	return 0;
}

/*
 * Socket buffers: macOS's defaults for local datagram sockets (net.local.
 * dgram.recvspace, 4 KiB) hold only two frames.  These are vfkit's sizes.
 */
static void size_buffers(int fd)
{
	int snd = 1 << 20, rcv = 4 << 20;

	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
}

static struct vector_fds *new_fds(int fd)
{
	struct vector_fds *result;

	result = uml_kmalloc(sizeof(struct vector_fds), UM_GFP_KERNEL);
	if (result == NULL)
		return NULL;
	/* connected or given: no per-message address */
	result->rx_fd = fd;
	result->tx_fd = fd;
	result->remote_addr = NULL;
	result->remote_addr_size = 0;
	return result;
}

static struct vector_fds *user_init_unixgram_fds(int unit,
						 struct arglist *ifspec)
{
	char *src = uml_vector_fetch_arg(ifspec, "src");
	char *dst = uml_vector_fetch_arg(ifspec, "dst");
	char auto_src[sizeof(((struct sockaddr_un *)0)->sun_path)];
	struct sockaddr_un local, remote;
	struct vector_fds *result;
	int fd, err;

	if (dst == NULL) {
		printk(UM_KERN_ERR "vec%d: unixgram needs dst=PATH\n", unit);
		return NULL;
	}
	if (src == NULL) {
		snprintf(auto_src, sizeof(auto_src), "/tmp/uml-%d-vec%d.sock",
			 getpid(), unit);
		src = auto_src;
	}
	if (set_path(&remote, dst) || set_path(&local, src)) {
		printk(UM_KERN_ERR "vec%d: socket path too long\n", unit);
		return NULL;
	}

	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0) {
		printk(UM_KERN_ERR "vec%d: socket: %s\n", unit, strerror(errno));
		return NULL;
	}
	size_buffers(fd);
	unlink(src);
	if (bind(fd, (struct sockaddr *)&local, local.sun_len) < 0) {
		printk(UM_KERN_ERR "vec%d: bind %s: %s\n", unit, src,
		       strerror(errno));
		goto out_close;
	}
	if (n_bound < MAX_BOUND) {
		if (n_bound == 0)
			atexit(unlink_bound);
		strcpy(bound_paths[n_bound++], src);
	}
	if (connect(fd, (struct sockaddr *)&remote, remote.sun_len) < 0) {
		printk(UM_KERN_ERR "vec%d: connect %s: %s\n", unit, dst,
		       strerror(errno));
		goto out_close;
	}
	if (send(fd, VFKIT_MAGIC, strlen(VFKIT_MAGIC), 0) < 0) {
		printk(UM_KERN_ERR "vec%d: send to %s: %s\n", unit, dst,
		       strerror(errno));
		goto out_close;
	}
	err = os_set_fd_block(fd, 0);
	if (err < 0) {
		printk(UM_KERN_ERR "vec%d: O_NONBLOCK: %d\n", unit, err);
		goto out_close;
	}
	result = new_fds(fd);
	if (result == NULL)
		goto out_close;
	return result;

out_close:
	close(fd);
	return NULL;
}

static struct vector_fds *user_init_fd_fds(int unit, struct arglist *ifspec)
{
	char *arg = uml_vector_fetch_arg(ifspec, "fd"), *end;
	struct vector_fds *result;
	long fd;

	if (arg == NULL) {
		printk(UM_KERN_ERR "vec%d: fd transport needs fd=N\n", unit);
		return NULL;
	}
	errno = 0;
	fd = strtol(arg, &end, 10);
	if (end == arg || *end || errno || fd < 0 || fd > INT_MAX ||
	    fcntl(fd, F_GETFD) < 0) {
		printk(UM_KERN_ERR "vec%d: bad fd '%s'\n", unit, arg);
		return NULL;
	}
	size_buffers(fd);
	os_set_fd_block(fd, 0);
	result = new_fds(fd);
	if (result == NULL)
		close(fd);
	return result;
}

struct vector_fds *uml_vector_user_open(int unit, struct arglist *parsed)
{
	char *transport;

	if (parsed == NULL) {
		printk(UM_KERN_ERR "no parsed config for unit %d\n", unit);
		return NULL;
	}
	transport = uml_vector_fetch_arg(parsed, "transport");
	if (transport == NULL) {
		printk(UM_KERN_ERR "missing transport for unit %d\n", unit);
		return NULL;
	}
	if (strcmp(transport, TRANS_UNIXGRAM) == 0)
		return user_init_unixgram_fds(unit, parsed);
	if (strcmp(transport, TRANS_FD) == 0)
		return user_init_fd_fds(unit, parsed);
	printk(UM_KERN_ERR "vec%d: transport '%s' is not available on macOS "
	       "(use unixgram or fd)\n", unit, transport);
	return NULL;
}

static void to_host(struct msghdr *m, const struct linux_msghdr *l)
{
	m->msg_name = l->msg_name;
	m->msg_namelen = l->msg_namelen;
	m->msg_iov = l->msg_iov;
	m->msg_iovlen = l->msg_iovlen;
	/* the driver passes no control messages */
	m->msg_control = NULL;
	m->msg_controllen = 0;
	m->msg_flags = 0;
}

/*
 * A full receive buffer at the other end shows as ENOBUFS (and EAGAIN):
 * for a local datagram socket nothing becomes "writable" when it drains,
 * so waiting for a write interrupt would spin.  Drop the frame instead, as
 * a full NIC queue would.
 */
static bool tx_dropped(int err)
{
	return err == EAGAIN || err == ENOBUFS;
}

int uml_vector_sendmsg(int fd, void *hdr, int flags)
{
	struct msghdr m;
	ssize_t n;

	to_host(&m, hdr);
	CATCH_EINTR(n = sendmsg(fd, &m, MSG_DONTWAIT));
	if (n < 0)
		return tx_dropped(errno) ? 0 : -errno;
	return n;
}

int uml_vector_recvmsg(int fd, void *hdr, int flags)
{
	struct linux_msghdr *l = hdr;
	ssize_t n;

	CATCH_EINTR(n = readv(fd, l->msg_iov, l->msg_iovlen));
	if (n < 0)
		return errno == EAGAIN ? 0 : -errno;
	return n;
}

int uml_vector_writev(int fd, void *hdr, int iovcount)
{
	ssize_t n;

	CATCH_EINTR(n = writev(fd, (struct iovec *)hdr, iovcount));
	if (n < 0)
		return tx_dropped(errno) ? 0 : -errno;
	return n;
}

int uml_vector_sendmmsg(int fd, void *msgvec, unsigned int vlen,
			unsigned int flags)
{
	struct linux_mmsghdr *v = msgvec;
	unsigned int i;

	for (i = 0; i < vlen; i++) {
		struct msghdr m;
		ssize_t n;

		to_host(&m, &v[i].msg_hdr);
		CATCH_EINTR(n = sendmsg(fd, &m, MSG_DONTWAIT));
		if (n < 0) {
			if (tx_dropped(errno))
				n = 0;
			else if (i == 0)
				return -errno;
			else
				break;
		}
		v[i].msg_len = n;
	}
	return i;
}

int uml_vector_recvmmsg(int fd, void *msgvec, unsigned int vlen,
			unsigned int flags)
{
	struct linux_mmsghdr *v = msgvec;
	unsigned int i;

	for (i = 0; i < vlen; i++) {
		struct msghdr m;
		ssize_t n;

		to_host(&m, &v[i].msg_hdr);
		CATCH_EINTR(n = recvmsg(fd, &m, MSG_DONTWAIT));
		if (n < 0) {
			if (i > 0 || errno == EAGAIN)
				break;
			return -errno;
		}
		v[i].msg_hdr.msg_flags = m.msg_flags;
		v[i].msg_len = n;
	}
	return i;
}

/* socket filters are for the raw and hybrid transports only */
void *uml_vector_default_bpf(const void *mac)
{
	return NULL;
}

void *uml_vector_user_bpf(char *filename)
{
	if (filename)
		printk(UM_KERN_ERR "vector: bpffile is not supported on macOS\n");
	return NULL;
}

int uml_vector_attach_bpf(int fd, void *bpf)
{
	return -EOPNOTSUPP;
}

int uml_vector_detach_bpf(int fd, void *bpf)
{
	return -EOPNOTSUPP;
}

bool uml_raw_enable_qdisc_bypass(int fd)
{
	return false;
}

bool uml_raw_enable_vnet_headers(int fd)
{
	return false;
}

bool uml_tap_enable_vnet_headers(int fd)
{
	return false;
}
