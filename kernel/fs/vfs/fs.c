#include "fs/vfs/fs.h"

#include <defs.h>
#include "errno.h"

#include "types.h"
#include "platform.h"
#include "param.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/vfs_ext4_blockdev_ext.h"
#include "defs.h"
#include "fs/vfs/ops.h"
#include "fs/vfs/loopdev.h"

filesystem_t *fs_table[VFS_MAX_FS];
filesystem_op_t *fs_ops_table[VFS_MAX_FS] = {
    NULL,
    NULL,
    &ext4_fs_op,
    NULL,
};

filesystem_t ext4_fs;

struct spinlock fs_table_lock;

/*
 * Mount table.  fs_table[] is keyed by filesystem type and only holds the
 * root filesystem (that is what get_fs_by_type() is used for).  Additional
 * mounts of the same type live in fs_mounts[]; each one keeps its own path,
 * device number and statfs flags.
 */
#define VFS_MAX_MOUNTS 4
static filesystem_t fs_mounts[VFS_MAX_MOUNTS];
static char fs_mount_paths[VFS_MAX_MOUNTS][MAXPATH];
static int fs_mount_live[VFS_MAX_MOUNTS];
static int fs_mount_inited;
volatile int fs_mount_nlive;
volatile int fs_bind_nlive;

/*
 * Directory bind aliases (MS_BIND of a directory).  A bind mount does not
 * create a second superblock; it makes the same subtree visible at another
 * path.  Keep an alias table and rewrite paths in get_absolute_path(), so
 * every syscall sees the source subtree while /proc/mounts still lists the
 * bind target and umount2() can remove it again.
 */
#define VFS_MAX_BINDS 4
static char fs_bind_src[VFS_MAX_BINDS][MAXPATH];
static char fs_bind_dst[VFS_MAX_BINDS][MAXPATH];
static int fs_bind_live[VFS_MAX_BINDS];
static int fs_bind_dev[VFS_MAX_BINDS];
static fs_t fs_bind_type[VFS_MAX_BINDS];
static unsigned long fs_bind_flags[VFS_MAX_BINDS];
static struct spinlock fs_bind_lock;

static void fs_mounts_init(void) {
    if (fs_mount_inited) return;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        fs_mount_live[i] = 0;
        memset(&fs_mounts[i], 0, sizeof(fs_mounts[i]));
        fs_mount_paths[i][0] = 0;
    }
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        fs_bind_live[i] = 0;
        fs_bind_src[i][0] = 0;
        fs_bind_dst[i][0] = 0;
    }
    fs_mount_nlive = 0;
    fs_bind_nlive = 0;
    fs_mount_inited = 1;
}

void init_fs_table(void) {
    initlock(&fs_table_lock, "fs_table_lock");
    initlock(&fs_bind_lock, "fs_bind_lock");
    for (int i = 0; i < VFS_MAX_FS; i++) {
        fs_table[i] = NULL;
    }
    fs_mounts_init();
    printf("init_fs_table finished\n");
}

void fs_init(filesystem_t *fs, int dev, fs_t fs_type, const char *path) {
    acquire(&fs_table_lock);
    fs_table[fs_type] = fs;
    fs->dev = dev;
    fs->type = fs_type;
    fs->path = (char *)path;
    fs->fs_op = fs_ops_table[fs_type];
    fs->mnt_flags = 0;
    release(&fs_table_lock);
    printf("fs_init done\n");
}

/* Allocate a secondary mount slot.  The root fs stays in ext4_fs/fs_table[]. */
filesystem_t *fs_mount_alloc(int dev, fs_t type, const char *path, unsigned long flags) {
    fs_mounts_init();
    filesystem_t *ret = NULL;
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (fs_mount_live[i]) continue;
        int len = 0;
        while (path[len] && len < MAXPATH - 1) len++;
        memmove(fs_mount_paths[i], path, len);
        fs_mount_paths[i][len] = 0;
        /* strip a trailing slash except for the root itself */
        while (len > 1 && fs_mount_paths[i][len - 1] == '/') fs_mount_paths[i][--len] = 0;

        fs_mounts[i].dev = dev;
        fs_mounts[i].type = type;
        fs_mounts[i].fs_op = fs_ops_table[type];
        fs_mounts[i].path = fs_mount_paths[i];
        fs_mounts[i].fs_data = 0;
        fs_mounts[i].mnt_flags = flags;
        fs_mount_live[i] = 1;
        fs_mount_nlive++;
        ret = &fs_mounts[i];
        break;
    }
    release(&fs_table_lock);
    return ret;
}

