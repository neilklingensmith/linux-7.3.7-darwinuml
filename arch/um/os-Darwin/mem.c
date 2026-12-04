// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mount.h>
#include <init.h>
#include <kern_util.h>
#include <os.h>
#include "internal.h"

/*
 * kasan_map_memory - maps memory from @start with a size of @len.
 * The allocated memory is filled with zeroes upon success.
 * @start: the start address of the memory to be mapped
 * @len: the length of the memory to be mapped
 *
 * This function is used to map shadow memory for KASAN in uml
 */
void kasan_map_memory(void *start, size_t len)
{
	if (mmap(start, len, PROT_READ|PROT_WRITE,
		 MAP_FIXED|MAP_ANONYMOUS|MAP_PRIVATE, -1, 0) == MAP_FAILED) {
		os_info("Couldn't allocate shadow memory: %s\n.",
			strerror(errno));
		exit(1);
	}
}

char *tempdir = NULL;

/* Check if dir is on tmpfs. Return 0 if yes, -1 if no or error. */
/*
 * macOS has no tmpfs: the memory file lives in the unified buffer cache
 * whatever the filesystem, so any writable directory will do.
 */
static int __init check_tmpfs(const char *dir)
{
	struct statfs st;

	if (statfs(dir, &st) < 0) {
		os_info("%s: %s\n", dir, strerror(errno));
		return -1;
	}
	return 0;
}

static char * __init choose_tempdir(void)
{
	static const char * const vars[] = {
		"TMPDIR",
		"TMP",
		"TEMP",
		NULL
	};
	static const char fallback_dir[] = "/tmp";
	static const char * const tmpfs_dirs[] = {
		fallback_dir,
		NULL
	};
	int i;
	const char *dir;

	os_info("Checking environment variables for a tempdir...");
	for (i = 0; vars[i]; i++) {
		dir = getenv(vars[i]);
		if ((dir != NULL) && (*dir != '\0')) {
			os_info("%s\n", dir);
			if (check_tmpfs(dir) >= 0)
				goto done;
			else
				goto warn;
		}
	}
	os_info("none found\n");

	for (i = 0; tmpfs_dirs[i]; i++) {
		dir = tmpfs_dirs[i];
		if (check_tmpfs(dir) >= 0)
			goto done;
	}

	dir = fallback_dir;
warn:
	os_warn("Warning: tempdir %s is not on tmpfs\n", dir);
done:
	/* Make a copy since getenv results may not remain valid forever. */
	return strdup(dir);
}

/*
 * Create an unlinked tempfile in a suitable tempdir. template must be the
 * basename part of the template with a leading '/'.
 */
static int __init make_tempfile(const char *template)
{
	char *tempname;
	int fd;

	if (tempdir == NULL) {
		tempdir = choose_tempdir();
		if (tempdir == NULL) {
			os_warn("Failed to choose tempdir: %s\n",
				strerror(errno));
			return -1;
		}
	}

#ifdef O_TMPFILE
	fd = open(tempdir, O_CLOEXEC | O_RDWR | O_EXCL | O_TMPFILE, 0700);
	/*
	 * If the running system does not support O_TMPFILE flag then retry
	 * without it.
	 */
	if (fd != -1 || (errno != EINVAL && errno != EISDIR &&
			errno != EOPNOTSUPP))
		return fd;
#endif

	tempname = malloc(strlen(tempdir) + strlen(template) + 1);
	if (tempname == NULL)
		return -1;

	strcpy(tempname, tempdir);
	strcat(tempname, template);
	fd = mkstemp(tempname);
	if (fd < 0) {
		os_warn("open - cannot create %s: %s\n", tempname,
			strerror(errno));
		goto out;
	}
	if (unlink(tempname) < 0) {
		perror("unlink");
		goto close;
	}
	free(tempname);
	return fd;
close:
	close(fd);
out:
	free(tempname);
	return -1;
}

#define TEMPNAME_TEMPLATE "/vm_file-XXXXXX"

static int __init create_tmp_file(unsigned long long len)
{
	int fd, err;
	char zero;

	fd = make_tempfile(TEMPNAME_TEMPLATE);
	if (fd < 0)
		exit(1);

	/*
	 * Seek to len - 1 because writing a character there will
	 * increase the file size by one byte, to the desired length.
	 */
	if (lseek64(fd, len - 1, SEEK_SET) < 0) {
		perror("lseek64");
		exit(1);
	}

	zero = 0;

	err = write(fd, &zero, 1);
	if (err != 1) {
		perror("write");
		exit(1);
	}

	return fd;
}

