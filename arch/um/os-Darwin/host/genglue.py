#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Generate the glue between the two link units of UML on macOS.

vmlinux is an ELF shared object that the host program (Mach-O) maps at a
fixed address, UM_KERNEL_BASE.  This script writes:

  glue.S      host -> kernel: for every kernel symbol the host objects use,
              a trampoline (functions) or an absolute symbol (data), both
              pointing at UM_KERNEL_BASE + st_value.  A host reference to
              __kernel_X means the kernel's X even when the host has an X of
              its own (used by the printk/panic shims).
  glue_tab.c  kernel -> host: the table uml_load_kernel() resolves the
              kernel's undefined symbols from.

Names the host objects leave undefined resolve, in order, to libSystem (if
the SDK's libSystem exports them), to the static libraries (--lib) and
frameworks (--framework) the host program is linked with, and then to the
kernel.
"""
import argparse
import glob
import os
import re
import struct
import subprocess
import sys

UM_KERNEL_BASE = 0x200000000000

# Kernel functions the host must not call directly: their variadic or
# va_list arguments differ between AAPCS64 and Darwin arm64.
VARIADIC = {
    '_printk', 'printk', 'vprintk', 'panic', 'vpanic', 'sprintf', 'snprintf',
    'scnprintf', 'vsprintf', 'vsnprintf', 'vscnprintf', 'sscanf', 'vsscanf',
    'kasprintf', 'kvasprintf', 'os_info', 'os_warn', 'printf',
}

# kernel imports served by a differently named host function
IMPORT_ALIASES = {
    'sbrk': 'uml_sbrk',
}


def elf_symbols(path):
    """Return (defined, undefined_dynamic): defined maps name -> (value, type)."""
    data = open(path, 'rb').read()
    if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        sys.exit('%s: not a little-endian ELF64 file' % path)
    (e_shoff,) = struct.unpack_from('<Q', data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', data, 0x3a)
    sections = []
    for i in range(e_shnum):
        sections.append(struct.unpack_from('<IIQQQQIIQQ', data,
                                           e_shoff + i * e_shentsize))

    def syms(sh_type):
        out = []
        for sh in sections:
            if sh[1] != sh_type:
                continue
            strtab = sections[sh[6]]
            stroff = strtab[4]
            for off in range(sh[4], sh[4] + sh[5], sh[9]):
                st_name, st_info, st_other, st_shndx, st_value, st_size = \
                    struct.unpack_from('<IBBHQQ', data, off)
                end = data.index(b'\0', stroff + st_name)
                name = data[stroff + st_name:end].decode()
                out.append((name, st_info >> 4, st_info & 0xf, st_shndx,
                            st_value))
        return out

    defined = {}
    for name, bind, typ, shndx, value in syms(2):          # SHT_SYMTAB
        if not name or bind not in (1, 2) or shndx == 0:   # GLOBAL, WEAK
            continue
        if name not in defined or bind == 1:
            defined[name] = (value, typ)
    undefined = sorted({name for name, bind, typ, shndx, value in syms(11)
                        if name and shndx == 0})          # SHT_DYNSYM
    return defined, undefined


def libsystem_exports(sdk, frameworks=()):
    names = set()
    tbds = [os.path.join(sdk, 'usr/lib/libSystem.B.tbd')]
    tbds += glob.glob(os.path.join(sdk, 'usr/lib/system/*.tbd'))
    for fw in frameworks:
        tbd = os.path.join(sdk, 'System/Library/Frameworks',
                           fw + '.framework', fw + '.tbd')
        if not os.path.exists(tbd):
            sys.exit('genglue: no framework ' + fw + ' in the SDK')
        tbds.append(tbd)
    for tbd in tbds:
        text = open(tbd).read()
        names.update(re.findall(r"'?(_[A-Za-z0-9_$.]+)'?", text))
    return names


def macho_symbols(nm, objs):
    defined, undefined = set(), set()
    out = subprocess.run([nm, '-g', '-P'] + objs, check=True,
                         capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 2 or parts[0].endswith(':'):
            continue
        name, typ = parts[0], parts[1]
        if typ == 'U':
            undefined.add(name)
        else:
            defined.add(name)
    return defined, undefined - defined


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vmlinux', required=True)
    ap.add_argument('--out-s', required=True)
    ap.add_argument('--out-c', required=True)
    ap.add_argument('--sdk', default=subprocess.run(
        ['xcrun', '--show-sdk-path'], capture_output=True,
        text=True).stdout.strip())
    ap.add_argument('--lib', action='append', default=[])
    ap.add_argument('--framework', action='append', default=[])
    ap.add_argument('objs', nargs='+')
    args = ap.parse_args()

    kdef, kimports = elf_symbols(args.vmlinux)
    libsys = libsystem_exports(args.sdk, args.framework)
    if args.lib:
        libsys |= macho_symbols('nm', args.lib)[0]
    hdef, hundef = macho_symbols('nm', args.objs)

    # provided by the static linker, or by glue_tab.c itself
    linker = {'__mh_execute_header', '_um_host_syms', '_um_host_nsyms',
              '_um_kernel_base'}
    tramps, absdata, missing = {}, {}, []
    for msym in sorted(hundef - linker):
        name = msym[1:]
        if name.startswith('__kernel_'):
            kname = name[len('__kernel_'):]
        elif msym in libsys:
            continue
        else:
            kname = name
        if kname not in kdef:
            missing.append(name)
            continue
        if kname in VARIADIC and not name.startswith('__kernel_'):
            sys.exit('genglue: host code calls the kernel\'s variadic or '
                     'va_list function %s; give the host its own' % kname)
        value, typ = kdef[kname]
        addr = UM_KERNEL_BASE + value
        if typ == 2:                                    # STT_FUNC
            tramps[msym] = (addr, kname)
        else:
            absdata[msym] = (addr, kname)
    if missing:
        sys.exit('genglue: host objects use symbols defined nowhere: ' +
                 ' '.join(missing))

    with open(args.out_s, 'w') as f:
        f.write('/* generated by genglue.py: host -> kernel glue */\n')
        f.write('#define UM_KERNEL_BASE 0x%x\n' % UM_KERNEL_BASE)
        for msym, (addr, kname) in sorted(absdata.items()):
            f.write('\t.globl %s\n\t.set %s, 0x%x\t/* %s */\n' %
                    (msym, msym, addr, kname))
        f.write('\t.text\n')
        for msym, (addr, kname) in sorted(tramps.items()):
            f.write('\t.globl %s\n\t.p2align 3\n%s:\t/* %s */\n'
                    '\tldr x16, 1f\n\tbr x16\n1:\t.quad 0x%x\n' %
                    (msym, msym, kname, addr))

    with open(args.out_c, 'w') as f:
        f.write('/* generated by genglue.py: kernel -> host symbol table */\n')
        f.write('struct um_host_sym { const char *name; void *addr; };\n')
        for i, name in enumerate(kimports):
            target = IMPORT_ALIASES.get(name, name)
            f.write('extern char um_hs_%d __asm__("_%s");\n' % (i, target))
        f.write('const struct um_host_sym um_host_syms[] = {\n')
        for i, name in enumerate(kimports):
            f.write('\t{ "%s", &um_hs_%d },\n' % (name, i))
        f.write('};\nconst int um_host_nsyms = %d;\n' % len(kimports))
        f.write('const unsigned long um_kernel_base = 0x%xUL;\n' %
                UM_KERNEL_BASE)

    print('genglue: %d trampolines, %d data symbols, %d kernel imports' %
          (len(tramps), len(absdata), len(kimports)))


if __name__ == '__main__':
    main()