void fs_mount_free(filesystem_t *fs) {
    fs_mounts_init();
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (fs_mount_live[i] && &fs_mounts[i] == fs) {
            fs_mount_live[i] = 0;
            if (fs_mount_nlive > 0) fs_mount_nlive--;
            fs->path = 0;
            break;
        }
    }
    release(&fs_table_lock);
}

/* MS_MOVE: update the VFS-side path of a live mount.  The lwext4 mount point
 * is renamed by the caller first; this only moves fs->path inside its own
 * fs_mount_paths[] slot so every reader sees the new location. */
int fs_mount_set_path(filesystem_t *fs, const char *newpath) {
    if (fs == NULL || newpath == NULL || newpath[0] != '/') return -EINVAL;
    int len = 0;
    while (newpath[len] && len < MAXPATH - 1) len++;
    if (newpath[len] != 0) return -ENAMETOOLONG;

    fs_mounts_init();
    int ret = -EINVAL;
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (fs_mount_live[i] && &fs_mounts[i] == fs) {
            memmove(fs_mount_paths[i], newpath, len);
            fs_mount_paths[i][len] = 0;
            while (len > 1 && fs_mount_paths[i][len - 1] == '/') fs_mount_paths[i][--len] = 0;
            fs->path = fs_mount_paths[i];
            ret = 0;
            break;
        }
    }
    release(&fs_table_lock);
    return ret;
}

/* Register a directory bind.  `src` and `dst` are absolute, normalized paths
 * like the ones get_absolute_path() produces. */
int fs_bind_add(const char *src, const char *dst, unsigned long flags) {
    if (src == NULL || dst == NULL) return -EINVAL;
    if (src[0] != '/' || dst[0] != '/') return -EINVAL;
    int slen = strlen(src);
    int dlen = strlen(dst);
    if (slen == 0 || dlen == 0) return -EINVAL;
    /* A path bound onto itself is a no-op here (mount06's parent bind). */
    if (!strcmp(src, dst)) return 0;
    /* Refuse recursive aliases; our rewrite has no recursion semantics. */
    if (!strncmp(dst, src, slen) && (dst[slen] == 0 || dst[slen] == '/')) return -EINVAL;
    if (!strncmp(src, dst, dlen) && (src[dlen] == 0 || src[dlen] == '/')) return -EINVAL;

    /* Resolve the source mount before taking the bind lock (lock order is
     * fs_table_lock -> fs_bind_lock, never the reverse). */
    filesystem_t *sfs = get_fs_from_path(src);
    int dev = sfs ? sfs->dev : ROOTDEV;
    fs_t type = sfs ? sfs->type : EXT4;

    fs_mounts_init();
    int ret = -ENOMEM;
    acquire(&fs_bind_lock);
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        if (fs_bind_live[i] && !strcmp(fs_bind_dst[i], dst)) {
            ret = -EBUSY;
            goto out;
        }
    }
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        if (fs_bind_live[i]) continue;
        memmove(fs_bind_src[i], src, slen + 1);
        memmove(fs_bind_dst[i], dst, dlen + 1);
        fs_bind_dev[i] = dev;
        fs_bind_type[i] = type;
        fs_bind_flags[i] = flags & ~(MS_BIND | MS_REC | MS_SILENT);
        fs_bind_live[i] = 1;
        fs_bind_nlive++;
        ret = 0;
        break;
    }
out:
    release(&fs_bind_lock);
    return ret;
}

/* Remove the bind whose target is `dst`; returns 1 when one was removed. */
int fs_bind_remove(const char *dst) {
    if (!dst) return 0;
    fs_mounts_init();
    int removed = 0;
    acquire(&fs_bind_lock);
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        if (fs_bind_live[i] && !strcmp(fs_bind_dst[i], dst)) {
            fs_bind_live[i] = 0;
            if (fs_bind_nlive > 0) fs_bind_nlive--;
            fs_bind_src[i][0] = 0;
            fs_bind_dst[i][0] = 0;
            removed = 1;
            break;
        }
    }
    release(&fs_bind_lock);
    return removed;
}