/*
 * UML's physical memory on macOS is not a file: macOS will not map file
 * pages executable unless they are code-signed, and UML processes run
 * their code from physical memory.  It is an anonymous Mach memory object
 * instead, which can be mapped into this process and into the processes'
 * tasks alike.  The kernel still sees an fd (a placeholder on /dev/null);
 * the os_*_file and os_map_memory calls recognise it.
 */
#define UM_MAX_MEMFILES 4

static struct um_memfile {
	int fd;
	mach_port_t entry;
	unsigned long long size;
	unsigned long long pos;
	void *map;		/* this process's mapping, for read/write */
} memfiles[UM_MAX_MEMFILES];

static struct um_memfile *memfile(int fd)
{
	int i;

	for (i = 0; i < UM_MAX_MEMFILES; i++)
		if (memfiles[i].entry != MACH_PORT_NULL && memfiles[i].fd == fd)
			return &memfiles[i];
	return NULL;
}

int os_is_mem_file(int fd)
{
	return memfile(fd) != NULL;
}

mach_port_t os_mem_file_entry(int fd)
{
	struct um_memfile *mf = memfile(fd);

	return mf ? mf->entry : MACH_PORT_NULL;
}

int os_mem_file_map(int fd, void *virt, unsigned long long off,
		    unsigned long len, int prot)
{
	struct um_memfile *mf = memfile(fd);
	mach_vm_address_t addr = (mach_vm_address_t) virt;
	vm_prot_t cur = 0;
	kern_return_t kr;

	if (!mf)
		return -EBADF;
	if (prot & PROT_READ)
		cur |= VM_PROT_READ;
	if (prot & PROT_WRITE)
		cur |= VM_PROT_WRITE;
	/* macOS maps nothing writable and executable at once */
	if ((prot & PROT_EXEC) && !(prot & PROT_WRITE))
		cur |= VM_PROT_EXECUTE;
	kr = mach_vm_map(mach_task_self(), &addr, len, 0,
			 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mf->entry, off,
			 FALSE, cur, VM_PROT_ALL, VM_INHERIT_COPY);
	if (kr != KERN_SUCCESS)
		return kr == KERN_INVALID_ADDRESS ? -EINVAL : -ENOMEM;
	return 0;
}

/* this process's view of the memory at off, or NULL */
void *os_mem_file_ptr(int fd, unsigned long long off)
{
	struct um_memfile *mf = memfile(fd);

	if (!mf || off >= mf->size)
		return NULL;
	return (char *) mf->map + off;
}

/* read/write/seek on the placeholder fd act on the memory itself */
int os_mem_file_rw(int fd, void *buf, int len, int write)
{
	struct um_memfile *mf = memfile(fd);

	if (mf->pos >= mf->size)
		return 0;
	if (len > mf->size - mf->pos)
		len = mf->size - mf->pos;
	if (write)
		memcpy((char *) mf->map + mf->pos, buf, len);
	else
		memcpy(buf, (char *) mf->map + mf->pos, len);
	mf->pos += len;
	return len;
}

int os_mem_file_seek(int fd, unsigned long long offset)
{
	memfile(fd)->pos = offset;
	return 0;
}

int __init create_mem_file(unsigned long long len)
{
	struct um_memfile *mf = NULL;
	memory_object_size_t size = len;
	mach_vm_address_t addr = 0;
	kern_return_t kr;
	int i;

	for (i = 0; i < UM_MAX_MEMFILES; i++)
		if (memfiles[i].entry == MACH_PORT_NULL)
			mf = &memfiles[i];
	if (!mf) {
		os_warn("create_mem_file: too many memory files\n");
		exit(1);
	}

	kr = mach_make_memory_entry_64(mach_task_self(), &size, 0,
				       MAP_MEM_NAMED_CREATE | VM_PROT_ALL,
				       &mf->entry, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		os_warn("create_mem_file: cannot create a %llu byte memory "
			"object: %s\n", len, mach_error_string(kr));
		exit(1);
	}
	/*
	 * Inherited as a copy, like any memory across fork(): helpers that
	 * run_helper_thread() forks start on a kernel stack, which is in here.
	 */
	kr = mach_vm_map(mach_task_self(), &addr, size, 0, VM_FLAGS_ANYWHERE,
			 mf->entry, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
			 VM_PROT_ALL, VM_INHERIT_COPY);
	if (kr != KERN_SUCCESS) {
		os_warn("create_mem_file: cannot map the memory object: %s\n",
			mach_error_string(kr));
		exit(1);
	}
	mf->map = (void *) addr;
	mf->size = size;
	mf->pos = 0;
	mf->fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (mf->fd < 0) {
		perror("create_mem_file: open /dev/null");
		exit(1);
	}
	return mf->fd;
}

void __init check_tmpexec(void)
{
}
