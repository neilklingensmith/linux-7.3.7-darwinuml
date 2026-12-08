// SPDX-License-Identifier: GPL-2.0
/*
 * hostfs's host side on macOS: hostfs_user.c's interface (hostfs.h) on
 * Darwin's calls.  errno reads as Linux's numbers here (os-Darwin/host),
 * so -errno is what the kernel expects; file modes and d_type values are
 * the same on both systems.
 *
 * What differs from hostfs_user.c:
 *  - stat: lstat()/fstat() for statx(); birth time from st_birthtimespec;
 *    device numbers split with Darwin's major()/minor();
 *  - directory positions: hostfs reopens a directory for each readdir()
 *    and seeks to the position it was at, but telldir()'s cookies are only
 *    good in the stream they came from, so a position here is the number
 *    of entries read: seek_dir() rewinds and skips that many;
 *  - rename2: renameatx_np() (RENAME_EXCL, RENAME_SWAP) for renameat2()'s
 *    RENAME_NOREPLACE and RENAME_EXCHANGE;
 *  - statfs: Darwin's struct statfs, whose names are at most NAME_MAX;
 *  - fdatasync is fsync.
 */
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
/* the kernel's file offset type, which hostfs.h uses (macOS has off_t) */
typedef long long loff_t;
#include "hostfs.h"

/* renameat2()'s flags, as the kernel passes them */
#define LINUX_RENAME_NOREPLACE	(1 << 0)
#define LINUX_RENAME_EXCHANGE	(1 << 1)

static void stat_to_hostfs(const struct stat *buf, struct hostfs_stat *p)
{
	p->ino = buf->st_ino;
	p->mode = buf->st_mode;
	p->nlink = buf->st_nlink;
	p->uid = buf->st_uid;
	p->gid = buf->st_gid;
	p->size = buf->st_size;
	p->atime.tv_sec = buf->st_atimespec.tv_sec;
	p->atime.tv_nsec = buf->st_atimespec.tv_nsec;
	p->ctime.tv_sec = buf->st_ctimespec.tv_sec;
	p->ctime.tv_nsec = buf->st_ctimespec.tv_nsec;
	p->mtime.tv_sec = buf->st_mtimespec.tv_sec;
	p->mtime.tv_nsec = buf->st_mtimespec.tv_nsec;
	p->btime.tv_sec = buf->st_birthtimespec.tv_sec;
	p->btime.tv_nsec = buf->st_birthtimespec.tv_nsec;
	p->blksize = buf->st_blksize;
	p->blocks = buf->st_blocks;
	p->rdev.maj = major(buf->st_rdev);
	p->rdev.min = minor(buf->st_rdev);
	p->dev.maj = major(buf->st_dev);
	p->dev.min = minor(buf->st_dev);
}

int stat_file(const char *path, struct hostfs_stat *p, int fd)
{
	struct stat buf;

	if ((fd >= 0 ? fstat(fd, &buf) : lstat(path, &buf)) < 0)
		return -errno;
	stat_to_hostfs(&buf, p);
	return 0;
}

int access_file(char *path, int r, int w, int x)
{
	int mode = 0;

	if (r)
		mode = R_OK;
	if (w)
		mode |= W_OK;
	if (x)
		mode |= X_OK;
	if (access(path, mode) != 0)
		return -errno;
	return 0;
}

