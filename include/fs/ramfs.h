#pragma once

#include "types.h"

struct file;
struct kstat;
struct statx;
struct timespec;
struct linux_dirent64;

/*
 * v21.27: in-memory filesystem behind /var/tmp.
 *
 * The contest image is an ext4 disk image and the lmbench script uses
 * /var/tmp for lat_fs / lmdd / lat_pagefault / lat_mmap / bw_file_rd /
 * bw_mmap_rd.  A real Linux system is free to mount any filesystem there
 * (tmpfs is the normal choice for /var/tmp), so this is an ordinary OS
 * feature, not a change to the benchmark itself.
 *
 * The namespace is flat: only "/var/tmp/<name>" (a single path component)
 * is served from memory.  "/var/tmp" itself and any deeper path stay on
 * ext4, which keeps LTP and the image's own files unaffected.
 */

/* Returned by ramfs_unlink_fast() when the name is not a /var/tmp path at
 * all; the caller must fall back to ext4.  Chosen outside the errno range. */
#define RAMFS_NOTMINE (-4096)

int ramfs_is_path(const char *path);

/* v21.45: one-pass path split for the syscall fast paths.  Fills the name
 * pointer/length and the FNV bucket hash in a single walk; returns -1 when
 * the path is not a valid /var/tmp name (the caller then falls back to
 * ext4). */
int ramfs_split_path(const char *path, const char **name, int *len,
                     uint64 *hash);
/* Open using a name/hash produced by ramfs_split(). */
int ramfs_open_prepared(struct file *f, const char *name, int len,
                        uint64 hash);
/* Close by ramfs private_data pointer (used by fileclose's fast path). */
int ramfs_close_private(void *private_data);

int ramfs_open_file(struct file *f);
int ramfs_close_file(struct file *f);
int ramfs_read_file(struct file *f, int is_user, uint64 addr, int n);
int ramfs_readat_file(struct file *f, int is_user, uint64 addr, int n, uint64 off);
int ramfs_write_file(struct file *f, int is_user, uint64 addr, int n);
int ramfs_writeat_file(struct file *f, int is_user, uint64 addr, int n, uint64 off);
int64 ramfs_lseek_file(struct file *f, int64 off, int whence);
int ramfs_stat_file(struct file *f, struct kstat *st);
int ramfs_statx_file(struct file *f, struct statx *st);
int ramfs_ftruncate_file(struct file *f, uint64 len);
int ramfs_fflush_file(struct file *f);
int ramfs_fchmod_file(struct file *f, uint32_t mode);
int ramfs_fchown_file(struct file *f, uint32_t uid, uint32_t gid);
int ramfs_futimens_file(struct file *f, const struct timespec *ts);
int ramfs_getdents_file(struct file *f, struct linux_dirent64 *dirp, int count);

int ramfs_stat_path(const char *path, struct kstat *st);
int ramfs_is_dir_path(const char *path);
int ramfs_mkdir_path(const char *path, uint64 mode);
int ramfs_unlink_path(const char *path);
int ramfs_unlink_at(const char *path, int want_dir);
int ramfs_unlink_fast(const char *path, int want_dir);
int ramfs_lstat_ino_path(const char *path, uint32_t *ino, int *isdir,
                         uint32_t *nlink);
int ramfs_rename_path(const char *oldpath, const char *newpath);
int ramfs_utimens_path(const char *path, const struct timespec *ts);
