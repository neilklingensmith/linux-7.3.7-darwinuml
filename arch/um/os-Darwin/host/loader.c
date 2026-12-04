// SPDX-License-Identifier: GPL-2.0
/*
 * Load vmlinux into the macOS host program.
 *
 * vmlinux is an ELF arm64 shared object (AAPCS64 code that makes no system
 * calls of its own); the host program carries it in its __VMLINUX section.
 * This maps it at the fixed address genglue.py linked the host against,
 * applies its dynamic relocations, resolves its imports from the host's
 * table (glue_tab.c), and sets page protections.  Executable pages are
 * never writable: macOS refuses W+X mappings outside MAP_JIT.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <libkern/OSCacheControl.h>

#define UM_PAGE		16384UL
#define PAGE_DOWN(x)	((x) & ~(UM_PAGE - 1))
#define PAGE_UP(x)	PAGE_DOWN((x) + UM_PAGE - 1)

/*
 * Keep the host's own allocations out of the kernel's address range: the
 * image, physical memory and vmalloc space all grow up from the base.
 * (macOS's nano malloc zone sits at 0x6000_0000_0000.)
 */
#define UM_KERNEL_RESERVE	0x300000000000UL

struct um_host_sym { const char *name; void *addr; };
extern const struct um_host_sym um_host_syms[];
extern const int um_host_nsyms;
extern const unsigned long um_kernel_base;
extern unsigned long uml_brk;

typedef struct {
	unsigned char e_ident[16];
	unsigned short e_type, e_machine;
	unsigned int e_version;
	unsigned long e_entry, e_phoff, e_shoff;
	unsigned int e_flags;
	unsigned short e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum,
		       e_shstrndx;
} Elf64_Ehdr;

