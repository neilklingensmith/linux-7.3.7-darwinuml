// SPDX-License-Identifier: GPL-2.0
/*
 * Address-space operations on UML processes (macOS).
 *
 * A UML process lives in a stub host process whose Mach task port the
 * kernel holds, so its address space is changed directly with mach_vm_*
 * calls on that task: no stub code and no batching of syscalls is needed.
 *
 * Physical memory is a Mach memory entry (see ../mem.c).  Data pages are
 * mapped from it shared, so the process and the kernel see the same page.
 * Code pages cannot be: the process's system calls only reach the kernel
 * because every "svc" in its code is rewritten into a "brk", which the
 * kernel receives as a Mach exception.  An executable page is therefore a
 * private, rewritten copy of the physical page.  For pages of ELF files only
 * the code sections are rewritten, not data that shares their segment
 * (../codemap.c).  It stays correct because
 * nothing is ever mapped writable and executable at once (macOS forbids
 * it), so a page's content can only change while it is not executable, and
 * making it executable again maps a fresh copy.
 */
#include <errno.h>
#include <string.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <init.h>
#include <mm_id.h>
#include <os.h>
#include <skas.h>
#include <as-layout.h>
#include <um_codemap.h>
#include <smp.h>
#include "darwin_skas.h"

int syscall_stub_flush(struct mm_id *mm_idp)
{
	return 0;
}

static int kr_report(const char *what, unsigned long virt, kern_return_t kr)
{
	if (kr != KERN_SUCCESS)
		printk(UM_KERN_ERR "skas map: %s at 0x%lx: %s (%d)\n", what, virt,
		       mach_error_string(kr), kr);
	return kr;
}

static int kr_to_errno(kern_return_t kr)
{
	switch (kr) {
	case KERN_SUCCESS:
		return 0;
	case KERN_INVALID_ADDRESS:
	case KERN_NO_SPACE:
		return -EINVAL;
	case KERN_RESOURCE_SHORTAGE:
		return -ENOMEM;
	default:
		return -EFAULT;
	}
}

/* Rewrite one page of Linux arm64 code for running in a stub */
unsigned long um_patch_code(uint32_t *insn, unsigned long n)
{
	unsigned long i, patched = 0;

	for (i = 0; i < n; i++) {
		uint32_t w = insn[i];

		if ((w & UM_SVC_MASK) == UM_SVC_BITS) {
			insn[i] = UM_BRK(UM_BRK_SYSCALL);
		} else if ((w & ~31u) == UM_MRS_TPIDR) {
			insn[i] = UM_MRS_TPIDRRO | (w & 31);
		} else if ((w & ~31u) == UM_MSR_TPIDR) {
			insn[i] = UM_BRK(UM_BRK_SET_TLS | (w & 31));
		} else {
			continue;
		}
		patched++;
	}
	return patched;
}

/*
 * Buffers for building code pages (mach_vm_write sends whole pages), one per
 * CPU: map() runs on any of them, and is not preempted.
 */
#define CODE_CHUNK (4 * UM_KERN_PAGE_SIZE)
static uint32_t code_bufs[CONFIG_NR_CPUS][CODE_CHUNK / 4]
	__attribute__((aligned(16384)));

/*
 * Rewrite the code in a chunk of an executable mapping: the ranges in code
 * (byte offsets from virt), or all of it if code is NULL or says so.
 */
static void patch_chunk(uint32_t *buf, unsigned long done, unsigned long n,
			const struct um_code_ranges *code)
{
	int i;

	if (!code || code->n == UM_CODE_ALL) {
		um_patch_code(buf, n / 4);
		return;
	}
	for (i = 0; i < code->n; i++) {
		unsigned long s = code->r[i].start, t = code->r[i].end;

		s = s < done ? done : s;
		t = t > done + n ? done + n : t;
		s = (s + 3) & ~3UL;		/* instructions are aligned */
		t &= ~3UL;
		if (s < t)
			um_patch_code(buf + (s - done) / 4, (t - s) / 4);
	}
}

static int map_code(struct um_stub *s, unsigned long virt, unsigned long len,
		    int prot, int phys_fd, unsigned long long offset,
		    const struct um_code_ranges *code)
{
	mach_vm_address_t addr = virt;
	unsigned long done;
	uint32_t *code_buf = code_bufs[uml_curr_cpu()];
	kern_return_t kr;

	kr = mach_vm_map(s->task, &addr, len, 0,
			 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0,
			 FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
			 VM_INHERIT_NONE);
	if (kr_report("allocate code", virt, kr) != KERN_SUCCESS)
		return kr_to_errno(kr);

	for (done = 0; done < len; done += CODE_CHUNK) {
		unsigned long n = len - done < CODE_CHUNK ? len - done : CODE_CHUNK;
		const void *src = os_mem_file_ptr(phys_fd, offset + done);

		if (!src)
			return -EINVAL;
		memcpy(code_buf, src, n);
		patch_chunk(code_buf, done, n, code);
		kr = mach_vm_write(s->task, virt + done, (vm_offset_t) code_buf,
				   n);
		if (kr_report("write code", virt + done, kr) != KERN_SUCCESS)
			return kr_to_errno(kr);
	}

	/*
	 * Always readable: macOS has no execute-only mappings for this (UML
	 * asks for one when it ages a code page, i.e. drops read access).
	 */
	return kr_to_errno(kr_report("protect code", virt,
			mach_vm_protect(s->task, virt, len, FALSE,
					VM_PROT_READ | VM_PROT_EXECUTE)));
}