int open_file(char *path, int r, int w, int append)
{
	int mode = 0, fd;

	if (r && !w)
		mode = O_RDONLY;
	else if (!r && w)
		mode = O_WRONLY;
	else if (r && w)
		mode = O_RDWR;
	else
		panic("Impossible mode in open_file");

	if (append)
		mode |= O_APPEND;
	fd = open(path, mode | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	return fd;
}

/* a directory stream and how many entries have been read from it */
struct hostfs_dir {
	DIR *dir;
	unsigned long long pos;
};

void *open_dir(char *path, int *err_out)
{
	struct hostfs_dir *d = malloc(sizeof(*d));

	if (!d) {
		*err_out = ENOMEM;
		return NULL;
	}
	d->dir = opendir(path);
	if (!d->dir) {
		*err_out = errno;
		free(d);
		return NULL;
	}
	d->pos = 0;
	return d;
}

void seek_dir(void *stream, unsigned long long pos)
{
	struct hostfs_dir *d = stream;

	rewinddir(d->dir);
	d->pos = 0;
	while (d->pos < pos && readdir(d->dir))
		d->pos++;
}

char *read_dir(void *stream, unsigned long long *pos_out,
	       unsigned long long *ino_out, int *len_out,
	       unsigned int *type_out)
{
	struct hostfs_dir *d = stream;
	struct dirent *ent;

	ent = readdir(d->dir);
	if (ent == NULL)
		return NULL;
	d->pos++;
	*len_out = ent->d_namlen;
	*ino_out = ent->d_ino;
	*type_out = ent->d_type;
	*pos_out = d->pos;
	return ent->d_name;
}

int read_file(int fd, unsigned long long *offset, char *buf, int len)
{
	ssize_t n = pread(fd, buf, len, *offset);

	if (n < 0)
		return -errno;
	*offset += n;
	return n;
}

int write_file(int fd, unsigned long long *offset, const char *buf, int len)
{
	ssize_t n = pwrite(fd, buf, len, *offset);

	if (n < 0)
		return -errno;
	*offset += n;
	return n;
}

int lseek_file(int fd, long long offset, int whence)
{
	if (lseek(fd, offset, whence) < 0)
		return -errno;
	return 0;
}

int fsync_file(int fd, int datasync)
{
	if (fsync(fd) < 0)
		return -errno;
	return 0;
}

int replace_file(int oldfd, int fd)
{
	return dup2(oldfd, fd);
}

void close_file(void *stream)
{
	close(*((int *) stream));
}

void close_dir(void *stream)
{
	struct hostfs_dir *d = stream;

	closedir(d->dir);
	free(d);
}

int file_create(char *name, int mode)
{
	int fd = open(name, O_CREAT | O_RDWR | O_CLOEXEC, mode);

	if (fd < 0)
		return -errno;
	return fd;
}

int set_attr(const char *file, struct hostfs_iattr *attrs, int fd)
{
	struct hostfs_stat st;
	struct timespec times[2];
	int err;

	if (attrs->ia_valid & HOSTFS_ATTR_MODE) {
		if (fd >= 0) {
			if (fchmod(fd, attrs->ia_mode) != 0)
				return -errno;
		} else if (chmod(file, attrs->ia_mode) != 0) {
			return -errno;
		}
	}
	if (attrs->ia_valid & HOSTFS_ATTR_UID) {
		if (fd >= 0) {
			if (fchown(fd, attrs->ia_uid, -1))
				return -errno;
		} else if (lchown(file, attrs->ia_uid, -1)) {
			return -errno;
		}
	}
	if (attrs->ia_valid & HOSTFS_ATTR_GID) {
		if (fd >= 0) {
			if (fchown(fd, -1, attrs->ia_gid))
				return -errno;
		} else if (lchown(file, -1, attrs->ia_gid)) {
			return -errno;
		}
	}
	if (attrs->ia_valid & HOSTFS_ATTR_SIZE) {
		if (fd >= 0) {
			if (ftruncate(fd, attrs->ia_size))
				return -errno;
		} else if (truncate(file, attrs->ia_size)) {
			return -errno;
		}
	}

	/* times, to the nanosecond; UTIME_OMIT keeps the other */
	if (attrs->ia_valid & (HOSTFS_ATTR_ATIME_SET | HOSTFS_ATTR_MTIME_SET)) {
		times[0].tv_sec = 0;
		times[0].tv_nsec = UTIME_OMIT;
		times[1] = times[0];
		if (attrs->ia_valid & HOSTFS_ATTR_ATIME_SET) {
			times[0].tv_sec = attrs->ia_atime.tv_sec;
			times[0].tv_nsec = attrs->ia_atime.tv_nsec;
		}
		if (attrs->ia_valid & HOSTFS_ATTR_MTIME_SET) {
			times[1].tv_sec = attrs->ia_mtime.tv_sec;
			times[1].tv_nsec = attrs->ia_mtime.tv_nsec;
		}
		if (fd >= 0) {
			if (futimens(fd, times) != 0)
				return -errno;
		} else if (utimensat(AT_FDCWD, file, times,
				     AT_SYMLINK_NOFOLLOW) != 0) {
			return -errno;
		}
	}

	/* Note: ctime is not handled */
	if (attrs->ia_valid & (HOSTFS_ATTR_ATIME | HOSTFS_ATTR_MTIME)) {
		err = stat_file(file, &st, fd);
		if (err != 0)
			return err;
		attrs->ia_atime = st.atime;
		attrs->ia_mtime = st.mtime;
	}
	return 0;
}

int make_symlink(const char *from, const char *to)
{
	if (symlink(to, from))
		return -errno;
	return 0;
}

int unlink_file(const char *file)
{
	if (unlink(file))
		return -errno;
	return 0;
}

int do_mkdir(const char *file, int mode)
{
	if (mkdir(file, mode))
		return -errno;
	return 0;
}

int hostfs_do_rmdir(const char *file)
{
	if (rmdir(file))
		return -errno;
	return 0;
}

int do_mknod(const char *file, int mode, unsigned int maj, unsigned int min)
{
	/* a FIFO or socket needs no device; devices need root on macOS */
	if (mknod(file, mode, (S_ISCHR(mode) || S_ISBLK(mode)) ?
		  makedev(maj, min) : 0))
		return -errno;
	return 0;
}

int link_file(const char *to, const char *from)
{
	if (link(to, from))
		return -errno;
	return 0;
}

int hostfs_do_readlink(char *file, char *buf, int size)
{
	ssize_t n = readlink(file, buf, size);

	if (n < 0)
		return -errno;
	if (n < size)
		buf[n] = '\0';
	return n;
}

int rename_file(char *from, char *to)
{
	if (rename(from, to) < 0)
		return -errno;
	return 0;
}

int rename2_file(char *from, char *to, unsigned int flags)
{
	unsigned int dflags = 0;

	if (flags & ~(LINUX_RENAME_NOREPLACE | LINUX_RENAME_EXCHANGE))
		return -EINVAL;
	if (flags & LINUX_RENAME_NOREPLACE)
		dflags |= RENAME_EXCL;
	if (flags & LINUX_RENAME_EXCHANGE)
		dflags |= RENAME_SWAP;
	if (renameatx_np(AT_FDCWD, from, AT_FDCWD, to, dflags) < 0)
		return -errno;
	return 0;
}

int do_statfs(char *root, long *bsize_out, long long *blocks_out,
	      long long *bfree_out, long long *bavail_out,
	      long long *files_out, long long *ffree_out,
	      void *fsid_out, int fsid_size, long *namelen_out)
{
	struct statfs buf;

	if (statfs(root, &buf) < 0)
		return -errno;

	*bsize_out = buf.f_bsize;
	*blocks_out = buf.f_blocks;
	*bfree_out = buf.f_bfree;
	*bavail_out = buf.f_bavail;
	*files_out = buf.f_files;
	*ffree_out = buf.f_ffree;
	memcpy(fsid_out, &buf.f_fsid,
	       sizeof(buf.f_fsid) > fsid_size ? fsid_size :
	       sizeof(buf.f_fsid));
	*namelen_out = NAME_MAX;
	return 0;
}
