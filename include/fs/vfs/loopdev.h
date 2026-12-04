#pragma once

#include "types.h"

/*
 * In-memory loop-style block devices.
 *
 * The contest images are only 4 GB and have ~230 MB free; LTP's mount tests
 * hard-code a 300 MB test device (lib/tst_device.c DEV_SIZE_MB).  Backing the
 * device with a file would need a 300 MB sparse file plus lwext4-on-lwext4
 * reentrancy, so the device is RAM backed with 4 KB pages allocated on the
 * first write (holes read as zero).  mkfs only touches the metadata, so a
 * formatted 320 MB device costs a few MB of RAM.
 *
 * Semantics kept from Linux loop: LOOP_SET_FD/LOOP_CLR_FD/LOOP_SET_STATUS/
 * LOOP_GET_STATUS, BLKGETSIZE64/BLKGETSIZE, read/write at a byte offset,
 * lseek.  Content is not copied out of the backing file: the file LTP
 * preallocates is all zeroes at attach time, so an all-zero RAM device is
 * equivalent for the mkfs+mount tests.
 */
#define LOOP_MAJOR 7
/* fs->dev value selecting the loop block device in VFS_block.c */
#define LOOP_DEVNO 2
#define LOOP_CTL_MAJOR 8
#define LOOP_NDEV 2

#define LOOP_BLKSZ 4096
#define LOOP_SIZE_BYTES (320ULL * 1024 * 1024)
#define LOOP_NAME_MAX 96

void loopdev_init(void);

/* Attach/detach a backing name (LOOP_SET_FD / LOOP_CLR_FD).  Attach keeps the
 * existing page contents when the same name is re-attached, so a device can be
 * mkfs'ed once and mounted repeatedly. */
int loopdev_attach(int idx, const char *backing);
int loopdev_detach(int idx);
int loopdev_attached(int idx);
uint64 loopdev_size(int idx);
const char *loopdev_backing(int idx);

/* Kernel-buffer access (used by the ext4 block device). */
int loopdev_kread(int idx, uint64 off, void *buf, uint32 n);
int loopdev_kwrite(int idx, uint64 off, const void *buf, uint32 n);

/* User-buffer access (used by read()/write() on /dev/loopN). */
int loopdev_uread(int idx, uint64 off, uint64 uaddr, int n);
int loopdev_uwrite(int idx, uint64 off, uint64 uaddr, int n);
