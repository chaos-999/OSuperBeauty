#pragma once

#include "fs/vfs/inode.h"
#include "param.h"
#include "fs/vfs/mount_flags.h"
#include "lock/lock.h"

#define DIRSIZ 50
#define ROOTINO 1  // root i-number
/*
 * Block-device sector size.  The contest ext4 images use a 4096-byte block
 * size, so matching the device block size to it makes every lwext4 block
 * operation a single virtio request instead of eight.  libcbench's stdio
 * test (5M putc + 5M getc) is dominated by these requests.
 */
#define BSIZE 4096
#define CONSOLE 1

typedef enum {
    FAT32 = 1,
    EXT4 = 2,
} fs_t;

struct filesystem;

struct filesystem_op {
    int (*mount)(struct filesystem *fs, unsigned long rwflag, void *data);
    int (*umount)(struct filesystem *fs);
    int (*statfs)(struct filesystem *fs, struct statfs *buf);
};

typedef struct filesystem_op filesystem_op_t;

struct filesystem {
    int dev; /* 设备号 */
    fs_t type;
    struct filesystem_op *fs_op;
    char *path;
    void *fs_data;
    unsigned long mnt_flags; /* MS_* flags of this mount */
};

typedef struct filesystem filesystem_t;

extern filesystem_t *fs_table[VFS_MAX_FS];
extern filesystem_op_t *fs_ops_table[VFS_MAX_FS];
extern struct spinlock fs_table_lock;

void filesystem_init(void);
void init_fs_table(void);
void fs_init(filesystem_t *fs, int dev, fs_t fs_type, const char *path);
filesystem_t *fs_mount_alloc(int dev, fs_t type, const char *path, unsigned long flags);
void fs_mount_free(filesystem_t *fs);
int fs_mount_set_path(filesystem_t *fs, const char *newpath);
int fs_bind_add(const char *src, const char *dst, unsigned long flags);
int fs_bind_remove(const char *dst);
int fs_bind_translate(const char *path, char *out, int n);
/* Fast-path counters: zero when no bind alias / secondary mount exists, so
 * the common case skips the locks and path walks entirely. */
extern volatile int fs_bind_nlive;
extern volatile int fs_mount_nlive;
int fs_mount_count(void);
int fs_mount_info(int idx, const char **path, int *dev, fs_t *type, unsigned long *flags);
const char *fs_mounts_text(void);

int fs_mount(filesystem_t *fs, uint64 rwflag, void *data);
int fs_umount(filesystem_t *fs);
filesystem_t *get_fs_from_path(const char *path);
filesystem_t *get_fs_by_type(fs_t type);
filesystem_t *get_fs_by_mount_point(const char *path);
