#!/usr/bin/env python3
# archgcc-pkgbuild.py IN OUT: turn Arch Linux ARM's gcc PKGBUILD (at
# 16.1.1+r12, ALARM PKGBUILDs commit 50e0a93f2daf) into one that builds
# only the gcc package, with gcc's own programs (gcc, g++, cpp, cc1,
# cc1plus, collect2, lto1, lto-wrapper, ...) linked as PIE: UML on macOS
# maps nothing below 4 GiB, and Arch links them non-PIE (gcc's build adds
# -no-pie to them unless --enable-host-pie), so they die at once.
# The version and release stay the repo's, so the package fits the
# libgcc/libstdc++/... packages already installed.
# Also: C, C++ and LTO only (what the gcc package holds), no 3-stage
# bootstrap, no libgccjit, no libstdc++ API man pages (doxygen).
# Every edit must apply exactly once, or this stops.
import re, sys

src = open(sys.argv[1]).read()

def sub(old, new, count=1):
    global src
    n = src.count(old)
    if n != count:
        sys.exit(f"archgcc-pkgbuild: expected {count} of {old!r}, found {n}")
    src = src.replace(old, new)

def sub_re(pat, new):
    global src
    src, n = re.subn(pat, new, src, flags=re.S | re.M)
    if n != 1:
        sys.exit(f"archgcc-pkgbuild: expected 1 match of {pat!r}, found {n}")

# only the gcc package, for this machine (ALARM's build system sets arch)
sub_re(r"^arch=\(.*?\)\n", "arch=(aarch64)\n")
sub_re(r"^pkgname=\(.*?\)[^\n]*\n", "pkgname=(gcc)\n")
sub_re(r"^makedepends=\(.*?\)[^\n]*\n",
       "makedepends=(binutils libisl libmpc python zstd)\n")
# the source as a tarball of the same commit (no git history to clone)
sub_re(r"^source=\(.*?\)[^\n]*\n",
       "source=(gcc-$_commit.tar.gz::https://github.com/gcc-mirror/gcc/archive/$_commit.tar.gz\n"
       "        c89 c99)\n")
sub_re(r"^(sha256sums|b2sums|md5sums|sha512sums)=\(.*?\)[^\n]*\n", "sha256sums=(SKIP SKIP SKIP)\n")
sub_re(r"^validpgpkeys=\(.*?\)[^\n]*\n", "")
sub_re(r"^pkgver\(\) \{\n.*?^\}\n", "")
sub("[[ ! -d gcc ]] && ln -s gcc-${pkgver/+/-} gcc", "[[ ! -d gcc ]] && ln -s gcc-$_commit gcc")
sub('  patch -Np0 < "$srcdir/gcc-ada-repro.patch"\n', "")
sub('  mkdir -p "$srcdir/libgccjit-build"\n', "")

# the build: PIE host programs, C/C++/LTO, one stage
sub("      --enable-default-pie\n", "      --enable-default-pie\n      --enable-host-pie\n")
sub("--enable-languages=c,c++,d,fortran,go,lto,m2,objc,obj-c++,rust,cobol \\\n    --enable-bootstrap \\",
    "--enable-languages=c,c++,lto \\\n    --disable-bootstrap \\")
sub_re(r'^  make -O STAGE1_CFLAGS="-O2" \\\n.*?bootstrap\n.*?^\}\n',
       '  make -O LDFLAGS_FOR_TARGET="$LDFLAGS"\n}\n')
sub_re(r"^check\(\) \{\n.*?^\}\n", "")

# package_gcc: man/info pages of languages not built are not there
sub("  rm \"$pkgdir\"/usr/share/man/man1/{gccgo,gfortran,lto-dump,gdc,gm2,gcobol}.1\n",
    "  rm -f \"$pkgdir\"/usr/share/man/man1/{gccgo,gfortran,lto-dump,gdc,gm2,gcobol}.1\n")
sub("  rm \"$pkgdir\"/usr/share/man/man3/gcobol-io.3\n",
    "  rm -f \"$pkgdir\"/usr/share/man/man3/gcobol-io.3\n")
sub("  rm \"$pkgdir\"/usr/share/info/{gccgo,gfortran,gdc,m2}.info\n",
    "  rm -f \"$pkgdir\"/usr/share/info/{gccgo,gfortran,gdc,m2}.info\n")
sub('  make -C $CHOST/libstdc++-v3/doc DESTDIR="$pkgdir" doc-install-man\n', "")
# libquadmath may be left out without Fortran
sub('  make -C $CHOST/libquadmath DESTDIR="$pkgdir" install-nodist_libsubincludeHEADERS\n',
    '  if [[ -f $CHOST/libquadmath/Makefile ]]; then\n'
    '    make -C $CHOST/libquadmath DESTDIR="$pkgdir" install-nodist_libsubincludeHEADERS\n'
    '  fi\n')

# keep package_gcc and the helpers it calls; drop the other packages
funcs = re.findall(r"^(package_[\w+.-]+) ?\(\) \{\n.*?^\}\n", src, flags=re.S | re.M)
for f in funcs:
    if f != "package_gcc":
        sub_re(rf"^{re.escape(f)} ?\(\) \{{\n.*?^\}}\n", "")
src = src.replace("pkgdesc=\"The GNU Compiler Collection - C and C++ frontends\"",
                  "pkgdesc=\"The GNU Compiler Collection - C and C++ frontends (PIE programs, for UML on macOS)\"")
open(sys.argv[2], "w").write(src)