/* Longest-prefix rewrite of an absolute path through the bind table.
 * Returns 1 and fills `out` when the path is below a live bind target. */
int fs_bind_translate(const char *path, char *out, int n) {
    if (fs_bind_nlive == 0) return 0;
    if (path == NULL || out == NULL || n <= 1 || path[0] != '/') return 0;
    int best = -1, best_len = 0;
    fs_mounts_init();
    acquire(&fs_bind_lock);
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        if (!fs_bind_live[i]) continue;
        const char *dst = fs_bind_dst[i];
        int len = strlen(dst);
        if (len <= best_len) continue;
        if (strncmp(path, dst, len) != 0) continue;
        if (path[len] != 0 && path[len] != '/') continue;
        best = i;
        best_len = len;
    }
    if (best < 0) {
        release(&fs_bind_lock);
        return 0;
    }
    const char *src = fs_bind_src[best];
    const char *suffix = path + best_len;
    int slen = strlen(src);
    if (slen > n - 1) slen = n - 1;
    memmove(out, src, slen);
    int room = n - 1 - slen;
    int xlen = strlen(suffix);
    if (xlen > room) xlen = room;
    memmove(out + slen, suffix, xlen);
    out[slen + xlen] = 0;
    release(&fs_bind_lock);
    return 1;
}

static int fs_bind_count(void) {
    int n = 0;
    acquire(&fs_bind_lock);
    for (int i = 0; i < VFS_MAX_BINDS; i++)
        if (fs_bind_live[i]) n++;
    release(&fs_bind_lock);
    return n;
}

static int fs_bind_info(int idx, const char **path, int *dev, fs_t *type,
                        unsigned long *flags) {
    int n = 0;
    int r = -1;
    acquire(&fs_bind_lock);
    for (int i = 0; i < VFS_MAX_BINDS; i++) {
        if (!fs_bind_live[i]) continue;
        if (n == idx) {
            if (path) *path = fs_bind_dst[i];
            if (dev) *dev = fs_bind_dev[i];
            if (type) *type = fs_bind_type[i];
            if (flags) *flags = fs_bind_flags[i];
            r = 0;
            break;
        }
        n++;
    }
    release(&fs_bind_lock);
    return r;
}

filesystem_t *get_fs_by_type(fs_t type) {
    if (type >= 0 && type < VFS_MAX_FS && fs_table[type]) {
        return fs_table[type];
    }
    return NULL;
}

filesystem_t *get_fs_by_mount_point(const char *mp) {
    fs_mounts_init();
    filesystem_t *found = NULL;
    if (mp == NULL) return NULL;
    if (mp[0] == '/' && mp[1] == 0) {
        return fs_table[EXT4] ? fs_table[EXT4] : &ext4_fs;
    }
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (fs_mount_live[i] && fs_mounts[i].path && !strcmp(fs_mounts[i].path, mp)) {
            found = &fs_mounts[i];
            break;
        }
    }
    release(&fs_table_lock);
    return found;
}

/* Longest matching mount point for an absolute path. */
struct filesystem *get_fs_from_path(const char *path) {
    /* No secondary mounts: every path resolves to the root ext4 filesystem,
     * so skip the path normalization and the table lock entirely. */
    if (fs_mount_nlive == 0)
        return fs_table[EXT4] ? fs_table[EXT4] : &ext4_fs;
    char abs_path[MAXPATH] = {0};
    get_absolute_path(path, "/", abs_path);
    if (abs_path[0] == 0) strcpy(abs_path, "/");

    fs_mounts_init();
    filesystem_t *best = fs_table[EXT4] ? fs_table[EXT4] : &ext4_fs;
    int best_len = 1; /* "/" */
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!fs_mount_live[i] || !fs_mounts[i].path) continue;
        const char *mp = fs_mounts[i].path;
        int len = strlen(mp);
        if (len == 0) continue;
        if (strncmp(abs_path, mp, len) != 0) continue;
        if (abs_path[len] != 0 && abs_path[len] != '/') continue;
        if (len > best_len) {
            best_len = len;
            best = &fs_mounts[i];
        }
    }
    if (best == NULL) best = get_fs_by_mount_point("/");
    release(&fs_table_lock);
    return best;
}

