/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Which bytes of an executable page are code (macOS host).
 *
 * On macOS, UML processes' code is rewritten (svc becomes brk, see
 * arch/um/os-Darwin/skas/mem.c).  Executable mappings of ELF files also
 * hold data (.rodata, .eh_frame, .gnu.hash, relocations, ...), which must
 * not be rewritten, so the kernel tells the host which ranges of a page lie
 * in the file's code sections (SHF_EXECINSTR).
 */
#ifndef __UM_CODEMAP_H
#define __UM_CODEMAP_H

#define UM_CODE_MAX_RANGES	8

struct um_code_ranges {
	int n;		/* number of ranges; UM_CODE_ALL: the whole page */
	struct {
		unsigned int start, end;	/* byte offsets in the page */
	} r[UM_CODE_MAX_RANGES];
};
#define UM_CODE_ALL	(-1)

struct mm_id;

/* host: map() for an executable page, rewriting only the code ranges */
extern int map_code_ranges(struct mm_id *mm_idp, unsigned long virt,
			   unsigned long len, int prot, int phys_fd,
			   unsigned long long offset,
			   const struct um_code_ranges *code);

#ifndef __UM_HOST__
struct file;
struct page;
/* kernel: arch/um/os-Darwin/codemap.c */
void um_codemap_prepare(struct file *file);
void um_codemap_lookup(struct page *page, struct um_code_ranges *out);
struct mm_struct;
/* arch/um/kernel/tlb.c */
void um_wx_fault(struct mm_struct *mm, unsigned long address, int is_write,
		 int is_exec);
#endif

#endif
