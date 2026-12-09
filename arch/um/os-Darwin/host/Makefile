# SPDX-License-Identifier: GPL-2.0
#
# Build the Mach-O host program of UML on macOS:
#
#   make -f arch/um/os-Darwin/host/Makefile KOBJ=<dir>
#
# run from the top of the source tree.  KOBJ holds what the kernel build
# (ARCH=um SUBARCH=arm64, ELF) produced: vmlinux, include/generated,
# arch/um/include/generated, arch/um/kernel/config.c, and host-srcs.txt,
# the host-side sources kbuild recorded in its host-objs.list files.
# The result, $(KOBJ)/linux, is the host layer with vmlinux embedded.

srctree := $(CURDIR)
KOBJ ?= build-darwin
KOBJ := $(abspath $(KOBJ))
HOST := $(srctree)/arch/um/os-Darwin/host
OUT := $(KOBJ)/host

CC := clang
TARGET := -target arm64-apple-macos26.4
CFLAGS := $(TARGET) -O2 -g -Wall -Wno-unused-function \
	-Wno-unused-variable -Wno-unused-but-set-variable -Wno-missing-braces \
	-Wno-pointer-sign -fno-common \
	-D__UM_HOST__ -D__KERNEL__ -D_FILE_OFFSET_BITS=64 -D_DARWIN_C_SOURCE \
	-DDEV_NULL=\"/dev/null\" \
	-Dlongjmp=kernel_longjmp -Dsetjmp=kernel_setjmp \
	-I$(srctree)/arch/um/include/shared \
	-I$(srctree)/arch/um/include/shared/skas \
	-I$(srctree)/arch/arm64/um/shared -I$(srctree)/arch/um/os-Darwin \
	-I$(KOBJ)/include -I$(KOBJ)/arch/um/include/generated \
	-idirafter $(HOST)/include -idirafter $(srctree)/include \
	-idirafter $(srctree)/include/uapi \
	-include $(HOST)/darwin.h \
	-include $(srctree)/include/linux/kconfig.h \
	-include $(srctree)/include/linux/kern_levels.h -include user.h

SRCS := $(shell cat $(KOBJ)/host-srcs.txt) \
	$(HOST)/loader.c $(HOST)/kglue.c $(HOST)/errno.c

# 3D for virtio-gpu (CONFIG_UML_VIRTIO_GPU_3D): virglrenderer and libepoxy
# as one object whose only globals are their APIs (virgl-host.o, from
# build-darwin/scripts/build-virgl.sh), and OpenGL
VIRGL_PREFIX ?= $(srctree)/build-darwin/tools/prefix
ifneq ($(filter %/virgl_user.c,$(SRCS)),)
CFLAGS += -I$(VIRGL_PREFIX)/include
LIBS += $(VIRGL_PREFIX)/lib/virgl-host.o -framework OpenGL
GLUEFLAGS += --lib $(VIRGL_PREFIX)/lib/virgl-host.o --framework OpenGL
endif
ASRCS := $(HOST)/setjmp.S

# one flat object directory: name objects after their source path
objname = $(OUT)/$(subst /,__,$(patsubst $(srctree)/%,%,$(patsubst $(KOBJ)/%,%,$(1)))).o
OBJS := $(foreach s,$(SRCS) $(ASRCS),$(call objname,$(s)))

all: $(KOBJ)/linux

define compile_rule
$(call objname,$(1)): $(1) $(HOST)/darwin.h | $(OUT)
	$$(CC) $$(CFLAGS) -MMD -c $$< -o $$@
endef
$(foreach s,$(SRCS),$(eval $(call compile_rule,$(s))))
$(foreach s,$(ASRCS),$(eval $(call objname,$(s)): $(s) | $(OUT) ; $$(CC) $$(TARGET) -c $$< -o $$@))

$(OUT):
	mkdir -p $@

# host <-> kernel glue: trampolines and absolute symbols for the host's
# uses of the kernel, and the table the loader resolves kernel imports from
$(OUT)/glue.S: $(OBJS) $(KOBJ)/vmlinux $(HOST)/genglue.py
	python3 -I $(HOST)/genglue.py --vmlinux $(KOBJ)/vmlinux \
		--out-s $(OUT)/glue.S --out-c $(OUT)/glue_tab.c $(GLUEFLAGS) $(OBJS)
$(OUT)/glue_tab.c: $(OUT)/glue.S

$(OUT)/glue.o: $(OUT)/glue.S
	$(CC) $(TARGET) -c $< -o $@
# glue.S too: genglue.py writes glue_tab.c as a side effect of glue.S
$(OUT)/glue_tab.o: $(OUT)/glue_tab.c $(OUT)/glue.S
	$(CC) $(TARGET) -O2 -c $< -o $@

$(KOBJ)/linux: $(OBJS) $(OUT)/glue.o $(OUT)/glue_tab.o $(KOBJ)/vmlinux \
		$(HOST)/linux.entitlements
	$(CC) $(TARGET) -o $@ $(OBJS) $(OUT)/glue.o $(OUT)/glue_tab.o \
		$(LIBS) -Wl,-sectcreate,__VMLINUX,__vmlinux,$(KOBJ)/vmlinux
	codesign -s - -f --entitlements $(HOST)/linux.entitlements $@

clean:
	rm -rf $(OUT) $(KOBJ)/linux

.PHONY: all clean

-include $(OBJS:.o=.d)
