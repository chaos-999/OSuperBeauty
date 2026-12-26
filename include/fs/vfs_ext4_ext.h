#pragma once

#include "time.h"
#include "fs/vfs/file.h"
#include "fs/vfs/fs.h"
#include "fs/vfs/inode.h"

struct linux_dirent64 {
    uint64 d_ino;
    int64 d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[0];
};

int vfs_ext4_init(void);

// fs operations
int vfs_ext_mount(struct filesystem *fs, uint64_t rwflag, void *data);
int vfs_ext_umount(struct filesystem *fs);
int vfs_ext_remount(const char *path, unsigned long flags);
int vfs_ext_mount_move(struct filesystem *fs, const char *oldpath, const char *newpath);
int vfs_ext_fstat(struct file *f, struct kstat *st);
int vfs_ext_flush(struct filesystem *fs);

extern struct filesystem_op ext4_fs_op;

// file operations
int vfs_ext_openat(struct file *f);
int vfs_ext_fclose(struct file *f);
int vfs_ext_read(struct file *f, int is_user_addr, const uint64 addr, int n);
struct proc;
int vfs_ext_readv_fast(struct file *f, struct proc *rp, struct iovec *iov,
                       int iovcnt, int *served);
int vfs_ext_writev_fast(struct file *f, struct proc *wp, void *iov,
                        int iovcnt, int *served);
int vfs_ext_readat(struct file *f, int is_user_addr, const uint64 addr, int n, int offset);
int vfs_ext_write(struct file *f, int is_user_addr, const uint64 addr, int n);
#define VFS_FAST_MISS (-1234567)
__attribute__((always_inline)) int vfs_ext_read_fast(struct proc *rp, struct file *f, uint64 addr, int n);
__attribute__((always_inline)) int vfs_ext_write_fast(struct proc *wp, struct file *f, uint64 addr, int n);
__attribute__((always_inline)) int vfs_ext_readat_fast(struct file *f, uint64 addr, int n, int offset);
__attribute__((always_inline)) int vfs_ext_writeat_fast(struct file *f, uint64 addr, int n, int offset);
int vfs_ext_writeat(struct file *f, int is_user_addr, const uint64 addr, int n, int offset);
int vfs_ext_fflush(struct file *f);
int vfs_ext_link(const char *oldpath, const char *newpath);
int vfs_ext_rm(const char *path);
int vfs_ext_lstat_ino(const char *path, uint32_t *ino, int *isdir,
                      uint32_t *nlink);
int vfs_ext_rm_keep(const char *path);
int vfs_ext_unlink_file_atomic(const char *path);
int vfs_ext_rm_target_atomic(const char *path);
int vfs_ext_orphan_close(struct file *f);
int vfs_ext_stat(const char *path, struct kstat *st, int nofollow);
/* v21.11: drop every cached path->inode mapping (call on namespace changes). */
void fs_dcache_invalidate(void);
int vfs_ext_stat_resolved(const char *path, struct kstat *st, int nofollow,
                          char *resolved, int outsz);
/* Linux path-walk permission/type check: EACCES when an intermediate
 * directory is not searchable for uid, ENOTDIR when a component is not
 * a directory.  Absolute path required. */
int vfs_search_check(const char *absolute_path, int uid, int gid);
/* Resolve the dirfd of an *at() syscall (EBADF/ENOTDIR/ENOENT rules,
 * absolute paths ignore dirfd). */
int vfs_at_base(int dirfd, const char *path, const char **base);
int vfs_ext_resolve_path(const char *path, char *out, int outsz);
/* Follow the final-component symlink chain; -ELOOP on a loop. */
int vfs_ext_follow_final(const char *path, char *out, int outsz);
int vfs_ext_fstat(struct file *f, struct kstat *st);
int vfs_ext_utimens(const char *path, const struct timespec *ts);
int vfs_ext_futimens(struct file *f, const struct timespec *ts);
int vfs_ext_mkdir(const char *path, uint64_t mode);
int vfs_ext_is_dir(const char *path);
int vfs_ext_dirclose(struct file *f);
int vfs_ext_getdents(struct file *f, struct linux_dirent64 *dirp, int count);
int vfs_ext_statx(struct file *f, struct statx *st);
int64 vfs_ext_lseek(struct file *f, int64 offset, int whence);
int vfs_ext_readlink(const char *path, uint64 ubuf, size_t bufsize);
int vfs_ext_statfs_check(const char *path);
int vfs_ext_frename(const char *oldpath, const char *newpath);
int vfs_ext_ftruncate(struct file *f, uint64 length);
int vfs_ext_fchmod(struct file *f, uint32_t mode);
int vfs_ext_fchown(struct file *f, uint32_t uid, uint32_t gid);

// inode operations
struct inode *vfs_ext_namei(const char *name);
ssize_t vfs_ext_readi(struct inode *self, int user_dst, uint64 addr, uint off, uint n);
void vfs_ext_locki(struct inode *self);
void vfs_ext_unlock_puti(struct inode *self);
extern struct inode_operations ext4_inode_op;
struct inode_operations *get_ext4_inode_op(void);
int vfs_ext_mknod(const char *path, uint32 mode, uint32 dev);

#define NS_to_S(ns) (ns / (1000000000))
#define S_to_NS(s) (s * 1UL * 1000000000)
