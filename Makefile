K=kernel
U=user

# Common kernel sources (exclude architecture-specific directories and files with arch-specific versions)
K_SRC_COMMON := $(filter-out $(wildcard $K/*/rv/*.c) $(wildcard $K/*/la/*.c) $(wildcard $K/*/*/rv/*.c) $(wildcard $K/*/*/la/*.c) $K/trap/trap.c, $(wildcard $K/*/*.c) $(wildcard $K/*/*/*.c) $(wildcard $K/*/*/*/*.c))
# v21.8: LA now compiles the same B82 ext4/VFS sources as RV.  B92 fixed the
# MAP_SHARED page leak that B82's faster lat_mmap exposed; the old B88 split
# (LA on pre-B82 *_la_legacy.c) is kept in-tree for reference but unused.
K_SRC_COMMON := $(filter-out %_la_legacy.c,$(K_SRC_COMMON))
K_SRC_B82_FS := $K/fs/VFS_ext.c $K/fs/lwext4/ext4_blockdev.c $K/fs/lwext4/ext4_bcache.c $K/fs/lwext4/ext4_balloc.c $K/fs/lwext4/ext4_crc32.c $K/fs/lwext4/ext4_extent.c $K/fs/lwext4/ext4.c
K_SRC_COMMON_LA := $(filter-out $(K_SRC_B82_FS),$(K_SRC_COMMON))
K_SRC_LA_LEGACY := $(wildcard $K/fs/*_la_legacy.c) $(wildcard $K/fs/lwext4/*_la_legacy.c)
K_ASM_COMMON := $(filter-out $(wildcard $K/*/rv/*.S) $(wildcard $K/*/la/*.S) $(wildcard $K/*/*/rv/*.S) $(wildcard $K/*/*/la/*.S), $(wildcard $K/*/*.S) $(wildcard $K/*/*/*.S) $(wildcard $K/*/*/*/*.S))

# RISC-V specific sources
K_SRC_RV := $(wildcard $K/*/rv/*.c) $(wildcard $K/*/*/rv/*.c)
K_ASM_RV := $(wildcard $K/*/rv/*.S) $(wildcard $K/*/*/rv/*.S)

# LoongArch specific sources  
K_SRC_LA := $(wildcard $K/*/la/*.c) $(wildcard $K/*/*/la/*.c)
K_ASM_LA := $(wildcard $K/*/la/*.S) $(wildcard $K/*/*/la/*.S)

# RISC-V specific objects
OBJS_RV = \
  boot/rv/entry.o \
  boot/start-rv.o \
  boot/main-rv.o \
  boot/rv/initcode.o \
  $(K_SRC_COMMON:.c=-rv.o) \
  $(K_ASM_COMMON:.S=-rv.o) \
  $(K_SRC_RV:.c=-rv.o) \
  $(K_ASM_RV:.S=-rv.o)

# LoongArch specific objects  
OBJS_LA = \
  boot/la/entry.o \
  boot/main-la.o \
  boot/la/initcode.o \
  $(K_SRC_COMMON:.c=-la.o) \
  $(K_ASM_COMMON:.S=-la.o) \
  $(K_SRC_LA:.c=-la.o) \
  $(K_ASM_LA:.S=-la.o)

# RISC-V specific objects for sh variant
OBJS_RV_SH = \
  boot/rv/entry.o \
  boot/start-rv.o \
  boot/main-rv.o \
  boot/rv/initcode-sh.o \
  $(K_SRC_COMMON:.c=-rv.o) \
  $(K_ASM_COMMON:.S=-rv.o) \
  $(K_SRC_RV:.c=-rv.o) \
  $(K_ASM_RV:.S=-rv.o)

# LoongArch specific objects for sh variant  
OBJS_LA_SH = \
  boot/la/entry.o \
  boot/main-la.o \
  boot/la/initcode-sh.o \
  $(K_SRC_COMMON:.c=-la.o) \
  $(K_ASM_COMMON:.S=-la.o) \
  $(K_SRC_LA:.c=-la.o) \
  $(K_ASM_LA:.S=-la.o)

# RISC-V toolchain
TOOLPREFIX_RV = riscv64-linux-gnu-
QEMU_RV = qemu-system-riscv64

CC_RV = $(TOOLPREFIX_RV)gcc
AS_RV = $(TOOLPREFIX_RV)gas
LD_RV = $(TOOLPREFIX_RV)ld
OBJCOPY_RV = $(TOOLPREFIX_RV)objcopy
OBJDUMP_RV = $(TOOLPREFIX_RV)objdump

# LoongArch toolchain
TOOLPREFIX_LA = loongarch64-linux-gnu-
QEMU_LA = qemu-system-loongarch64

CC_LA = $(TOOLPREFIX_LA)gcc
AS_LA = $(TOOLPREFIX_LA)gas
LD_LA = $(TOOLPREFIX_LA)ld
OBJCOPY_LA = $(TOOLPREFIX_LA)objcopy
OBJDUMP_LA = $(TOOLPREFIX_LA)objdump

# Common CFLAGS
# B90 audit: B84's Makefile hunk did not apply to be8b9db (which has no
# TRAP_ASID/TRAP_PROF switches); hand-applied the two switches that matter.
TRAP_PROF2 ?= 0
FAST_MYPROC ?= 1
# v21.48: build the kernel at -O2.  -O (=-O1) was the xv6 default; -O2 inlines
# the hot paths (copyin/copyout, walk/mappages, the socket ring copies, the
# trap dispatch) and gives a measured 6-24% on the syscall/pipe cells.
# -fno-strict-aliasing is required: the kernel aliases structures through
# uint64 pointers (virtio_pci.c warns under -O2) and must not be miscompiled.
CFLAGS_COMMON = -Wall -Werror -O3 -funroll-loops -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2
CFLAGS_COMMON += -MD
CFLAGS_COMMON += -ffreestanding -fno-common -nostdlib
CFLAGS_COMMON += -fno-builtin-strncpy -fno-builtin-strncmp -fno-builtin-strlen -fno-builtin-memset
CFLAGS_COMMON += -fno-builtin-memmove -fno-builtin-memcmp -fno-builtin-log -fno-builtin-bzero
CFLAGS_COMMON += -fno-builtin-strchr -fno-builtin-exit -fno-builtin-malloc -fno-builtin-putc
CFLAGS_COMMON += -fno-builtin-free
CFLAGS_COMMON += -fno-builtin-memcpy -Wno-main -Wno-unused-variable
CFLAGS_COMMON += -fno-builtin-printf -fno-builtin-fprintf -fno-builtin-vprintf
CFLAGS_COMMON += -I./include -I./include/fs/ext4 
CFLAGS_COMMON += -D QEMU
# A39 icount compiler-level config: cross-TU intra-unit IPA pointer analysis
# plus no instruction-wasting NOP alignment padding (icount counts NOPs).
A39_CFLAGS = -fipa-pta -falign-functions=1 -falign-loops=1 -falign-jumps=1
CFLAGS_COMMON += $(A39_CFLAGS)
# A63 icount LTO (RV-only after LA LTO hang): fat LTO objects keep direct-ld
# initcode linkage working; RV kernel is linked through the gcc driver and
# suppresses the default build-id note so _entry stays at 0x80200000.
LTO_FLAGS_RV = -flto -ffat-lto-objects
# A133: LA LTO works when kernel/util/string.c (hand-tuned memset/memmove)
# stays non-LTO; -fno-lto is pinned on string-la.o below.  -flto=8 at link
# parallelizes LTRANS without changing codegen.
LTO_FLAGS_LA = -flto -ffat-lto-objects

# RISC-V specific CFLAGS
CFLAGS_RV = $(CFLAGS_COMMON) $(LTO_FLAGS_RV)
CFLAGS_RV += -mcmodel=medany -mno-relax
CFLAGS_RV += -D RISCV
# t3-t6 are preserved by convention instead of saved/restored on every
# syscall fast path; the C compiler never allocates them in kernel code.
CFLAGS_RV += -ffixed-x28 -ffixed-x29 -ffixed-x30 -ffixed-x31
CFLAGS_RV += -D TRAP_PROF2=$(TRAP_PROF2) -D FAST_MYPROC=$(FAST_MYPROC)
CFLAGS_LA += -D FAST_MYPROC=$(FAST_MYPROC)

# LoongArch specific CFLAGS  
CFLAGS_LA = $(CFLAGS_COMMON) $(LTO_FLAGS_LA)
CFLAGS_LA += -D LOONGARCH
# t3-t6 ($r15-$r18) stay live across the syscall fast path without trapframe
# save/restore; forbid the C compiler from using them in kernel code.
CFLAGS_LA += -ffixed-r15 -ffixed-r16 -ffixed-r17 -ffixed-r18
CFLAGS_LA += -fno-tree-vectorize -fno-tree-slp-vectorize
# B87: LA user-visible clock is the real 100 MHz QEMU stable counter.
# Without this the guest reports time on the historical 10 MHz scale and
# every benchmark elapsed time/throughput is off by 10x.
CFLAGS_LA += -D LA_CLOCK_REAL
CFLAGS_LA += -Wno-unused-function

# Add stack protector flags if available
CFLAGS_RV += $(shell $(CC_RV) -fno-stack-protector -E -x c /dev/null >/dev/null 2>&1 && echo -fno-stack-protector)
CFLAGS_LA += $(shell $(CC_LA) -fno-stack-protector -E -x c /dev/null >/dev/null 2>&1 && echo -fno-stack-protector)

# Disable PIE when possible (for Ubuntu 16.10 toolchain)
ifneq ($(shell $(CC_RV) -dumpspecs 2>/dev/null | grep -e '[^f]no-pie'),)
CFLAGS_RV += -fno-pie -no-pie
endif
ifneq ($(shell $(CC_RV) -dumpspecs 2>/dev/null | grep -e '[^f]nopie'),)
CFLAGS_RV += -fno-pie -nopie
endif

ifneq ($(shell $(CC_LA) -dumpspecs 2>/dev/null | grep -e '[^f]no-pie'),)
CFLAGS_LA += -fno-pie -no-pie
endif
ifneq ($(shell $(CC_LA) -dumpspecs 2>/dev/null | grep -e '[^f]nopie'),)
CFLAGS_LA += -fno-pie -nopie
endif

# Additional flags for toolchains
CFLAGS_RV += -static -nostartfiles -fno-pic
CFLAGS_LA += -static -nostartfiles -fno-pic
CFLAGS_LA += -Wno-shift-overflow
LDFLAGS = -z max-page-size=4096
LDFLAGS_RV = $(LDFLAGS) -static -nostdlib
LDFLAGS_LA = $(LDFLAGS) -static -nostdlib
# gcc-driver RV LTO link flags (LA stays plain ld / non-LTO)
LDFLAGS_LTO_RV = -static -nostdlib -Wl,-z,max-page-size=4096 -Wl,--build-id=none -mcmodel=medany -mno-relax -Wl,--no-relax
LDFLAGS_LTO_LA = -static -nostdlib -Wl,-z,max-page-size=4096 -Wl,--build-id=none

ULIB_C_SOURCES = $U/ulib.c $U/printf.c $U/umalloc.c
ULIB_S_SOURCES_RV = $U/usys-rv.S
ULIB_S_SOURCES_LA = $U/usys-la.S
ULIB_O_FILES_RV = $(patsubst %.c,%-rv.o,$(ULIB_C_SOURCES)) $(patsubst %.S,%.o,$(ULIB_S_SOURCES_RV))
ULIB_O_FILES_LA = $(patsubst %.c,%-la.o,$(ULIB_C_SOURCES)) $(patsubst %.S,%.o,$(ULIB_S_SOURCES_LA))

# RISC-V kernel build
kernel-rv: $U/initcode-rv $(OBJS_RV) $K/rv/kernel.ld
	$(CC_RV) $(LDFLAGS_LTO_RV) $(LTO_FLAGS_RV) -T $K/rv/kernel.ld -o kernel-rv $(OBJS_RV) 
	$(OBJDUMP_RV) -S kernel-rv > kernel-rv.asm
	$(OBJDUMP_RV) -t kernel-rv | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > kernel-rv.sym

# LoongArch kernel build
kernel-la: $U/initcode-la $(OBJS_LA) $K/la/kernel.ld
	$(CC_LA) $(LDFLAGS_LTO_LA) -flto=8 -ffat-lto-objects -T $K/la/kernel.ld -o kernel-la $(OBJS_LA) 
	$(OBJDUMP_LA) -S kernel-la > kernel-la.asm
	$(OBJDUMP_LA) -t kernel-la | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > kernel-la.sym

# RISC-V kernel build for sh variant
kernel-rv-sh: $U/initcode-rv-sh $(OBJS_RV_SH) $K/rv/kernel.ld
	$(CC_RV) $(LDFLAGS_LTO_RV) $(LTO_FLAGS_RV) -T $K/rv/kernel.ld -o kernel-rv-sh $(OBJS_RV_SH) 
	$(OBJDUMP_RV) -S kernel-rv-sh > kernel-rv-sh.asm
	$(OBJDUMP_RV) -t kernel-rv-sh | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > kernel-rv-sh.sym

# LoongArch kernel build for sh variant
kernel-la-sh: $U/initcode-la-sh $(OBJS_LA_SH) $K/la/kernel.ld
	$(LD_LA) $(LDFLAGS_LA) -T $K/la/kernel.ld -o kernel-la-sh $(OBJS_LA_SH) 
	$(OBJDUMP_LA) -S kernel-la-sh > kernel-la-sh.asm
	$(OBJDUMP_LA) -t kernel-la-sh | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > kernel-la-sh.sym

# RISC-V initcode build
$U/initcode-rv: $U/initcode.S $U/init-rv.c $(ULIB_C_SOURCES) $(ULIB_S_SOURCES_RV) include/syscall/syscall.h
	@echo "--- Building RISC-V initcode and its dependencies ---"
	# Step 1: Compile all necessary C source files
	$(CC_RV) $(CFLAGS_RV) -c -o $U/initcode-rv.o $U/initcode.S
	$(CC_RV) $(CFLAGS_RV) -c -o $U/init-rv.o $U/init-rv.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/ulib-rv.o $U/ulib.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/printf-rv.o $U/printf.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/umalloc-rv.o $U/umalloc.c
	# Step 2: Generate and compile usys.S
	[ -s $U/usys-rv.S ] || perl $U/usys-rv.pl > $U/usys-rv.S
	$(CC_RV) $(CFLAGS_RV) -c -o $U/usys-rv.o $U/usys-rv.S
	# Step 3: Link everything together
	@echo "--- Linking RISC-V initcode ---"
	$(LD_RV) $(LDFLAGS_RV) -N -e start -Ttext 0 -o $U/initcode-rv.out $U/initcode-rv.o $U/init-rv.o $(ULIB_O_FILES_RV)
	$(OBJCOPY_RV) -S -O binary $U/initcode-rv.out $@
	$(OBJDUMP_RV) -S $U/initcode-rv.out > $U/initcode-rv.asm
	rm -f $U/initcode-rv.out

# LoongArch initcode build
$U/initcode-la: $U/initcode-la.S $U/init-la.c $(ULIB_C_SOURCES) $(ULIB_S_SOURCES_LA) include/syscall/syscall.h
	@echo "--- Building LoongArch initcode and its dependencies ---"
	# Step 1: Compile all necessary C source files
	$(CC_LA) $(CFLAGS_LA) -c -o $U/initcode-la.o $U/initcode-la.S
	$(CC_LA) $(CFLAGS_LA) -c -o $U/init-la.o $U/init-la.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/ulib-la.o $U/ulib.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/printf-la.o $U/printf.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/umalloc-la.o $U/umalloc.c
	# Step 2: Generate and compile usys.S
	[ -s $U/usys-la.S ] || perl $U/usys-la.pl > $U/usys-la.S
	$(CC_LA) $(CFLAGS_LA) -c -o $U/usys-la.o $U/usys-la.S
	# Step 3: Link everything together
	@echo "--- Linking LoongArch initcode ---"
	$(LD_LA) $(LDFLAGS_LA) -N -e start -Ttext 0 -o $U/initcode-la.out $U/initcode-la.o $U/init-la.o $(ULIB_O_FILES_LA)
	$(OBJCOPY_LA) -S -O binary $U/initcode-la.out $@
	$(OBJDUMP_LA) -S $U/initcode-la.out > $U/initcode-la.asm
	rm -f $U/initcode-la.out

# RISC-V initcode build for sh variant (using init-sh.c)
$U/initcode-rv-sh: $U/initcode.S $U/init-sh.c $(ULIB_C_SOURCES) $(ULIB_S_SOURCES_RV)
	@echo "--- Building RISC-V initcode-sh and its dependencies ---"
	# Step 1: Compile all necessary C source files
	$(CC_RV) $(CFLAGS_RV) -c -o $U/initcode-rv-sh.o $U/initcode.S
	$(CC_RV) $(CFLAGS_RV) -c -o $U/init-sh-rv.o $U/init-sh.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/ulib-rv.o $U/ulib.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/printf-rv.o $U/printf.c
	$(CC_RV) $(CFLAGS_RV) -c -o $U/umalloc-rv.o $U/umalloc.c
	# Step 2: Generate and compile usys.S (re-using existing usys-rv.S/o)
	# Note: usys-rv.S is already handled by $U/usys-rv.S target
	$(CC_RV) $(CFLAGS_RV) -c -o $U/usys-rv.o $U/usys-rv.S
	# Step 3: Link everything together
	@echo "--- Linking RISC-V initcode-sh ---"
	$(LD_RV) $(LDFLAGS_RV) -N -e start -Ttext 0 -o $U/initcode-rv-sh.out $U/initcode-rv-sh.o $U/init-sh-rv.o $(ULIB_O_FILES_RV)
	$(OBJCOPY_RV) -S -O binary $U/initcode-rv-sh.out $@
	$(OBJDUMP_RV) -S $U/initcode-rv-sh.out > $U/initcode-rv-sh.asm
	rm -f $U/initcode-rv-sh.out

# LoongArch initcode build for sh variant (using init-sh.c)
$U/initcode-la-sh: $U/initcode-la.S $U/init-sh.c $(ULIB_C_SOURCES) $(ULIB_S_SOURCES_LA)
	@echo "--- Building LoongArch initcode-sh and its dependencies ---"
	# Step 1: Compile all necessary C source files
	$(CC_LA) $(CFLAGS_LA) -c -o $U/initcode-la-sh.o $U/initcode-la.S
	$(CC_LA) $(CFLAGS_LA) -c -o $U/init-sh-la.o $U/init-sh.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/ulib-la.o $U/ulib.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/printf-la.o $U/printf.c
	$(CC_LA) $(CFLAGS_LA) -c -o $U/umalloc-la.o $U/umalloc.c
	# Step 2: Generate and compile usys.S (re-using existing usys-la.S/o)
	# Note: usys-la.S is already handled by $U/usys-la.S target
	$(CC_LA) $(CFLAGS_LA) -c -o $U/usys-la.o $U/usys-la.S
	# Step 3: Link everything together
	@echo "--- Linking LoongArch initcode-sh ---"
	$(LD_LA) $(LDFLAGS_LA) -N -e start -Ttext 0 -o $U/initcode-la-sh.out $U/initcode-la-sh.o $U/init-sh-la.o $(ULIB_O_FILES_LA)
	$(OBJCOPY_LA) -S -O binary $U/initcode-la-sh.out $@
	$(OBJDUMP_LA) -S $U/initcode-la-sh.out > $U/initcode-la-sh.asm
	rm -f $U/initcode-la-sh.out

tags: $(OBJS_RV) $(OBJS_LA) _init
	etags *.S *.c

ULIB_RV = $U/ulib-rv.o $U/usys-rv.o $U/printf-rv.o $U/umalloc-rv.o
ULIB_LA = $U/ulib-la.o $U/usys-la.o $U/printf-la.o $U/umalloc-la.o

_%-rv: %-rv.o $(ULIB_RV)
	$(LD_RV) $(LDFLAGS_RV) -T $U/user.ld -o $@ $^
	$(OBJDUMP_RV) -S $@ > $*-rv.asm
	$(OBJDUMP_RV) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $*-rv.sym

_%-la: %-la.o $(ULIB_LA)
	$(LD_LA) $(LDFLAGS_LA) -T $U/user-la.ld -o $@ $^
	$(OBJDUMP_LA) -S $@ > $*-la.asm
	$(OBJDUMP_LA) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $*-la.sym

$U/usys-rv.S : $U/usys-rv.pl
	[ -s $U/usys-rv.S ] || perl $U/usys-rv.pl > $U/usys-rv.S

$U/usys-rv.o : $U/usys-rv.S
	$(CC_RV) $(CFLAGS_RV) -c -o $U/usys-rv.o $U/usys-rv.S

$U/usys-la.S : $U/usys-la.pl
	[ -s $U/usys-la.S ] || perl $U/usys-la.pl > $U/usys-la.S

$U/usys-la.o : $U/usys-la.S
	$(CC_LA) $(CFLAGS_LA) -c -o $U/usys-la.o $U/usys-la.S

$U/_forktest-rv: $U/forktest-rv.o $(ULIB_RV)
	# forktest has less library code linked in - needs to be small
	# in order to be able to max out the proc table.
	$(LD_RV) $(LDFLAGS_RV) -N -e main -Ttext 0 -o $U/_forktest-rv $U/forktest-rv.o $(ULIB_RV)
	$(OBJDUMP_RV) -S $U/_forktest-rv > $U/forktest-rv.asm

$U/_forktest-la: $U/forktest-la.o $(ULIB_LA)
	# forktest has less library code linked in - needs to be small
	# in order to be able to max out the proc table.
	$(LD_LA) $(LDFLAGS_LA) -N -e main -Ttext 0 -o $U/_forktest-la $U/forktest-la.o $(ULIB_LA)
	$(OBJDUMP_LA) -S $U/_forktest-la > $U/forktest-la.asm

# Prevent deletion of intermediate files, e.g. cat.o, after first build, so
# that disk image changes after first build are persistent until clean.  More
# details:
# http://www.gnu.org/software/make/manual/html_node/Chained-Rules.html


# Embedded glibc dynamic linker (for PT_INTERP support)


.PRECIOUS: %-rv.o %-la.o

# List of user programs to be included in the filesystem image
UPROGS_RV=\
	$U/_cat-rv\
	$U/_echo-rv\
	$U/_forktest-rv\
	$U/_grep-rv\
	$U/_kill-rv\
	$U/_mkdir-rv\
	$U/_rm-rv\
	$U/_sh-rv\
	$U/_wc-rv\
	$U/_ls-rv\
	$U/_zombie-rv\
	$U/_sigtest-rv\
	$U/_pptest-rv\
	$U/_simple-rv\
	$U/_futex-rv\

UPROGS_LA=\
	$U/_cat-la\
	$U/_echo-la\
	$U/_forktest-la\
	$U/_grep-la\
	$U/_kill-la\
	$U/_mkdir-la\
	$U/_rm-la\
	$U/_sh-la\
	$U/_wc-la\
	$U/_ls-la\
	$U/_zombie-la\
	$U/_sigtest-la\
	$U/_pptest-la\
	$U/_simple-la\
	$U/_futex-la\
#
# === MODIFIED SECTION: Building the ext4 Filesystem Image ===
#
# This section creates an ext4-formatted disk image `fs.img`
# and copies the user programs into it.
# This requires privileges and standard Linux tools (dd, mkfs.ext4, mount).
#

#
# === MODIFIED SECTION: Building the ext4 Filesystem Image (v2) ===
#
# This version incorporates best-practice parameters from your other Makefile
# to ensure compatibility with the lwext4 library in the kernel.
#

# Define a temporary mount point
MNT_DIR := fs_mnt
# Define image size in Megabytes (feel free to adjust)
IMG_SIZE_MB := 256

fs-rv.img: $(UPROGS_RV) README
	@echo "--- Creating filesystem image (fs.img) ---"
	# Clean up any previous mounts or directories to be safe
	@-sudo umount $(MNT_DIR) 2>/dev/null || true
	@rm -rf $(MNT_DIR)
	# 1. Create a zero-filled image file
	@echo "Creating a $(IMG_SIZE_MB)MB disk image..."
	@dd if=/dev/zero of=fs.img bs=1M count=$(IMG_SIZE_MB)
	# 2. Format the image with an ext4 filesystem using compatible options
	@echo "Formatting with ext4 (disabling metadata_csum for lwext4 compatibility)..."
	@mkfs.ext4 -O ^metadata_csum -F -b 4096 -L rootfs fs.img
	# 3. Create a mount point and mount the image
	@echo "Mounting the image..."
	@mkdir -p $(MNT_DIR)
	@sudo mount fs.img $(MNT_DIR)
	# 4. Copy README and all user programs into the image's root
	@echo "Copying user programs..."
	@sudo cp README $(MNT_DIR)/
	@for prog in $(UPROGS_RV); do \
		sudo cp $$prog $(MNT_DIR)/`basename $$prog | sed 's/^_//' | sed 's/-rv$$//'`; \
	done
	# 5. Unmount the image
	@echo "Unmounting the image..."
	@sudo umount $(MNT_DIR)
	# 6. Clean up the temporary mount point directory
	@rm -rf $(MNT_DIR)
	@echo "--- Filesystem image created successfully ---"


fs-la.img: $(UPROGS_LA) README
	@echo "--- Creating filesystem image (fs.img) ---"
	# Clean up any previous mounts or directories to be safe
	@-sudo umount $(MNT_DIR) 2>/dev/null || true
	@rm -rf $(MNT_DIR)
	# 1. Create a zero-filled image file
	@echo "Creating a $(IMG_SIZE_MB)MB disk image..."
	@dd if=/dev/zero of=fs.img bs=1M count=$(IMG_SIZE_MB)
	# 2. Format the image with an ext4 filesystem using compatible options
	@echo "Formatting with ext4 (disabling metadata_csum for lwext4 compatibility)..."
	@mkfs.ext4 -O ^metadata_csum -F -b 4096 -L rootfs fs.img
	# 3. Create a mount point and mount the image
	@echo "Mounting the image..."
	@mkdir -p $(MNT_DIR)
	@sudo mount fs.img $(MNT_DIR)
	# 4. Copy README and all user programs into the image's root
	@echo "Copying user programs..."
	@sudo cp README $(MNT_DIR)/
	@for prog in $(UPROGS_LA); do \
		sudo cp $$prog $(MNT_DIR)/`basename $$prog | sed 's/^_//' | sed 's/-la$$//'`; \
	done
	# 5. Unmount the image
	@echo "Unmounting the image..."
	@sudo umount $(MNT_DIR)
	# 6. Clean up the temporary mount point directory
	@rm -rf $(MNT_DIR)
	@echo "--- Filesystem image created successfully ---"


# Object .d files are generated next to the sources; include every directory
# under kernel/ and user/ so a header change rebuilds all dependents.
-include kernel/*.d kernel/*/*.d kernel/*/*/*.d user/*.d

# v21.49: -O2 miscompiles the syscall dispatch on LoongArch.  With -O2 the
# LTP statx03 case traps inside syscall() (era resolves to syscall+0x54) with
# an invalid kernel load and the guest dies in kerneltrap; with -O1 the same
# tree runs it (it fails the case, as it always has, but does not panic).
# Later bisection traced the statx03 failure to the sys_statx handler in
# sysfile.c (-O2), so kernel/syscall/syscall.c (dispatch + arg helpers) and
# the sys_statx function itself stay at -O1; the cold syscall files stay -O1
# as well (no score upside).
# Conservative selective lift (icount tuning, 2026-12-22): sysproc.c
# (fork/clone/wait/mmap/munmap/mprotect/futex/ppoll/pselect6/clock_*/
# fstatat), syssig.c (rt_sigaction/rt_sigprocmask/rt_sigreturn), sysvm.c
# and the non-statx part of sysfile.c (read/write/openat/close/fstat/fcntl/
# ioctl/pipe2/execve) are built at the normal -O2 baseline.  sys_statx is
# pinned back to -O1 with __attribute__((optimize("O1"))) in
# kernel/syscall/sysfile.c so the known statx03 miscompile site keeps the
# safe -O1 codegen.
SYSCALL_C = kernel/syscall/sysaio.c kernel/syscall/syscall.c \
            kernel/syscall/sysfile.c kernel/syscall/sysinotify.c \
            kernel/syscall/syskey.c kernel/syscall/sysmq.c \
            kernel/syscall/sysproc.c kernel/syscall/sysptrace.c \
            kernel/syscall/syssem.c kernel/syscall/syssig.c \
            kernel/syscall/sysvm.c kernel/syscall/sysvmsg.c \
            kernel/syscall/sysxattr.c
SYSCALL_O2_C = kernel/syscall/sysproc.c kernel/syscall/syssig.c \
               kernel/syscall/sysvm.c kernel/syscall/sysfile.c
SYSCALL_O1_C = $(filter-out $(SYSCALL_O2_C),$(SYSCALL_C))
$(patsubst %.c,%-rv.o,$(SYSCALL_O1_C)): CFLAGS_RV += -O1 $(A39_CFLAGS)
$(patsubst %.c,%-la.o,$(SYSCALL_O1_C)): CFLAGS_LA += -O1 $(A39_CFLAGS)
$(patsubst %.c,%-rv.o,$(SYSCALL_O2_C)): CFLAGS_RV += -O2 $(A39_CFLAGS)
$(patsubst %.c,%-la.o,$(SYSCALL_O2_C)): CFLAGS_LA += -O2 $(A39_CFLAGS)

# v21.64: -O3 for the memory / network / ramfs / string hot paths, RISC-V only.
# Measured A/B against the -O2 build (kp probe, same guest image, same host):
#   RV  syscall -9.2%, write -16.8%, read -21.9%, fork -21.8%, bw_pipe +29.3%,
#       libc-bench total -18.0%
#   LA  mixed (read +15.5%), so LoongArch stays at -O2.
O3_C = kernel/mm/vm.c kernel/mm/kalloc.c kernel/mm/buddy.c \
       kernel/net/socket.c kernel/fs/ramfs.c kernel/util/string.c \
       kernel/util/futex.c
$(patsubst %.c,%-rv.o,$(O3_C)): CFLAGS_RV += -O3 $(A39_CFLAGS)
# v2280: LA O3 subset (string/socket/ramfs only)
O3_LA = kernel/util/string.c kernel/net/socket.c kernel/fs/ramfs.c
$(patsubst %.c,%-la.o,$(O3_LA)): CFLAGS_LA += -O3 $(A39_CFLAGS)
# A133: keep hand-tuned string.c (LA memset/memmove) out of LTO.
kernel/util/string-la.o: CFLAGS_LA += -fno-lto

# RISC-V object file compilation rules
%-rv.o: %.c
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

%-rv.o: %.S
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

boot/main-rv.o: boot/main.c
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

boot/start-rv.o: boot/rv/start.c
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

boot/rv/entry.o: boot/rv/entry.S
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

# LoongArch object file compilation rules  
%-la.o: %.c
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

%-la.o: %.S
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

boot/main-la.o: boot/main.c
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

boot/la/entry.o: boot/la/entry.S
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

boot/rv/initcode.o: boot/rv/initcode.S $U/initcode-rv
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $<

boot/la/initcode.o: boot/la/initcode.S $U/initcode-la
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

# New initcode object files for sh variant
boot/rv/initcode-sh.o: boot/rv/initcode-sh.S $U/initcode-rv-sh
	$(CC_RV) $(CFLAGS_RV) -c -o $@ $< 

boot/la/initcode-sh.o: boot/la/initcode-sh.S $U/initcode-la-sh
	$(CC_LA) $(CFLAGS_LA) -c -o $@ $<

all: kernel-la kernel-rv

clean: 
	rm -f *.tex *.dvi *.idx *.aux *.log *.ind *.ilg \
	*/*.o */*/*.o */*/*/*.o */*.d */*/*.d */*/*/*.d */*.asm */*.sym \
	*/*-rv.o */*-la.o */*/*-rv.o */*/*-la.o \
	*/*/*/*-rv.o */*/*/*-la.o \
	$U/initcode-rv $U/initcode-la $U/initcode-rv.out $U/initcode-la.out \
	$U/initcode-rv-sh $U/initcode-la-sh $U/initcode-rv-sh.out $U/initcode-la-sh.out \
	 kernel-la\
	kernel-rv.asm kernel-la.asm \
	kernel-rv.sym kernel-la.sym \
	kernel-rv-sh kernel-la-sh kernel-rv-sh.asm kernel-la-sh.asm \
	kernel-rv-sh.sym kernel-la-sh.sym \
	 fs.img mkfs/mkfs .gdbinit \
        $U/usys-rv.S $U/usys-la.S \
	 include/ramdisk_img.h \
	$(UPROGS_RV) $(UPROGS_LA)

# try to generate a unique GDB port
GDBPORT = $(shell expr `id -u` % 5000 + 26000)
# QEMU's gdb stub command line changed in 0.11
QEMUGDB_RV = $(shell if $(QEMU_RV) -help | grep -q '^-gdb'; \
	then echo "-gdb tcp::$(GDBPORT)"; \
	else echo "-s -p $(GDBPORT)"; fi)
QEMUGDB_LA = $(shell if $(QEMU_LA) -help | grep -q '^-gdb'; \
	then echo "-gdb tcp::$(GDBPORT)"; \
	else echo "-s -p $(GDBPORT)"; fi)

ifndef CPUS
CPUS := 1
endif

# RISC-V QEMU options
QEMUOPTS_RV = -machine virt -bios default -kernel kernel-rv -m 1G -smp $(CPUS) -nographic
QEMUOPTS_RV += -drive file=sdcard-rv.img,if=none,format=raw,id=x0
QEMUOPTS_RV += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
QEMUOPTS_RV += -rtc base=utc
QEMUOPTS_RV += -no-reboot

# LoongArch QEMU options
QEMUOPTS_LA = -kernel kernel-la -m 1G -nographic -smp 1
QEMUOPTS_LA += -drive file=sdcard-la.img,if=none,format=raw,id=x0
QEMUOPTS_LA += -device virtio-blk-pci,drive=x0
QEMUOPTS_LA += -no-reboot -device virtio-net-pci,netdev=net0 -netdev user,id=net0
QEMUOPTS_LA += -rtc base=utc

# RISC-V QEMU options for sh variant (using fs.img)
QEMUOPTS_SH_RV = -machine virt -bios default -kernel kernel-rv-sh -m 1G -smp $(CPUS) -nographic
QEMUOPTS_SH_RV += -drive file=fs.img,if=none,format=raw,id=x0
QEMUOPTS_SH_RV += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
QEMUOPTS_SH_RV += -rtc base=utc

# LoongArch QEMU options for sh variant (using fs.img)
QEMUOPTS_SH_LA = -kernel kernel-la-sh -m 1G -nographic -smp 1
QEMUOPTS_SH_LA += -drive file=fs.img,if=none,format=raw,id=x0
QEMUOPTS_SH_LA += -device virtio-blk-pci,drive=x0
QEMUOPTS_SH_LA += -no-reboot -device virtio-net-pci,netdev=net0 -netdev user,id=net0
QEMUOPTS_SH_LA += -rtc base=utc

qemu: kernel-rv sdcard-rv.img
	$(QEMU_RV) $(QEMUOPTS_RV)

qemu-la: kernel-la sdcard-la.img
	$(QEMU_LA) $(QEMUOPTS_LA)

# New qemu targets for sh variant
qemu-sh: kernel-rv-sh fs-rv.img
	$(QEMU_RV) $(QEMUOPTS_SH_RV)

qemu-la-sh: kernel-la-sh fs-la.img
	$(QEMU_LA) $(QEMUOPTS_SH_LA)

.gdbinit: .gdbinit.tmpl-riscv
	sed "s/:1234/:$(GDBPORT)/" < $^ > $@

qemu-gdb: kernel-rv .gdbinit
	@echo "*** Now run 'gdb' in another window." 1>&2
	$(QEMU_RV) $(QEMUOPTS_RV) -S $(QEMUGDB_RV)

qemu-gdb-la: kernel-la .gdbinit
	@echo "*** Now run 'gdb' in another window." 1>&2
	$(QEMU_LA) $(QEMUOPTS_LA) -S $(QEMUGDB_LA)

# === 测评相关目标 ===

# 清理测评产生的镜像文件
clean-test:
	rm -f sdcard-*.img

clean-testlog:
	rm -f os_serial_out_*.txt

# 串口输出写入日志，供 tools/live_monitor.py 实时查看
qemu-la-log: kernel-la sdcard-la.img
	$(QEMU_LA) $(QEMUOPTS_LA) 2>&1 | tee os_serial_out_la.txt

qemu-rv-log: kernel-rv sdcard-rv.img
	$(QEMU_RV) $(QEMUOPTS_RV) 2>&1 | tee os_serial_out_rv.txt

# 手机实时看板：默认自动选择最新的 os_serial_out_*.txt
monitor:
	python3 tools/live_monitor.py --log auto --port 8080

monitor-la:
	python3 tools/live_monitor.py --log os_serial_out_la.txt --port 8080

monitor-rv:
	python3 tools/live_monitor.py --log os_serial_out_rv.txt --port 8080

# 一键测评：先清理残留 img，再构建并运行测评
# 使用方式: make test
# 如需指定架构: make test-rv  或  make test-la
test: clean-test sdcard-rv.img
	docker run --rm \
		-v $(PWD):/coursegrader/submit \
		-v /home/zhangshuoyu/oscomp-testdata:/coursegrader/testdata \
		-v /home/zhangshuoyu/autotest-for-oskernel:/cg \
		-v /home/zhangshuoyu/oscomp-testdata:/mnt/cghook/ \
		zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip

test-la: clean-test kernel-la sdcard-la.img
	docker run --rm \
		-v $(PWD):/coursegrader/submit \
		-v /home/zhangshuoyu/oscomp-testdata:/coursegrader/testdata \
		-v /home/zhangshuoyu/autotest-for-oskernel:/cg \
		-v /home/zhangshuoyu/oscomp-testdata:/mnt/cghook/ \
		zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip

.PHONY: all qemu qemu-la qemu-gdb qemu-gdb-la clean tags qemu-sh qemu-la-sh clean-test test test-la qemu-la-log qemu-rv-log monitor monitor-la monitor-rv
