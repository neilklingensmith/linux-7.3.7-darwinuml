// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>

#include <asm/tlbflush.h>
#include <asm/mmu_context.h>
#include <as-layout.h>
#include <mem_user.h>
#include <os.h>
#include <skas.h>
#include <kern_util.h>
#include <um_codemap.h>

struct vm_ops {
	struct mm_id *mm_idp;

	int (*mmap)(struct mm_id *mm_idp,
		    unsigned long virt, unsigned long len, int prot,
		    int phys_fd, unsigned long long offset);
	int (*unmap)(struct mm_id *mm_idp,
		     unsigned long virt, unsigned long len);
};

static int kern_map(struct mm_id *mm_idp,
		    unsigned long virt, unsigned long len, int prot,
		    int phys_fd, unsigned long long offset)
{
	return os_map_memory((void *)virt, phys_fd, offset, len,
			     prot & UM_PROT_READ, prot & UM_PROT_WRITE,
			     prot & UM_PROT_EXEC);
}

static int kern_unmap(struct mm_id *mm_idp,
		      unsigned long virt, unsigned long len)
{
	return os_unmap_memory((void *)virt, len);
}

void report_enomem(void)
{
	printk(KERN_ERR "UML ran out of memory on the host side! "
			"This can happen due to a memory limitation or "
			"vm.max_map_count has been reached.\n");
}

static inline int update_pte_range(pmd_t *pmd, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pte_t *pte;
	int ret = 0;

	pte = pte_offset_kernel(pmd, addr);
	do {
		if (!pte_needsync(*pte))
			continue;

		if (pte_present(*pte)) {
			__u64 offset;
			unsigned long phys = pte_val(*pte) & PAGE_MASK;
			int fd = phys_mapping(phys, &offset);
			int r, w, x, prot;

			r = pte_read(*pte);
			w = pte_write(*pte);
			x = pte_exec(*pte);
			if (!pte_young(*pte)) {
				r = 0;
				w = 0;
			} else if (!pte_dirty(*pte))
				w = 0;

			prot = (r ? UM_PROT_READ : 0) |
			       (w ? UM_PROT_WRITE : 0) |
			       (x ? UM_PROT_EXEC : 0);

#ifdef CONFIG_UML_HOST_DARWIN
			/* rewrite only the code in executable pages of files */
			if (x && ops->mmap == map) {
				struct um_code_ranges code;

				um_codemap_lookup(pte_page(*pte), &code);
				ret = map_code_ranges(ops->mm_idp, addr,
						      PAGE_SIZE, prot, fd,
						      offset, &code);
			} else
#endif
			ret = ops->mmap(ops->mm_idp, addr, PAGE_SIZE,
					prot, fd, offset);
		} else
			ret = ops->unmap(ops->mm_idp, addr, PAGE_SIZE);

		*pte = pte_mkuptodate(*pte);
	} while (pte++, addr += PAGE_SIZE, ((addr < end) && !ret));
	return ret;
}

static inline int update_pmd_range(pud_t *pud, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pmd_t *pmd;
	unsigned long next;
	int ret = 0;

	pmd = pmd_offset(pud, addr);
	do {
		next = pmd_addr_end(addr, end);
		if (!pmd_present(*pmd)) {
			if (pmd_needsync(*pmd)) {
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
				pmd_mkuptodate(*pmd);
			}
		}
		else ret = update_pte_range(pmd, addr, next, ops);
	} while (pmd++, addr = next, ((addr < end) && !ret));
	return ret;
}

static inline int update_pud_range(p4d_t *p4d, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	pud_t *pud;
	unsigned long next;
	int ret = 0;

	pud = pud_offset(p4d, addr);
	do {
		next = pud_addr_end(addr, end);
		if (!pud_present(*pud)) {
			if (pud_needsync(*pud)) {
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
				pud_mkuptodate(*pud);
			}
		}
		else ret = update_pmd_range(pud, addr, next, ops);
	} while (pud++, addr = next, ((addr < end) && !ret));
	return ret;
}

static inline int update_p4d_range(pgd_t *pgd, unsigned long addr,
				   unsigned long end,
				   struct vm_ops *ops)
{
	p4d_t *p4d;
	unsigned long next;
	int ret = 0;

	p4d = p4d_offset(pgd, addr);
	do {
		next = p4d_addr_end(addr, end);
		if (!p4d_present(*p4d)) {
			if (p4d_needsync(*p4d)) {
				ret = ops->unmap(ops->mm_idp, addr,
						 next - addr);
				p4d_mkuptodate(*p4d);
			}
		} else
			ret = update_pud_range(p4d, addr, next, ops);
	} while (p4d++, addr = next, ((addr < end) && !ret));
	return ret;
}

#ifdef CONFIG_UML_HOST_DARWIN
/*
 * macOS maps no page writable and executable at once, so the host mapping
 * of a writable+executable page (a JIT's code buffer) is one or the other:
 * map() makes it writable, and executing from it faults.  The kernel sees
 * such a fault as spurious, as the page table allows the access, so here,
 * after the fault is handled, the host mapping is switched to what was
 * asked: executable (the rewritten copy, see um_codemap.h) for an
 * instruction fetch, writable for a write.
 */
