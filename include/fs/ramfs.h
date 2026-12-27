#pragma once

#include "types.h"
#include "platform.h"
#include "memlayout.h"

struct file;
struct proc;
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


/*
 * Specialized read-only 64-byte resident user-string translation for the
 * "/var/tmp/..." fast paths.  Same semantics as uvm_quick_userptr(pt, va,
 * 64, 0) but inlined: no function call, no generic len/write checks, and a
 * single two-level walk to the 4 KiB leaf PTE table.
 */
struct uvm_str64_cache_entry {
    pagetable_t pt;
    uint64 va;
    pte_t *slot;
    pte_t pte;
    const char *kp;
    uint64 pad[3];
};
extern struct uvm_str64_cache_entry uvm_str64_cache[4];
struct uvm_str64_page_entry {
    pagetable_t pt;
    uint64 va;
    pte_t *slot;
    pte_t pte;
    const char *kp;
};
extern struct uvm_str64_page_entry uvm_str64_last_page;

static inline __attribute__((always_inline)) const char *
uvm_user_str64_quick_slow(pagetable_t pt, uint64 va) {
    if (va > MAXVA - 64) return 0;
    if ((va & (PGSIZE - 1)) > PGSIZE - 64) return 0;
#ifdef RISCV
    if ((va >> 32) == 0 &&
        (uint32)va - 0x7FFFFFC1u < 0x6000003Fu) return 0;
#endif
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    pte_t *leaf;
    struct uvm_pt_cache_entry *e = uvm_pt_cache;
    if (e[0].pg == pt && e[0].base == base)
        leaf = e[0].pt;
    else if (e[1].pg == pt && e[1].base == base)
        leaf = e[1].pt;
    else {
#ifdef RISCV
        pte_t r = pt[PX(2, va)];
        if ((r & PTE_V) == 0 || PTE_FLAGS(r) != PTE_V) return 0;
        pagetable_t l1 = (pagetable_t)PTE2PA(r);
        r = l1[PX(1, va)];
        if ((r & PTE_V) == 0 || PTE_FLAGS(r) != PTE_V) return 0;
        leaf = (pte_t *)PTE2PA(r);
#else
        pte_t r = pt[PX(3, va)];
        if ((r & PTE_V) == 0 || PTE_FLAGS(r) != PTE_V) return 0;
        pagetable_t l2 = (pagetable_t)(PTE2PA(r) | DMWIN_MASK);
        r = l2[PX(2, va)];
        if ((r & PTE_V) == 0 || PTE_FLAGS(r) != PTE_V) return 0;
        pagetable_t l1 = (pagetable_t)(PTE2PA(r) | DMWIN_MASK);
        r = l1[PX(1, va)];
        if ((r & PTE_V) == 0 || PTE_FLAGS(r) != PTE_V) return 0;
        leaf = (pte_t *)(PTE2PA(r) | DMWIN_MASK);
#endif
        if (!leaf) return 0;
        e[1] = e[0];
        e[0].pg = pt;
        e[0].base = base;
        e[0].pt = leaf;
    }
    pte_t lp = leaf[PX(0, va)];
    if ((lp & (PTE_V | PTE_U)) != (PTE_V | PTE_U)) return 0;
    uint64 pa = PTE2PA(lp);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    const char *kp = (const char *)(pa + (va & (PGSIZE - 1)));
    struct uvm_str64_cache_entry *ce =
        &uvm_str64_cache[((va >> 12) ^ ((uint64)pt >> 12)) & 3];
    ce->pt = pt;
    ce->va = va;
    ce->slot = &leaf[PX(0, va)];
    ce->pte = lp;
    ce->kp = kp;
    uint64 pg = va & ~(uint64)(PGSIZE - 1);
    struct uvm_str64_page_entry *pe = &uvm_str64_last_page;
    pe->pt = pt;
    pe->va = pg;
    pe->slot = &leaf[PX(0, pg)];
    pe->pte = lp;
    pe->kp = kp - (va - pg);
    return kp;
}

static inline __attribute__((always_inline)) const char *
uvm_user_str64_quick(pagetable_t pt, uint64 va) {
    uint64 off = va & (uint64)(PGSIZE - 1);
    if (__builtin_expect(off <= PGSIZE - 64, 1)) {
        uint64 pg = va - off;
        struct uvm_str64_page_entry *pe = &uvm_str64_last_page;
        if (pe->pt == pt && pe->va == pg && *pe->slot == pe->pte)
            return pe->kp + off;
    }
    struct uvm_str64_cache_entry *ce =
        &uvm_str64_cache[((va >> 12) ^ ((uint64)pt >> 12)) & 3];
    if (__builtin_expect(ce->pt == pt && ce->va == va &&
                         *ce->slot == ce->pte, 1))
        return ce->kp;
    return uvm_user_str64_quick_slow(pt, va);
}

