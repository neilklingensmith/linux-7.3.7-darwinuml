// SPDX-License-Identifier: GPL-2.0
/*
 * Code ranges of executable files, for the macOS host's code rewriting
 * (see um_codemap.h).
 *
 * An executable mapping of an ELF file usually holds data next to the code:
 * linkers put .rodata, .eh_frame, .gcc_except_table, .gnu.hash and the
 * relocation tables in the same read+execute segment.  Rewriting the whole
 * page corrupts any data word that happens to look like an svc or a
 * tpidr_el0 access, so only the file's SHF_EXECINSTR sections are rewritten.
 *
 * The ranges are read from the section headers when a process faults on an
 * executable mapping of the file (sleeping is allowed there) and cached per
 * file.  The TLB sync, which maps pages into the host under spinlocks, finds
 * a page's file and offset through its page cache folio and looks them up.
 * A page with no cached answer (anonymous memory such as JIT output, a file
 * without section headers, or a cache miss) is rewritten whole, as before.
 */
#include <linux/elf.h>
#include <linux/fs.h>
#include <linux/hash.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <um_codemap.h>

#define CM_SETS_BITS	9
#define CM_SETS		(1 << CM_SETS_BITS)
#define CM_WAYS		4
#define CM_MAX_FILE_RANGES	16
#define CM_MAX_SECTIONS		4096

struct cm_key {
	dev_t dev;
	unsigned long ino;
	u32 gen;
	struct timespec64 mtime;
	loff_t size;
};

struct cm_entry {
	struct cm_key key;
	unsigned long used;		/* for replacement: 0 = empty */
	int n;				/* UM_CODE_ALL: rewrite everything */
	struct { u64 start, end; } r[CM_MAX_FILE_RANGES];	/* file offsets */
};

static struct cm_entry cm[CM_SETS][CM_WAYS];
static unsigned long cm_clock;
static DEFINE_SPINLOCK(cm_lock);

static void cm_key_of(struct inode *inode, struct cm_key *k)
{
	k->dev = inode->i_sb->s_dev;
	k->ino = inode->i_ino;
	k->gen = inode->i_generation;
	k->mtime = inode_get_mtime(inode);
	k->size = i_size_read(inode);
}

static bool cm_key_eq(const struct cm_key *a, const struct cm_key *b)
{
	return a->dev == b->dev && a->ino == b->ino && a->gen == b->gen &&
	       timespec64_equal(&a->mtime, &b->mtime) && a->size == b->size;
}

static struct cm_entry *cm_set(const struct cm_key *k)
{
	return cm[hash_long(k->ino ^ ((unsigned long)k->dev << 20),
			    CM_SETS_BITS)];
}

/* the entry for k, or NULL; cm_lock held */
static struct cm_entry *cm_find(const struct cm_key *k)
{
	struct cm_entry *set = cm_set(k);
	int i;

	for (i = 0; i < CM_WAYS; i++)
		if (set[i].used && cm_key_eq(&set[i].key, k)) {
			set[i].used = ++cm_clock;
			return &set[i];
		}
	return NULL;
}

/* Read the code ranges of an ELF file into e (n = UM_CODE_ALL if unknown) */
static void cm_read(struct file *file, struct cm_entry *e)
{
	Elf64_Ehdr eh;
	Elf64_Shdr *sh = NULL;
	loff_t pos = 0;
	size_t len;
	int i, j, n = 0;

	e->n = UM_CODE_ALL;
	if (kernel_read(file, &eh, sizeof(eh), &pos) != sizeof(eh))
		return;
	if (memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
	    eh.e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh.e_shentsize != sizeof(Elf64_Shdr) ||
	    !eh.e_shoff || !eh.e_shnum || eh.e_shnum > CM_MAX_SECTIONS)
		return;
	len = eh.e_shnum * sizeof(Elf64_Shdr);
	sh = kvmalloc(len, GFP_KERNEL);
	if (!sh)
		return;
	pos = eh.e_shoff;
	if (kernel_read(file, sh, len, &pos) != len)
		goto out;

	for (i = 0; i < eh.e_shnum; i++) {
		u64 start = sh[i].sh_offset, end = start + sh[i].sh_size;

		if (!(sh[i].sh_flags & SHF_EXECINSTR) ||
		    sh[i].sh_type == SHT_NOBITS || !sh[i].sh_size)
			continue;
		/* insert sorted, merging overlapping or touching ranges */
		for (j = 0; j < n && e->r[j].end < start; j++)
			;
		if (j < n && e->r[j].start <= end) {
			e->r[j].start = min(e->r[j].start, start);
			e->r[j].end = max(e->r[j].end, end);
			while (j + 1 < n && e->r[j + 1].start <= e->r[j].end) {
				e->r[j].end = max(e->r[j].end, e->r[j + 1].end);
				memmove(&e->r[j + 1], &e->r[j + 2],
					(n - j - 2) * sizeof(e->r[0]));
				n--;
			}
			continue;
		}
		if (n == CM_MAX_FILE_RANGES)
			goto out;	/* too many to track: rewrite all */
		memmove(&e->r[j + 1], &e->r[j], (n - j) * sizeof(e->r[0]));
		e->r[j].start = start;
		e->r[j].end = end;
		n++;
	}
	e->n = n;
out:
	kvfree(sh);
}

/*
 * A process faults on an executable mapping of file: make sure its code
 * ranges are cached.  May sleep.
 */
void um_codemap_prepare(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct cm_entry *e, *set, *victim;
	unsigned long flags;
	struct cm_key k;
	int i;

	if (!S_ISREG(inode->i_mode))
		return;
	cm_key_of(inode, &k);
	spin_lock_irqsave(&cm_lock, flags);
	e = cm_find(&k);
	spin_unlock_irqrestore(&cm_lock, flags);
	if (e)
		return;

	e = kmalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return;
	cm_read(file, e);
	e->key = k;

	spin_lock_irqsave(&cm_lock, flags);
	if (!cm_find(&k)) {
		set = cm_set(&k);
		victim = &set[0];
		for (i = 1; i < CM_WAYS; i++)
			if (set[i].used < victim->used)
				victim = &set[i];
		*victim = *e;
		victim->used = ++cm_clock;
	}
	spin_unlock_irqrestore(&cm_lock, flags);
	kfree(e);
}

/* The code ranges of page, mapped executable; called with spinlocks held */
void um_codemap_lookup(struct page *page, struct um_code_ranges *out)
{
	struct folio *folio = page_folio(page);
	struct address_space *mapping;
	struct cm_entry *e;
	unsigned long flags;
	struct cm_key k;
	u64 pos;
	int i, n = 0;

	out->n = UM_CODE_ALL;
	if (folio_test_anon(folio))
		return;
	mapping = folio_mapping(folio);
	if (!mapping || !mapping->host)
		return;
	cm_key_of(mapping->host, &k);
	pos = folio_pos(folio) + ((u64)folio_page_idx(folio, page) << PAGE_SHIFT);

	spin_lock_irqsave(&cm_lock, flags);
	e = cm_find(&k);
	if (!e || e->n == UM_CODE_ALL)
		goto out;
	for (i = 0; i < e->n; i++) {
		u64 s = max(e->r[i].start, pos);
		u64 t = min(e->r[i].end, pos + PAGE_SIZE);

		if (s >= t)
			continue;
		if (n == UM_CODE_MAX_RANGES) {
			n = UM_CODE_ALL;
			break;
		}
		out->r[n].start = s - pos;
		out->r[n].end = t - pos;
		n++;
	}
	out->n = n;
out:
	spin_unlock_irqrestore(&cm_lock, flags);
}