static int map_failed(struct um_stub *s, unsigned long virt, int err)
{
	if (err && !s->map_err) {
		s->map_err = err;
		s->map_err_addr = virt;
	}
	return err;
}

static int map_ranges(struct mm_id *mm_idp, unsigned long virt,
		      unsigned long len, int prot, int phys_fd,
		      unsigned long long offset,
		      const struct um_code_ranges *code)
{
	struct um_stub *s = mm_idp->host;
	mach_vm_address_t addr = virt;
	mach_port_t entry;
	vm_prot_t cur = 0;
	kern_return_t kr;

	if (!s)
		return -EINVAL;
	if (!os_is_mem_file(phys_fd))
		return -EBADF;
	/* the host's own pages in the stub (see stub_setup()) */
	if (um_stub_kept(s, virt, len))
		return map_failed(s, virt, -ENOMEM);

	/*
	 * Writable+executable (a JIT's pages): macOS allows no such mapping.
	 * Map it writable only; executing from it faults.
	 */
	if ((prot & UM_PROT_EXEC) && !(prot & UM_PROT_WRITE))
		return map_failed(s, virt,
				  map_code(s, virt, len, prot, phys_fd, offset,
					   code));

	if (prot & UM_PROT_READ)
		cur |= VM_PROT_READ;
	if (prot & UM_PROT_WRITE)
		cur |= VM_PROT_READ | VM_PROT_WRITE;

	entry = os_mem_file_entry(phys_fd);
	kr = mach_vm_map(s->task, &addr, len, 0,
			 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, offset,
			 FALSE, cur, VM_PROT_READ | VM_PROT_WRITE,
			 VM_INHERIT_NONE);
	kr_report("map data", virt, kr);
	return map_failed(s, virt, kr_to_errno(kr));
}

int map(struct mm_id *mm_idp, unsigned long virt, unsigned long len, int prot,
	int phys_fd, unsigned long long offset)
{
	return map_ranges(mm_idp, virt, len, prot, phys_fd, offset, NULL);
}

/* map() for an executable page, rewriting only its code (um_codemap.h) */
int map_code_ranges(struct mm_id *mm_idp, unsigned long virt,
		    unsigned long len, int prot, int phys_fd,
		    unsigned long long offset,
		    const struct um_code_ranges *code)
{
	return map_ranges(mm_idp, virt, len, prot, phys_fd, offset, code);
}

/*
 * A deallocation that takes in a region the stub cannot remove fails as a
 * whole.  The keep list (stub_keep_rest()) should hold every such region;
 * should one turn up anyway, remove what can be removed, region by region,
 * and keep the rest from now on.
 */
static kern_return_t unmap_regions(struct um_stub *s, unsigned long addr,
				   unsigned long end)
{
	mach_vm_address_t a = addr;

	while (a < end) {
		mach_vm_size_t size;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
		unsigned long s0, e0;
		kern_return_t kr;

		if (mach_vm_region_recurse(s->task, &a, &size, &depth,
					   (vm_region_recurse_info_t) &info,
					   &cnt) != KERN_SUCCESS || a >= end)
			break;
		s0 = a < addr ? addr : a;
		e0 = a + size > end ? end : a + size;
		kr = mach_vm_deallocate(s->task, s0, e0 - s0);
		if (kr == KERN_PROTECTION_FAILURE) {
			printk(UM_KERN_WARNING "skas: stub %d cannot unmap host "
			       "region 0x%lx-0x%lx; keeping it\n", s->pid,
			       s0, e0);
			um_stub_keep(s, s0, e0);
		} else if (kr != KERN_SUCCESS && kr != KERN_INVALID_ADDRESS) {
			return kr;
		}
		a += size;
	}
	return KERN_SUCCESS;
}

int unmap(struct mm_id *mm_idp, unsigned long addr, unsigned long len)
{
	struct um_stub *s = mm_idp->host;
	kern_return_t kr;

	unsigned long end = addr + len;
	int i;

	if (!s)
		return -EINVAL;
	/* leave the regions in stub_setup()'s keep list alone */
	for (i = 0; i < s->n_keep; i++) {
		if (addr < s->keep[i].end && end > s->keep[i].start) {
			int err = 0;

			if (addr < s->keep[i].start)
				err = unmap(mm_idp, addr, s->keep[i].start - addr);
			if (!err && end > s->keep[i].end)
				err = unmap(mm_idp, s->keep[i].end,
					    end - s->keep[i].end);
			return err;
		}
	}
	kr = mach_vm_deallocate(s->task, addr, len);
	if (kr == KERN_PROTECTION_FAILURE)
		kr = unmap_regions(s, addr, end);
	return kr == KERN_INVALID_ADDRESS ? 0 : kr_to_errno(kr);
}