/* Single resident user byte for AT_EMPTY_PATH ("") checks: same leaf-cache
 * validation as copyin_resident's 1-byte path, without the out-of-line call
 * and generic length branches.  Returns -1 when not resident/invalid so the
 * caller falls through to the slow path exactly as before. */
static inline int uvm_user_byte0_quick(pagetable_t pt, uint64 va) {
    if (va >= MAXVA || uva_shadowed(va, 1)) return -1;
    pte_t *leaf = uvm_2m_pt_cached(pt, va);
    if (!leaf) return -1;
    pte_t lp = leaf[PX(0, va)];
    if ((lp & PTE_V) == 0 || (lp & PTE_U) == 0) return -1;
    uint64 pa = PTE2PA(lp);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return (int)*(const unsigned char *)(pa + (va & (PGSIZE - 1)));
}

extern const volatile uint64 ramfs_var_tmp_magic;
static inline int ramfs_user_prefix_ok(const char *up) {
    uint64 x = *(const uint64 *)up ^ (uint64)ramfs_var_tmp_magic;
    uint64 y = (uint64)(uint8)up[8] ^ (uint64)'/';
    return (x | y) == 0;
}

#define RAMFS_NAMELEN 48
struct ramfs_retired {
    char *data;
    uint64 cap;
    struct ramfs_retired *next;
};
struct ramfs_node {
    char *data; /* NULL: content is all zero up to size */
    struct ramfs_retired *retired;
    int direct_mapped;
    int direct_shared;
    int direct_snap;
    struct ramfs_node *next;
    uint64 size;
    uint64 cap;
    uint64 ino;
    uint64 nhash;   /* 64-bit name fingerprint, avoids strcmp on misses */
    uint64 atime;
    uint64 mtime;
    uint64 ctime;
    uint32 uid;
    uint32 gid;
    uint16 mode;
    uint8 used;
    uint8 isdir;
    uint8 unlinked;
    uint8 pad;
    int refs;
    uint8 nlen;
    uint8 nshift;
    char name[RAMFS_NAMELEN] __attribute__((aligned(8)));
};
static inline int ramfs_close_fast(void *private_data) {
    struct ramfs_node *nd = (struct ramfs_node *)private_data;
    if (!nd || nd->refs != 1 || nd->unlinked || kernel_ie) return 0;
    nd->refs = 0;
    return 1;
}
void ramfs_boot_init(void);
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
int ramfs_read_kernel_page(struct file *f, uint64 dst, int n, uint64 off);
int ramfs_write_file(struct file *f, int is_user, uint64 addr, int n);
int ramfs_writeat_file(struct file *f, int is_user, uint64 addr, int n, uint64 off);
int64 ramfs_lseek_file(struct file *f, int64 off, int whence);
int ramfs_stat_file(struct file *f, struct kstat *st);
int ramfs_statx_file(struct file *f, struct statx *st);
int ramfs_stat_to_user(struct file *f, uint64 addr);
int ramfs_statx_to_user(struct file *f, uint64 addr);
int ramfs_ftruncate_file(struct file *f, uint64 len);
int ramfs_fflush_file(struct file *f);
int ramfs_fchmod_file(struct file *f, uint32_t mode);
int ramfs_fchown_file(struct file *f, uint32_t uid, uint32_t gid);
int ramfs_futimens_file(struct file *f, const struct timespec *ts);
int ramfs_getdents_file(struct file *f, struct linux_dirent64 *dirp, int count);

int ramfs_stat_path(const char *path, struct kstat *st);
int ramfs_stat_prepared(const char *name, int len, uint64 hash,
                        struct kstat *st);
int ramfs_is_dir_path(const char *path);
int ramfs_mkdir_path(const char *path, uint64 mode);
int ramfs_unlink_path(const char *path);
int ramfs_unlink_at(const char *path, int want_dir);
int ramfs_unlink_fast(const char *path, int want_dir);
uint64 ramfs_unlink_user(const char *up, int want_dir);
int ramfs_split_user(const char *up, const char **name, int *len,
                     uint64 *hash);
/* A64/A88: parse a resident /var/tmp path and open/create the ramfs entry,
 * allocating the file descriptor inside.  Returns the fd, a negative errno,
 * or RAMFS_NOTMINE when the name needs the generic parser. */
uint64 ramfs_open_at_user(struct proc *p, const char *up);
int ramfs_lstat_ino_path(const char *path, uint32_t *ino, int *isdir,
                         uint32_t *nlink);
int ramfs_rename_path(const char *oldpath, const char *newpath);
int ramfs_utimens_path(const char *path, const struct timespec *ts);