/* Number of live mounts (for /proc/mounts). */
int fs_mount_count(void) {
    fs_mounts_init();
    int n = 1; /* root */
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        if (fs_mount_live[i]) n++;
    release(&fs_table_lock);
    return n + fs_bind_count();
}

/* Copy one mount's (path, dev, type, flags) by index; used for /proc/mounts. */
int fs_mount_info(int idx, const char **path, int *dev, fs_t *type, unsigned long *flags) {
    fs_mounts_init();
    int n = 0;
    int r = -1;
    if (idx == 0) {
        filesystem_t *root = fs_table[EXT4] ? fs_table[EXT4] : &ext4_fs;
        if (path) *path = "/";
        if (dev) *dev = ROOTDEV;
        if (type) *type = EXT4;
        if (flags) *flags = root->mnt_flags;
        return 0;
    }
    idx--;
    acquire(&fs_table_lock);
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!fs_mount_live[i]) continue;
        if (n == idx) {
            if (path) *path = fs_mounts[i].path;
            if (dev) *dev = fs_mounts[i].dev;
            if (type) *type = fs_mounts[i].type;
            if (flags) *flags = fs_mounts[i].mnt_flags;
            r = 0;
            break;
        }
        n++;
    }
    release(&fs_table_lock);
    if (r == 0) return 0;
    /* Bind aliases follow the real mounts so /proc/mounts lists them. */
    return fs_bind_info(idx - n, path, dev, type, flags);
}

static void fs_flags_str(unsigned long flags, char *out, int n) {
    int pos = 0;
    out[0] = 0;
#define APPEND(s)                                                              \
    do {                                                                       \
        const char *__s = (s);                                                 \
        if (pos && pos < n - 1) out[pos++] = ',';                              \
        while (*__s && pos < n - 1) out[pos++] = *__s++;                       \
        out[pos] = 0;                                                          \
    } while (0)
    APPEND(flags & MS_RDONLY ? "ro" : "rw");
    if (flags & MS_NOSUID) APPEND("nosuid");
    if (flags & MS_NODEV) APPEND("nodev");
    if (flags & MS_NOEXEC) APPEND("noexec");
    if (flags & MS_NOATIME) APPEND("noatime");
    if (flags & MS_NODIRATIME) APPEND("nodiratime");
    if (flags & MS_STRICTATIME) APPEND("strictatime");
    APPEND("relatime");
#undef APPEND
}

/* Render the live mount table as /proc/mounts text. */
const char *fs_mounts_text(void) {
    static char buf[(VFS_MAX_MOUNTS + VFS_MAX_BINDS + 2) * (MAXPATH + 64)];
    int pos = 0;
    int n = fs_mount_count();
    buf[0] = 0;
    for (int i = 0; i < n; i++) {
        const char *path = 0;
        int dev = 0;
        fs_t type = EXT4;
        unsigned long flags = 0;
        if (fs_mount_info(i, &path, &dev, &type, &flags) < 0) continue;
        char fl[128];
        fs_flags_str(flags, fl, sizeof(fl));
        const char *devname = "rootfs";
        if (dev == LOOP_DEVNO) devname = "/dev/loop0";
        if (pos + MAXPATH + 64 > (int)sizeof(buf)) break;
        pos += snprintf(buf + pos, sizeof(buf) - pos, "%s %s %s %s 0 0\n", devname,
                        path ? path : "/", type == EXT4 ? "ext4" : "vfat", fl);
    }
    return buf;
}

void filesystem_init(void) {
    fs_init(&ext4_fs, ROOTDEV, EXT4, "/");
    void *fs_sb = NULL;
    fs_mount(&ext4_fs, 0, fs_sb);
    struct file_vnode *cwd = &(myproc()->cwd);
    strcpy(cwd->path, "/");
    cwd->fs = &ext4_fs;
}

int fs_mount(filesystem_t *fs, uint64 rwflag, void *data) {
    if (fs->fs_op && fs->fs_op->mount) {
        int ret = fs->fs_op->mount(fs, rwflag, data);
        printf("fs_mount done: %d\n", ret);
        return ret;
    }
    return -1;
}

int fs_umount(filesystem_t *fs) {
    if (fs->fs_op && fs->fs_op->umount) {
        int ret = fs->fs_op->umount(fs);
        if (ret < 0) return ret;
    }
    return 0;
}
