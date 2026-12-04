#include "fs/vfs_ext4_blockdev_ext.h"

#include "types.h"
#include "platform.h"
#include "defs.h"
#include "lib/list.h"
#include "lock/lock.h"
#include "fs/vfs/fs.h"
#include "fs/buf.h"
#include "fs/vfs/loopdev.h"
#include "dev/virtio.h"
#include "fs/ext4/ext4.h"
#include "fs/ext4/ext4_blockdev.h"
#include "fs/ext4/ext4_errno.h"
#include "fs/ext4/misc/queue.h"
#include "memlayout.h"
#ifdef VF2
// Binary-embedded ramdisk symbols provided by objcopy in the final link
extern unsigned char _binary_ramdisk_img_start[];
extern unsigned char _binary_ramdisk_img_end[];
#define RD_START _binary_ramdisk_img_start
#define RD_END _binary_ramdisk_img_end
#define RD_LEN ((uint64)(RD_END - RD_START))
#endif

/*
 * Block device table.  Slot 0 is the virtio root disk, slot 1 is /dev/loop0
 * (RAM backed, see fs/vfs/loopdev.c).  lwext4 addresses devices by name, so
 * each mount needs its own ext4_blockdev + iface/ph_bbuf pair.
 */
#define VFS_BD_SLOTS 2
#define VFS_BD_LOOP 1

static int blockdev_lock(struct ext4_blockdev *bdev);
static int blockdev_unlock(struct ext4_blockdev *bdev);
static int blockdev_open(struct ext4_blockdev *bdev);
static int blockdev_read(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt);
static int blockdev_write(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
                          uint32_t blk_cnt);
static int blockdev_close(struct ext4_blockdev *bdev);

static struct ext4_blockdev_iface bifaces[VFS_BD_SLOTS];
static struct vfs_ext4_blockdev bvbdevs[VFS_BD_SLOTS];
static const char *bd_names[VFS_BD_SLOTS] = {DEV_NAME, "loop0"};
static int bd_used[VFS_BD_SLOTS];

struct vfs_ext4_blockdev *vfs_ext4_blockdev_from_bd(struct ext4_blockdev *bdev) {
    if (bdev == NULL) {
        return NULL;
    }
    return container_of(bdev, struct vfs_ext4_blockdev, bd);
}

static int vfs_ext4_bd_slot(struct ext4_blockdev *bdev) {
    for (int i = 0; i < VFS_BD_SLOTS; i++) {
        if (bdev == &bvbdevs[i].bd) return i;
    }
    return -1;
}

static int vfs_ext4_blockdev_init(struct vfs_ext4_blockdev *vbdev, int dev) {
    uint8_t *ph_bbuf = NULL;
    struct ext4_blockdev *bd = NULL;
    struct ext4_blockdev_iface *iface = &bifaces[vbdev - bvbdevs];

    if (vbdev) {
        vbdev->dev = dev;
        vbdev->guard0 = VFS_EXT4_BD_GUARD;
        vbdev->guard1 = VFS_EXT4_BD_GUARD;

        bd = &vbdev->bd;
        memset(bd, 0, sizeof(*bd));
        bd->bdif = iface;
        bd->part_offset = 0;
        if (dev == LOOP_DEVNO) {
            /* lwext4 asserts lg_bsize % ph_bsize == 0; busybox mkfs.ext2 can
             * pick 1 KiB blocks, so the RAM device advertises 512 B sectors. */
            bd->part_size = loopdev_size(0);
            iface->ph_bsize = 512;
        } else {
            // Use the real RAMDisk size on VF2 to avoid OOB accesses and wrong
            // block count reporting. For non-VF2, fallback to large size elsewhere.
            bd->part_size = 4ULL * 1024 * 1024 * 1024;  // 4GB to match sdcard-rv.img size
            iface->ph_bsize = BSIZE;
        }
        ph_bbuf = &vbdev->ph_bbuf[0];

        iface->lock = blockdev_lock;
        iface->unlock = blockdev_unlock;
        iface->open = blockdev_open;
        iface->bread = blockdev_read;
        iface->bwrite = blockdev_write;
        iface->close = blockdev_close;

        iface->ph_bbuf = ph_bbuf;
        iface->ph_bcnt = bd->part_size / (uint64)iface->ph_bsize;
        iface->ph_refctr = 0;  // ensure known initial state

        printf("vfs_ext4_blockdev_init: dev=%d name=%s ph_bsize=%d, ph_bcnt=%ld\n", dev,
               bd_names[vbdev - bvbdevs], iface->ph_bsize, iface->ph_bcnt);
    }
    return EOK;
}

struct vfs_ext4_blockdev *vfs_ext4_blockdev_create(int dev) {
    int slot = (dev == LOOP_DEVNO) ? VFS_BD_LOOP : 0;
    struct vfs_ext4_blockdev *vbdev = &bvbdevs[slot];

    if (bd_used[slot]) {
        /* A previous mount leaked its registration (should not happen once
         * umount unregisters); reset it instead of failing the new mount. */
        ext4_device_unregister(bd_names[slot]);
        bd_used[slot] = 0;
    }