typedef struct {
	unsigned int p_type, p_flags;
	unsigned long p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64_Phdr;

typedef struct {
	unsigned int sh_name, sh_type;
	unsigned long sh_flags, sh_addr, sh_offset, sh_size;
	unsigned int sh_link, sh_info;
	unsigned long sh_addralign, sh_entsize;
} Elf64_Shdr;

typedef struct {
	unsigned int st_name;
	unsigned char st_info, st_other;
	unsigned short st_shndx;
	unsigned long st_value, st_size;
} Elf64_Sym;

typedef struct {
	unsigned long r_offset, r_info;
	long r_addend;
} Elf64_Rela;

typedef struct {
	long d_tag;
	unsigned long d_val;
} Elf64_Dyn;

#define PT_LOAD		1
#define PT_DYNAMIC	2
#define SHF_EXECINSTR	0x4
#define SHF_ALLOC	0x2
#define DT_NULL		0
#define DT_PLTRELSZ	2
#define DT_STRTAB	5
#define DT_SYMTAB	6
#define DT_RELA		7
#define DT_RELASZ	8
#define DT_JMPREL	23
#define STB_WEAK	2
#define R_AARCH64_NONE		0
#define R_AARCH64_ABS64		257
#define R_AARCH64_GLOB_DAT	1025
#define R_AARCH64_JUMP_SLOT	1026
#define R_AARCH64_RELATIVE	1027

static void *host_lookup(const char *name)
{
	int i;

	for (i = 0; i < um_host_nsyms; i++)
		if (!strcmp(um_host_syms[i].name, name))
			return um_host_syms[i].addr;
	return NULL;
}

static int relocate(unsigned long base, const Elf64_Rela *rela, size_t size,
		    const Elf64_Sym *symtab, const char *strtab)
{
	size_t i, n = size / sizeof(*rela);
	int bad = 0;

	for (i = 0; i < n; i++) {
		unsigned long *where = (unsigned long *)(base + rela[i].r_offset);
		unsigned int type = rela[i].r_info & 0xffffffff;
		const Elf64_Sym *sym = &symtab[rela[i].r_info >> 32];
		unsigned long val;

		switch (type) {
		case R_AARCH64_NONE:
			continue;
		case R_AARCH64_RELATIVE:
			*where = base + rela[i].r_addend;
			continue;
		case R_AARCH64_ABS64:
		case R_AARCH64_GLOB_DAT:
		case R_AARCH64_JUMP_SLOT:
			break;
		default:
			fprintf(stderr, "uml loader: unsupported relocation "
				"type %u at 0x%lx\n", type, rela[i].r_offset);
			return -1;
		}

		if (sym->st_shndx != 0) {
			val = base + sym->st_value;
		} else {
			const char *name = strtab + sym->st_name;
			void *addr = host_lookup(name);

			if (!addr && (sym->st_info >> 4) != STB_WEAK) {
				fprintf(stderr, "uml loader: kernel needs "
					"undefined host symbol %s\n", name);
				bad = 1;
				continue;
			}
			val = (unsigned long) addr;
		}
		*where = val + (type == R_AARCH64_ABS64 ? rela[i].r_addend : 0);
	}
	return bad ? -1 : 0;
}

int uml_load_kernel(void)
{
	unsigned long base = um_kernel_base, size = 0, end = 0;
	const unsigned char *image;
	const Elf64_Ehdr *eh;
	const Elf64_Phdr *ph;
	const Elf64_Shdr *sh;
	const Elf64_Dyn *dyn = NULL;
	const Elf64_Sym *symtab = NULL;
	const char *strtab = NULL;
	const Elf64_Rela *rela = NULL, *jmprel = NULL;
	size_t relasz = 0, jmprelsz = 0;
	mach_vm_address_t addr = base;
	kern_return_t kr;
	int i;

	image = getsectiondata(&_mh_execute_header, "__VMLINUX", "__vmlinux",
			       &size);
	if (!image || size < sizeof(*eh)) {
		fprintf(stderr, "uml loader: no embedded vmlinux\n");
		return -1;
	}
	eh = (const Elf64_Ehdr *) image;
	if (memcmp(eh->e_ident, "\177ELF\2\1", 6) || eh->e_machine != 183 ||
	    eh->e_type != 3) {
		fprintf(stderr, "uml loader: vmlinux is not an arm64 ELF "
			"shared object\n");
		return -1;
	}
	ph = (const Elf64_Phdr *)(image + eh->e_phoff);
	sh = (const Elf64_Shdr *)(image + eh->e_shoff);

	/* Claim the whole kernel range; fails if anything is there already */
	kr = mach_vm_allocate(mach_task_self(), &addr, UM_KERNEL_RESERVE,
			      VM_FLAGS_FIXED);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "uml loader: cannot reserve 0x%lx bytes at "
			"0x%lx: %s\n", UM_KERNEL_RESERVE, base,
			mach_error_string(kr));
		return -1;
	}

	for (i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD) {
			memcpy((void *)(base + ph[i].p_vaddr),
			       image + ph[i].p_offset, ph[i].p_filesz);
			if (ph[i].p_vaddr + ph[i].p_memsz > end)
				end = ph[i].p_vaddr + ph[i].p_memsz;
		} else if (ph[i].p_type == PT_DYNAMIC) {
			dyn = (const Elf64_Dyn *)(base + ph[i].p_vaddr);
		}
	}
	if (!dyn) {
		fprintf(stderr, "uml loader: vmlinux has no dynamic section\n");
		return -1;
	}

	for (; dyn->d_tag != DT_NULL; dyn++) {
		switch (dyn->d_tag) {
		case DT_SYMTAB:
			symtab = (const Elf64_Sym *)(base + dyn->d_val);
			break;
		case DT_STRTAB:
			strtab = (const char *)(base + dyn->d_val);
			break;
		case DT_RELA:
			rela = (const Elf64_Rela *)(base + dyn->d_val);
			break;
		case DT_RELASZ:
			relasz = dyn->d_val;
			break;
		case DT_JMPREL:
			jmprel = (const Elf64_Rela *)(base + dyn->d_val);
			break;
		case DT_PLTRELSZ:
			jmprelsz = dyn->d_val;
			break;
		}
	}
	if (!symtab || !strtab) {
		fprintf(stderr, "uml loader: vmlinux has no dynamic symbols\n");
		return -1;
	}
	if ((rela && relocate(base, rela, relasz, symtab, strtab)) ||
	    (jmprel && relocate(base, jmprel, jmprelsz, symtab, strtab)))
		return -1;

	/*
	 * Code pages become read+execute, all others stay read+write.  The
	 * linker script keeps code sections on pages of their own.
	 */
	for (i = 0; i < eh->e_shnum; i++) {
		unsigned long start, stop;

		if (!(sh[i].sh_flags & SHF_ALLOC) ||
		    !(sh[i].sh_flags & SHF_EXECINSTR) || !sh[i].sh_size)
			continue;
		start = PAGE_DOWN(base + sh[i].sh_addr);
		stop = PAGE_UP(base + sh[i].sh_addr + sh[i].sh_size);
		sys_icache_invalidate((void *) start, stop - start);
		if (mprotect((void *) start, stop - start,
			     PROT_READ | PROT_EXEC) < 0) {
			fprintf(stderr, "uml loader: mprotect 0x%lx-0x%lx: %s\n",
				start, stop, strerror(errno));
			return -1;
		}
	}

	uml_brk = PAGE_UP(base + end);
	return 0;
}