void um_wx_fault(struct mm_struct *mm, unsigned long address, int is_write,
		 int is_exec)
{
	struct um_code_ranges code;
	unsigned long addr = address & PAGE_MASK;
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;
	__u64 offset;
	int fd;

	if (!is_write && !is_exec)
		return;
	guard(spinlock_irqsave)(&mm->page_table_lock);
	pgd = pgd_offset(mm, addr);
	if (!pgd_present(*pgd))
		return;
	p4d = p4d_offset(pgd, addr);
	pud = pud_offset(p4d, addr);
	if (!pud_present(*pud))
		return;
	pmd = pmd_offset(pud, addr);
	if (!pmd_present(*pmd))
		return;
	pte = pte_offset_kernel(pmd, addr);
	if (!pte_present(*pte) || !pte_write(*pte) || !pte_exec(*pte) ||
	    !pte_young(*pte))
		return;
	if (is_write && !pte_dirty(*pte))
		return;		/* the fault made it dirty: a sync is due */

	fd = phys_mapping(pte_val(*pte) & PAGE_MASK, &offset);
	if (is_exec) {
		um_codemap_lookup(pte_page(*pte), &code);
		map_code_ranges(&mm->context.id, addr, PAGE_SIZE,
				UM_PROT_READ | UM_PROT_EXEC, fd, offset, &code);
	} else
		map(&mm->context.id, addr, PAGE_SIZE,
		    UM_PROT_READ | UM_PROT_WRITE, fd, offset);
}
#endif

int um_tlb_sync(struct mm_struct *mm)
{
	pgd_t *pgd;
	struct vm_ops ops;
	unsigned long addr, next;
	int ret = 0;

	guard(spinlock_irqsave)(&mm->page_table_lock);
	guard(spinlock_irqsave)(&mm->context.sync_tlb_lock);

	if (mm->context.sync_tlb_range_to == 0)
		return 0;

	ops.mm_idp = &mm->context.id;
	if (mm == &init_mm) {
		ops.mmap = kern_map;
		ops.unmap = kern_unmap;
	} else {
		ops.mmap = map;
		ops.unmap = unmap;
	}

	addr = mm->context.sync_tlb_range_from;
	pgd = pgd_offset(mm, addr);
	do {
		next = pgd_addr_end(addr, mm->context.sync_tlb_range_to);
		if (!pgd_present(*pgd)) {
			if (pgd_needsync(*pgd)) {
				ret = ops.unmap(ops.mm_idp, addr,
						next - addr);
				pgd_mkuptodate(*pgd);
			}
		} else
			ret = update_p4d_range(pgd, addr, next, &ops);
	} while (pgd++, addr = next,
		 ((addr < mm->context.sync_tlb_range_to) && !ret));

	if (ret == -ENOMEM)
		report_enomem();

	mm->context.sync_tlb_range_from = 0;
	mm->context.sync_tlb_range_to = 0;

	return ret;
}

void flush_tlb_all(void)
{
	/*
	 * Don't bother flushing if this address space is about to be
	 * destroyed.
	 */
	if (atomic_read(&current->mm->mm_users) == 0)
		return;

	flush_tlb_mm(current->mm);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);

	for_each_vma(vmi, vma)
		um_tlb_mark_sync(mm, vma->vm_start, vma->vm_end);
	um_tlb_flush_running(mm);
}

#if defined(CONFIG_SMP) && defined(CONFIG_UML_HOST_DARWIN)
/*
 * A TLB shootdown.  Page table changes reach the host's mappings lazily:
 * a process syncs them (um_tlb_sync()) before it runs in its stub.  Under
 * SMP the process may be running in its stub on other CPUs (threads of it
 * on each), with host mappings of pages the caller is about to free or
 * reuse; so, as hardware waits for other CPUs to drop their TLB entries,
 * wait for those CPUs to stop the process (they sync before running it
 * again).
 *
 * The caller has marked the change (um_tlb_mark_sync()).  A runner
 * (userspace() in os-Darwin/skas/process.c) reads sync_req, syncs, sets
 * its CPU's mm_id->running[], and once its stub thread is parked and stale
 * wake-ups drained, checks sync_req again before resuming the process.
 * With full barriers on both sides, either it sees this sync_req, or this
 * sees it running and kicks it.  While running, the runner takes no lock:
 * the caller may hold page table locks, which the sync takes.
 */
void um_tlb_flush_running(struct mm_struct *mm)
{
	struct mm_id *id = &mm->context.id;
	unsigned long running[NR_CPUS];
	int cpu, self = raw_smp_processor_id();
	bool any = false;

	if (mm == &init_mm || !id->host)
		return;

	__atomic_add_fetch(&id->sync_req, 1, __ATOMIC_SEQ_CST);
	for (cpu = 0; cpu < nr_cpu_ids; cpu++) {
		running[cpu] = __atomic_load_n(&id->running[cpu],
					       __ATOMIC_SEQ_CST);
		if (!running[cpu])
			continue;
		/*
		 * In an interrupt on a CPU that runs it: this CPU cannot stop
		 * the process until we return.  Not expected to happen.
		 */
		if (WARN_ON_ONCE(cpu == self)) {
			running[cpu] = 0;
			continue;
		}
		os_stub_kick(id, cpu);
		any = true;
	}
	if (!any)
		return;
	for (cpu = 0; cpu < nr_cpu_ids; cpu++)
		while (running[cpu] &&
		       READ_ONCE(id->running[cpu]) == running[cpu])
			cpu_relax();
}
#endif