    int r = vfs_ext4_blockdev_init(vbdev, dev);
    if (r != EOK) {
        printf("vfs_ext4_blockdev_init failed: %d\n", r);
        return NULL;
    }
    r = ext4_device_register(&vbdev->bd, bd_names[slot]);
    if (r != EOK) {
        printf("ext4_device_register failed: %d\n", r);
        return NULL;
    }
    bd_used[slot] = 1;
    printf("ext4_device_register ok for '%s'\n", bd_names[slot]);
    return vbdev;
}

int vfs_ext4_blockdev_destroy(struct vfs_ext4_blockdev *vbdev) {
    if (vbdev == NULL) return -EINVAL;
    int slot = vbdev - bvbdevs;
    if (slot >= 0 && slot < VFS_BD_SLOTS && bd_used[slot]) {
        ext4_device_unregister(bd_names[slot]);
        bd_used[slot] = 0;
    }
    return EOK;
}

static int blockdev_lock(struct ext4_blockdev *bdev) { return EOK; }

static int blockdev_unlock(struct ext4_blockdev *bdev) { return EOK; }

static int blockdev_open(struct ext4_blockdev *bdev) {
    // printf("blockdev_open called\n");
    if (bdev && bdev->bdif) {
        bdev->bdif->ph_refctr = 1;  // mark device open
    }
    return EOK;
}

static int blockdev_close(struct ext4_blockdev *bdev) {
    // printf("blockdev_close called\n");
    if (bdev && bdev->bdif) {
        bdev->bdif->ph_refctr = 0;  // mark device closed
    }
    return EOK;
}

static int vfs_ext4_bd_intact(struct ext4_blockdev *bdev, const char *op) {
    static int reported;
    int slot = vfs_ext4_bd_slot(bdev);
    int ok = slot >= 0 && bdev->bdif == &bifaces[slot] &&
             bifaces[slot].ph_bbuf == &bvbdevs[slot].ph_bbuf[0] &&
             bvbdevs[slot].guard0 == VFS_EXT4_BD_GUARD &&
             bvbdevs[slot].guard1 == VFS_EXT4_BD_GUARD;
    if (!ok && !reported) {
        reported = 1;
        printf("EXT4 BD CORRUPT op=%s bd=%p bdif=%p pbbuf=%p g0=%lx g1=%lx\n",
               op, bdev, bdev ? bdev->bdif : 0,
               bdev && bdev->bdif ? bdev->bdif->ph_bbuf : 0,
               bvbdevs[0].guard0, bvbdevs[0].guard1);
    }
    return ok;
}

static int blockdev_read(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt) {
    if (!vfs_ext4_bd_intact(bdev, "read")) return EIO;
    int slot = vfs_ext4_bd_slot(bdev);
    if (slot == VFS_BD_LOOP) {
        uint64 off = blk_id * (uint64)bdev->bdif->ph_bsize;
        uint32 len = (uint32)(blk_cnt * bdev->bdif->ph_bsize);
        return loopdev_kread(0, off, buf, len) < 0 ? EIO : EOK;
    }
#ifdef VF2
    uint64_t offset = blk_id * (uint64)BSIZE;
    uint64_t total = (uint64)blk_cnt * (uint64)BSIZE;
    if (offset + total > (uint64)RD_LEN) {
        return EINVAL;
    }
    memmove(buf, RD_START + offset, total);
    return EOK;
#else
    uint64 buf_ptr = (uint64)buf;
    for (int i = 0; i < blk_cnt; i++) {
        struct buf *b = bread(0, blk_id + i);
#ifdef LA2K1000
        // 若目标缓冲不是内核直映地址，走用户拷贝路径
        if (((buf_ptr & VIRT_DMWIN_MASK) == 0) && myproc() != 0) {
            char *kpage = kalloc();
            if (!kpage) {
                brelse(b);
                return EINVAL;
            }
            memmove(kpage, b->data, BSIZE);
            if (copyout(myproc()->pagetable, buf_ptr, kpage, BSIZE) != 0) {
                kfree(kpage);
                brelse(b);
                return EFAULT;
            }
            kfree(kpage);
        } else {
            memmove((void *)buf_ptr, b->data, BSIZE);
        }
#else
        memmove((void *)buf_ptr, b->data, BSIZE);
#endif
        buf_ptr += BSIZE;
        brelse(b);
    }
    return EOK;
#endif
}

static int blockdev_write(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
                          uint32_t blk_cnt) {
    if (!vfs_ext4_bd_intact(bdev, "write")) return EIO;
    int slot = vfs_ext4_bd_slot(bdev);
    if (slot == VFS_BD_LOOP) {
        uint64 off = blk_id * (uint64)bdev->bdif->ph_bsize;
        uint32 len = (uint32)(blk_cnt * bdev->bdif->ph_bsize);
        return loopdev_kwrite(0, off, buf, len) < 0 ? EIO : EOK;
    }
#ifdef VF2
    uint64_t offset = blk_id * (uint64)BSIZE;
    uint64_t total = (uint64)blk_cnt * (uint64)BSIZE;
    if (offset + total > (uint64)RD_LEN) {
        return EINVAL;
    }
    memmove(RD_START + offset, buf, total);
    return EOK;
#else
    uint64 buf_ptr = (uint64)buf;
    for (int i = 0; i < blk_cnt; i++) {
        struct buf *b = bget(0, blk_id + i);
        memmove(b->data, (void *)buf_ptr, BSIZE);
        bwrite(b);
        buf_ptr += BSIZE;
        brelse(b);
    }
    return EOK;
#endif
}
