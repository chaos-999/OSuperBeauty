#pragma once

#include "types.h"
#include "fs/ext4/ext4_blockdev.h"

struct vfs_ext4_blockdev {
    int dev;
    struct ext4_blockdev bd;
    uint64 guard0;
    uint8 ph_bbuf[4096];
    uint64 guard1;
};

#define VFS_EXT4_BD_GUARD 0x4558543442443031ULL

#define DEV_NAME "virtio_disk"

struct vfs_ext4_blockdev *vfs_ext4_blockdev_create(int dev);
int vfs_ext4_blockdev_destroy(struct vfs_ext4_blockdev *bdev);
struct vfs_ext4_blockdev *vfs_ext4_blockdev_from_bd(struct ext4_blockdev *bd);
