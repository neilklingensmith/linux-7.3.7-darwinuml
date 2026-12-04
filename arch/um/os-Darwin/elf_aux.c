// SPDX-License-Identifier: GPL-2.0
/*
 * The macOS host passes no ELF auxiliary vector to a Mach-O program, so
 * there is no host vDSO or platform string to hand on.  AT_HWCAP for
 * UML's processes is derived from the host CPU's features instead.
 */
#include <stddef.h>
#include <sys/sysctl.h>
#include <init.h>
#include <elf_user.h>
#include <mem_user.h>
#include "internal.h"

char *elf_aux_platform;
long elf_aux_hwcap;

/* Linux arm64 HWCAP bits (arch/arm64/include/uapi/asm/hwcap.h) */
#define HWCAP_FP	(1 << 0)
#define HWCAP_ASIMD	(1 << 1)
#define HWCAP_EVTSTRM	(1 << 2)
#define HWCAP_AES	(1 << 3)
#define HWCAP_PMULL	(1 << 4)
#define HWCAP_SHA1	(1 << 5)
#define HWCAP_SHA2	(1 << 6)
#define HWCAP_CRC32	(1 << 7)
#define HWCAP_ATOMICS	(1 << 8)
#define HWCAP_FPHP	(1 << 9)
#define HWCAP_ASIMDHP	(1 << 10)
#define HWCAP_CPUID	(1 << 11)
#define HWCAP_ASIMDRDM	(1 << 12)
#define HWCAP_JSCVT	(1 << 13)
#define HWCAP_FCMA	(1 << 14)
#define HWCAP_LRCPC	(1 << 15)
#define HWCAP_DCPOP	(1 << 16)
#define HWCAP_SHA3	(1 << 17)
#define HWCAP_ASIMDDP	(1 << 20)
#define HWCAP_SHA512	(1 << 21)
#define HWCAP_ASIMDFHM	(1 << 23)
#define HWCAP_DIT	(1 << 24)
#define HWCAP_USCAT	(1 << 25)
#define HWCAP_ILRCPC	(1 << 26)
#define HWCAP_FLAGM	(1 << 27)
#define HWCAP_SSBS	(1 << 28)
#define HWCAP_SB	(1 << 29)

static int has(const char *name)
{
	int v = 0;
	size_t len = sizeof(v);

	if (sysctlbyname(name, &v, &len, NULL, 0) != 0)
		return 0;
	return v != 0;
}

__init void scan_elf_aux(char **envp)
{
	static const struct { const char *name; long bit; } feats[] = {
		{ "hw.optional.arm.FEAT_AES", HWCAP_AES },
		{ "hw.optional.arm.FEAT_PMULL", HWCAP_PMULL },
		{ "hw.optional.arm.FEAT_SHA1", HWCAP_SHA1 },
		{ "hw.optional.arm.FEAT_SHA256", HWCAP_SHA2 },
		{ "hw.optional.armv8_crc32", HWCAP_CRC32 },
		{ "hw.optional.arm.FEAT_LSE", HWCAP_ATOMICS },
		{ "hw.optional.arm.FEAT_FP16", HWCAP_FPHP | HWCAP_ASIMDHP },
		{ "hw.optional.arm.FEAT_RDM", HWCAP_ASIMDRDM },
		{ "hw.optional.arm.FEAT_JSCVT", HWCAP_JSCVT },
		{ "hw.optional.arm.FEAT_FCMA", HWCAP_FCMA },
		{ "hw.optional.arm.FEAT_LRCPC", HWCAP_LRCPC },
		{ "hw.optional.arm.FEAT_DPB", HWCAP_DCPOP },
		{ "hw.optional.arm.FEAT_SHA3", HWCAP_SHA3 },
		{ "hw.optional.arm.FEAT_DotProd", HWCAP_ASIMDDP },
		{ "hw.optional.arm.FEAT_SHA512", HWCAP_SHA512 },
		{ "hw.optional.arm.FEAT_FHM", HWCAP_ASIMDFHM },
		{ "hw.optional.arm.FEAT_DIT", HWCAP_DIT },
		{ "hw.optional.arm.FEAT_LSE2", HWCAP_USCAT },
		{ "hw.optional.arm.FEAT_LRCPC2", HWCAP_ILRCPC },
		{ "hw.optional.arm.FEAT_FlagM", HWCAP_FLAGM },
		{ "hw.optional.arm.FEAT_SSBS", HWCAP_SSBS },
		{ "hw.optional.arm.FEAT_SB", HWCAP_SB },
	};
	size_t i;

	elf_aux_hwcap = HWCAP_FP | HWCAP_ASIMD;
	for (i = 0; i < sizeof(feats) / sizeof(feats[0]); i++)
		if (has(feats[i].name))
			elf_aux_hwcap |= feats[i].bit;
	elf_aux_platform = "aarch64";
}
