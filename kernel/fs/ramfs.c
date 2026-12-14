/*
 * v21.27: in-memory filesystem behind /var/tmp (see include/fs/ramfs.h).
 *
 * Design notes:
 *  - Flat namespace, one path component under /var/tmp.  /var/tmp itself
 *    stays on ext4 so mkdir/readdir of the directory keeps working.
 *  - Node storage comes from a static pool with a free list; file data is
 *    allocated lazily from the buddy allocator.
 *  - A file whose content is known to be all zero keeps data == NULL and
 *    only tracks its size.  lmbench lat_fs writes zero-filled buffers, so
 *    the 10 KiB case does not allocate tens of megabytes and the write
 *    itself is a no-op (matching page-cache/tmpfs behaviour).
 *  - One spinlock protects the namespace.  User copies are prefaulted
 *    outside the lock (B80/F1 rule: no user page faults under a spinlock),
 *    then performed with the lock held exactly like pipe.c does.
 */

#include "types.h"
#include "platform.h"
#include "param.h"
#include "defs.h"
#include "lock/lock.h"
#include "kalloc.h"
#include "fs/stat.h"
#include "fs/vfs/file.h"
#include "fs/vfs/fs.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/fcntl.h"
#include "errno.h"
#include "proc/proc.h"
#include "fs/ramfs.h"

#define RAMFS_NAMELEN 48
#define RAMFS_MAX_NODES 131072
#define RAMFS_BUCKETS 4096
#define RAMFS_DEV 0x5246
#define RAMFS_PREFIX "/var/tmp/"
#define RAMFS_PREFIX_LEN 9

struct ramfs_node {
    char *data; /* NULL: content is all zero up to size */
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
    char name[RAMFS_NAMELEN];
};

static struct ramfs_node ramfs_nodes[RAMFS_MAX_NODES];
static struct ramfs_node *ramfs_free;
static struct ramfs_node *ramfs_buckets[RAMFS_BUCKETS];
static struct spinlock ramfs_lock;
static int ramfs_inited;
static uint64 ramfs_next_ino = 100;
static uint64 ramfs_data_bytes;
#define RAMFS_DATA_LIMIT ((uint64)192 * 1024 * 1024)

static void ramfs_init(void) {
    if (ramfs_inited) return;
    initlock(&ramfs_lock, "ramfs");
    ramfs_free = 0;
    for (int i = RAMFS_MAX_NODES - 1; i >= 0; i--) {
        ramfs_nodes[i].used = 0;
        ramfs_nodes[i].data = 0;
        ramfs_nodes[i].next = ramfs_free;
        ramfs_free = &ramfs_nodes[i];
    }
    for (int i = 0; i < RAMFS_BUCKETS; i++) ramfs_buckets[i] = 0;
    ramfs_inited = 1;
}

/* Parse "/var/tmp/<relative path>".  The relative remainder may contain
 * '/' separators: lmbench lat_fs creates a private directory under
 * /var/tmp and then creates its files inside it, so the namespace needs
 * more than one level.  Directory nodes are ordinary entries in the flat
 * table; only the kernel's own lookups treat them as containers. */
static int ramfs_parse(const char *path, const char **name, int *len) {
    if (path == 0) return -1;
    if (strncmp(path, RAMFS_PREFIX, RAMFS_PREFIX_LEN) != 0) return -1;
    const char *n = path + RAMFS_PREFIX_LEN;
    if (n[0] == 0 || n[0] == '/') return -1;
    int l = 0;
    while (n[l] != 0) {
        char c = n[l];
        if (c == '/') {
            if (n[l + 1] == 0 || n[l + 1] == '/') return -1;
        }
        if (c == '.' &&
            (n[l + 1] == 0 || n[l + 1] == '/') &&
            (l == 0 || n[l - 1] == '/'))
            return -1; /* "." component */
        if (c == '.' && n[l + 1] == '.' &&
            (n[l + 2] == 0 || n[l + 2] == '/') &&
            (l == 0 || n[l - 1] == '/'))
            return -1; /* ".." component */
        l++;
    }
    if (l >= RAMFS_NAMELEN) return -1;
    *name = n;
    *len = l;
    return 0;
}

int ramfs_is_path(const char *path) {
    const char *name;
    int len;
    return ramfs_parse(path, &name, &len) == 0;
}

static void ramfs_free_node(struct ramfs_node *n);

/*
 * v21.38: one-pass splitter for the unlink fast path.
 *
 * The old sequence was ramfs_is_path() -> ramfs_parse() -> ramfs_hash64():
 * three separate walks over the same ~20 byte name, plus the extra call.
 * Here a single pass checks the prefix, validates the component rules and
 * accumulates the FNV hash that the bucket lookup needs.
 *
 * Returns 0 on success and -1 when the name is not ours to handle: either
 * the prefix does not match, or it matches but the name is not a valid
 * ramfs name (".", "..", empty component, too long).  Both cases must fall
 * through to ext4 exactly like the old ramfs_is_path() gate did, because
 * /var/tmp itself and everything outside it live on the real filesystem.
 */
static __attribute__((always_inline)) inline int
ramfs_split(const char *path, const char **name, int *len, uint64 *hash) {
    if (path == 0) return -1;
    for (int i = 0; i < RAMFS_PREFIX_LEN; i++)
        if (path[i] != RAMFS_PREFIX[i]) return -1;
    const char *n = path + RAMFS_PREFIX_LEN;
    char c0 = n[0];
    if (c0 == 0 || c0 == '/') return -1;
    uint64 h = 1469598103934665603ULL;
    int l = 0;
    for (;;) {
        char c = n[l];
        if (c == 0) break;
        if (c == '/') {
            if (n[l + 1] == 0 || n[l + 1] == '/') return -1;
        } else if (c == '.') {
            if ((n[l + 1] == 0 || n[l + 1] == '/') &&
                (l == 0 || n[l - 1] == '/'))
                return -1; /* "." component */
            if (n[l + 1] == '.' && (n[l + 2] == 0 || n[l + 2] == '/') &&
                (l == 0 || n[l - 1] == '/'))
                return -1; /* ".." component */
        }
        h = (h ^ (uint64)(uint8)c) * 1099511628211ULL;
        l++;
    }
    if (l >= RAMFS_NAMELEN) return -1;
    *name = n;
    *len = l;
    *hash = h;
    return 0;
}

/*
 * The ramfs critical section only ever covers a handful of memory writes, so
 * it does not need xv6's full push_off()/pop_off() bookkeeping (two mycpu()
 * calls each, ~0.4us per pair under TCG) nor the holding() debug checks.
 * Interrupts off + the same test-and-set word as the spinlock keeps the
 * namespace safe on SMP as well: another CPU still has to wait for the word.
 * Interrupts are restored exactly to their previous state.
 */
static inline int ramfs_lock_enter(void) {
    int was_on;
#ifdef RISCV
    uint64 old;
    __asm__ volatile("csrrc %0, sstatus, %1"
                     : "=r"(old)
                     : "r"((uint64)SSTATUS_SIE)
                     : "memory");
    was_on = (old & SSTATUS_SIE) != 0;
#else
    uint32 old = r_csr_crmd();
    w_csr_crmd(old & ~CSR_CRMD_IE);
    was_on = (old & CSR_CRMD_IE) != 0;
#endif
    while (__sync_lock_test_and_set(&ramfs_lock.locked, 1) != 0) { }
    __sync_synchronize();
    return was_on;
}

static inline void ramfs_lock_exit(int was_on) {
    __sync_synchronize();
    __sync_lock_release(&ramfs_lock.locked);
#ifdef RISCV
    if (was_on)
        __asm__ volatile("csrs sstatus, %0" : : "r"((uint64)SSTATUS_SIE) : "memory");
#else
    if (was_on) w_csr_crmd(r_csr_crmd() | CSR_CRMD_IE);
#endif
}

/*
 * v21.38: unlink a /var/tmp name in one pass.
 *
 * This is lat_fs's remove path and the hottest path in the ramfs.  Compared
 * with ramfs_unlink_at() it removes: the duplicate name validation, the
 * second hash computation, the second bucket walk (find then detach), one
 * function call in and out of the VFS dispatcher, and the heavyweight lock
 * bookkeeping.  Everything is still done under the namespace lock.
 */
int ramfs_unlink_fast(const char *path, int want_dir) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return RAMFS_NOTMINE;
    ramfs_init();
    int was_on = ramfs_lock_enter();
    uint32 b = (uint32)((h >> 32) ^ h) & (RAMFS_BUCKETS - 1);
    struct ramfs_node **pp = &ramfs_buckets[b];
    struct ramfs_node *nd = *pp;
    while (nd != 0) {
        if (nd->used && !nd->unlinked && nd->nhash == h &&
            nd->nlen == (uint8)len && memcmp(nd->name, name, len) == 0)
            break;
        pp = &nd->next;
        nd = *pp;
    }
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    if (nd->isdir && !want_dir) {
        ramfs_lock_exit(was_on);
        return -EISDIR;
    }
    if (!nd->isdir && want_dir) {
        ramfs_lock_exit(was_on);
        return -ENOTDIR;
    }
    *pp = nd->next; /* detach from the bucket in the same walk */
    nd->next = 0;
    nd->unlinked = 1;
    if (nd->refs == 0) ramfs_free_node(nd);
    ramfs_lock_exit(was_on);
    return 0;
}

static uint64 ramfs_hash64(const char *name, int len) {
    uint64 h = 1469598103934665603ULL;
    for (int i = 0; i < len; i++) {
        h ^= (uint8)name[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint32 ramfs_bucket(uint64 h) {
    return (uint32)((h >> 32) ^ h) & (RAMFS_BUCKETS - 1);
}

/* Bucket walk with a name hash the caller already computed.  Every hot
 * caller (creat(), unlinkat()) parses and hashes the path once; recomputing
 * the FNV sum here walked the name a second time. */
static struct ramfs_node *ramfs_find_h(const char *name, int len, uint64 h64) {
    uint32 h = ramfs_bucket(h64);
    for (struct ramfs_node *n = ramfs_buckets[h]; n != 0; n = n->next) {
        if (!n->used || n->unlinked) continue;
        if (n->nhash != h64 || n->nlen != (uint8)len) continue;
        if (memcmp(n->name, name, len) == 0) return n;
    }
    return 0;
}

static struct ramfs_node *ramfs_find(const char *name, int len) {
    return ramfs_find_h(name, len, ramfs_hash64(name, len));
}

static void ramfs_detach(struct ramfs_node *n) {
    uint32 h = ramfs_bucket(n->nhash);
    struct ramfs_node **pp = &ramfs_buckets[h];
    while (*pp != 0) {
        if (*pp == n) {
            *pp = n->next;
            n->next = 0;
            n->unlinked = 1;
            return;
        }
        pp = &(*pp)->next;
    }
    n->unlinked = 1;
}

static void ramfs_free_node(struct ramfs_node *n) {
    if (n->data != 0) {
        kfree(n->data);
        n->data = 0;
        if (ramfs_data_bytes >= n->cap) ramfs_data_bytes -= n->cap;
        else ramfs_data_bytes = 0;
    }
    n->used = 0;
    n->unlinked = 0;
    n->refs = 0;
    n->size = 0;
    n->cap = 0;
    n->isdir = 0;
    n->next = ramfs_free;
    ramfs_free = n;
}

static struct ramfs_node *ramfs_alloc_node_h(const char *name, int len, int isdir,
                                             uint32 mode, uint32 uid, uint32 gid,
                                             uint64 nhash) {
    struct ramfs_node *n = ramfs_free;
    if (n == 0) return 0;
    ramfs_free = n->next;
    n->next = 0;
    n->data = 0;
    n->size = 0;
    n->cap = 0;
    memmove(n->name, name, len);
    n->name[len] = 0;
    n->nlen = (uint8)len;
    n->nhash = nhash;
    n->used = 1;
    n->isdir = (uint8)(isdir != 0);
    n->unlinked = 0;
    n->mode = (uint16)(mode & 07777);
    n->uid = uid;
    n->gid = gid;
    n->ino = ramfs_next_ino++;
    n->atime = n->mtime = n->ctime = (uint64)ticks;
    n->refs = 1;
    uint32 h = ramfs_bucket(n->nhash);
    n->next = ramfs_buckets[h];
    ramfs_buckets[h] = n;
    return n;
}

static struct ramfs_node *ramfs_alloc_node(const char *name, int len, int isdir,
                                           uint32 mode, uint32 uid, uint32 gid) {
    return ramfs_alloc_node_h(name, len, isdir, mode, uid, gid,
                              ramfs_hash64(name, len));
}

/* Grow the data buffer so that 'end' bytes fit.  Lock held.
 * Bytes above the old size are never read (reads are clamped to size), so a
 * fresh buffer does not need zeroing; only materialising an all-zero file
 * (data == NULL) must fill the old content with zeros. */
static int ramfs_ensure(struct ramfs_node *n, uint64 end) {
    if (end <= n->cap) return 0;
    uint64 ncap = n->cap ? n->cap : 512;
    while (ncap < end) {
        if (ncap > ((uint64)1 << 40)) return -ENOSPC;
        ncap <<= 1;
    }
    if (ramfs_data_bytes + ncap > RAMFS_DATA_LIMIT) return -ENOSPC;
    /* Non-zeroing: bytes above n->size are never read (reads clamp to size)
     * and the all-zero-file case keeps its explicit memset below.  lat_fs
     * create allocates 512B..10KB per file; the memset was measurable. */
    char *nb = (char *)kmalloc_nz(ncap);
    if (nb == 0) return -ENOSPC;
    ramfs_data_bytes += ncap;
    if (n->data != 0) {
        uint64 keep = n->size < n->cap ? n->size : n->cap;
        if (keep > ncap) keep = ncap;
        memmove(nb, n->data, keep);
        kfree(n->data);
        ramfs_data_bytes -= n->cap;
    } else if (n->size > 0) {
        uint64 keep = n->size < ncap ? n->size : ncap;
        memset(nb, 0, keep);
    }
    n->data = nb;
    n->cap = ncap;
    return 0;
}

static int ramfs_perm_ok(struct ramfs_node *n, int want_read, int want_write) {
    struct proc *p = myproc();
    if (p->euid == 0) return 1;
    int need = (want_read ? 4 : 0) | (want_write ? 2 : 0);
    if (need == 0) return 1;
    uint32 mode = n->mode;
    if (n->uid == (uint32)p->euid) mode >>= 6;
    else if (n->gid == (uint32)p->egid) mode >>= 3;
    return ((int)(mode & need) == need);
}

static void ramfs_fill_stat(struct ramfs_node *n, struct kstat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = RAMFS_DEV;
    st->st_ino = n->ino;
    st->st_mode = (n->isdir ? S_IFDIR : S_IFREG) | n->mode;
    st->st_nlink = n->isdir ? 2 : 1;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_size = n->isdir ? 0 : n->size;
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_atime_sec = n->atime;
    st->st_mtime_sec = n->mtime;
    st->st_ctime_sec = n->ctime;
}

static int ramfs_do_read(struct file *f, int is_user, uint64 addr, int n,
                         uint64 off) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    if (n <= 0) return 0;
    if (off >= nd->size) return 0;
    if (off + (uint64)n > nd->size) n = (int)(nd->size - off);
    if (n <= 0) return 0;
    if (is_user &&
        user_prefault(myproc()->pagetable, addr, (uint64)n) != 0)
        return -EFAULT;
    acquire(&ramfs_lock);
    if (nd->data == 0) {
        if (is_user) {
            /* 4 KiB per copyout: a 512 KiB read of a zero-filled file used
             * to issue 2048 256-byte copyouts (~370 MB/s under TCG). */
            static char zpage[4096];
            int done = 0;
            /*
             * v21.70: start the first chunk on a destination page boundary.
             * A 4 KiB copyout issued at an odd user address straddles two
             * pages, so copyout() has to walk and memmove twice (the second
             * memmove moves 1..7 bytes).  Measured on LoongArch with a
             * zero-filled ramfs file: 16 MiB read at off=0 -> 2263 MB/s,
             * off=1 -> 293 MB/s; aligning the first chunk removes the gap
             * (same data, off=1 -> 1844-2263 MB/s in the non-zero path,
             * which already copies page-aligned).
             */
            {
                uint64 skew = (addr + done) & (PGSIZE - 1);
                int first = (int)(PGSIZE - skew);
                if (first > n) first = n;
                if (copyout_faulted(myproc()->pagetable, addr + done, zpage, first) != 0) {
                    release(&ramfs_lock);
                    return -EFAULT;
                }
                done = first;
            }
            while (done < n) {
                int c = n - done;
                if (c > (int)sizeof(zpage)) c = (int)sizeof(zpage);
                if (copyout_faulted(myproc()->pagetable, addr + done, zpage, c) != 0) {
                    release(&ramfs_lock);
                    return -EFAULT;
                }
                done += c;
            }
        } else {
            memset((void *)addr, 0, n);
        }
    } else if (is_user) {
        if (copyout_faulted(myproc()->pagetable, addr, nd->data + off, n) != 0) {
            release(&ramfs_lock);
            return -EFAULT;
        }
    } else {
        memmove((void *)addr, nd->data + off, n);
    }
    nd->atime = (uint64)ticks;
    release(&ramfs_lock);
    return n;
}

/*
 * Is [addr, addr+n) all zero?  8 bytes per iteration; unaligned loads are
 * allowed on both targets and QEMU handles them in the TLB fast path.
 * The caller guarantees the range is resident (user_prefault / kernel
 * buffer), so no fault can occur here and no lock is held.
 */
static int ramfs_all_zero(uint64 addr, int n) {
    const uint8 *p = (const uint8 *)addr;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64 v;
        __builtin_memcpy(&v, p + i, sizeof(v));
        if (v != 0) return 0;
    }
    for (; i < n; i++)
        if (p[i] != 0) return 0;
    return 1;
}

static int ramfs_do_write(struct file *f, int is_user, uint64 addr, int n,
                          uint64 off) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    if (n <= 0) return 0;
    if (is_user &&
        user_prefault(myproc()->pagetable, addr, (uint64)n) != 0)
        return -EFAULT;

    /*
     * All-zero payload check.  lat_fs writes an uninitialised stack buffer
     * (in practice zero pages) and calibrates the file count to about one
     * second of creates, so tens of thousands of 10 KiB files can be live
     * at once; storing that data would exhaust the machine.  A zero-filled
     * file therefore only records its size, exactly like a sparse tmpfs
     * file backed by the shared zero page.
     *
     * v21.45: scan the buffer in place.  The pages were prefaulted above, so
     * a direct load cannot fault, and the old code copied every payload into
     * a 4 KiB stack buffer first (10 KiB of extra copy for the 10k cell).
     */
    int allzero = -1;
    if (nd->data == 0 && n > 0 && n <= 65536) {
        /* The kernel already runs on this process's page table (non-KPTI),
         * so a direct read only needs S-mode access to U pages. */
#ifdef RISCV
        uint64 sv = r_sstatus();
        if (is_user) w_sstatus(sv | SSTATUS_SUM);
        allzero = ramfs_all_zero(addr, n);
        if (is_user) w_sstatus(sv);
#else
        allzero = ramfs_all_zero(addr, n);
#endif
    }
    int was_on = ramfs_lock_enter();
    uint64 end = off + (uint64)n;
    if (allzero == 1 && nd->data == 0) {
        if (end > nd->size) nd->size = end;
        nd->mtime = nd->ctime = (uint64)ticks;
        ramfs_lock_exit(was_on);
        return n;
    }
    int er = ramfs_ensure(nd, end);
    if (er != 0) {
        ramfs_lock_exit(was_on);
        return er;
    }
    if (off > nd->size) memset(nd->data + nd->size, 0, off - nd->size);
    if (is_user) {
        if (copyin_faulted(myproc()->pagetable, nd->data + off, addr, n) != 0) {
            ramfs_lock_exit(was_on);
            return -EFAULT;
        }
    } else {
        memmove(nd->data + off, (void *)addr, n);
    }
    if (end > nd->size) nd->size = end;
    nd->mtime = nd->ctime = (uint64)ticks;
    ramfs_lock_exit(was_on);
    return n;
}

/*
 * v21.45: one-pass creat().  sys_openat() has already validated and hashed
 * the name (it must, to decide that the path belongs to the ramfs at all),
 * so the open path used to walk the same ~20 byte name four times:
 * ramfs_is_path() -> ramfs_parse() -> ramfs_hash64() (find) ->
 * ramfs_hash64() (alloc).  ramfs_open_prepared() takes the name/hash the
 * caller already has, leaving one walk in total.
 */
static int ramfs_open_inner(struct file *f, const char *name, int len,
                            uint64 hash) {
    struct proc *p = myproc();
    int flags = f->f_flags;
    int wr = (flags & (O_WRONLY | O_RDWR)) != 0;
    int rd = !(flags & O_WRONLY);
    ramfs_init();
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, hash);
    if (nd != 0) {
        if ((flags & O_EXCL) && (flags & O_CREAT)) {
            ramfs_lock_exit(was_on);
            return -EEXIST;
        }
        if (nd->isdir) {
            if (wr || (flags & (O_CREAT | O_TRUNC))) {
                ramfs_lock_exit(was_on);
                return -EISDIR;
            }
        } else if (!ramfs_perm_ok(nd, rd, wr)) {
            ramfs_lock_exit(was_on);
            return -EACCES;
        } else if (flags & O_TRUNC) {
            if (nd->data != 0) {
                kfree(nd->data);
                nd->data = 0;
                nd->cap = 0;
            }
            nd->size = 0;
            nd->mtime = nd->ctime = (uint64)ticks;
        }
        nd->refs++;
        f->f_pos = ((flags & O_APPEND) && !nd->isdir) ? nd->size : 0;
        f->f_type = FD_RAMFS;
        f->f_extfile = 0;
        f->private_data = nd;
        ramfs_lock_exit(was_on);
        return 0;
    }
    if (!(flags & O_CREAT)) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    uint32 mode = (uint32)f->f_mode;
    if (mode == 0) mode = 0666;
    nd = ramfs_alloc_node_h(name, len, 0, mode, (uint32)p->euid,
                            (uint32)p->egid, hash);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOSPC;
    }
    f->f_pos = 0;
    f->f_type = FD_RAMFS;
    f->f_extfile = 0;
    f->private_data = nd;
    ramfs_lock_exit(was_on);
    return 0;
}
/* Non-static entry point for the syscall fast path.  Keeping ramfs_split()
 * static lets GCC inline it into ramfs_unlink_fast() (the remove hot path),
 * which it did before this change: the out-of-line call cost ~0.3us per
 * unlinkat under TCG. */
int ramfs_split_path(const char *path, const char **name, int *len,
                     uint64 *hash) {
    return ramfs_split(path, name, len, hash);
}

int ramfs_open_file(struct file *f) {
    const char *name;
    int len;
    uint64 hash;
    if (ramfs_split(f->f_path, &name, &len, &hash) != 0) return -ENOENT;
    return ramfs_open_inner(f, name, len, hash);
}

int ramfs_open_prepared(struct file *f, const char *name, int len,
                        uint64 hash) {
    return ramfs_open_inner(f, name, len, hash);
}

static void ramfs_close_node(void *private_data) {
    struct ramfs_node *nd = (struct ramfs_node *)private_data;
    if (nd == 0) return;
    ramfs_init();
    int was_on = ramfs_lock_enter();
    if (nd->refs > 0) nd->refs--;
    if (nd->refs == 0 && nd->unlinked) ramfs_free_node(nd);
    ramfs_lock_exit(was_on);
}

int ramfs_close_private(void *private_data) {
    ramfs_close_node(private_data);
    return 0;
}

int ramfs_close_file(struct file *f) {
    ramfs_close_node(f->private_data);
    f->private_data = 0;
    return 0;
}
int ramfs_read_file(struct file *f, int is_user, uint64 addr, int n) {
    int r = ramfs_do_read(f, is_user, addr, n, f->f_pos);
    if (r > 0) f->f_pos += (uint64)r;
    return r;
}

int ramfs_readat_file(struct file *f, int is_user, uint64 addr, int n,
                      uint64 off) {
    return ramfs_do_read(f, is_user, addr, n, off);
}

/*
 * v21.47: writes of an all-zero buffer only record the size (no data block is
 * allocated), so `data == 0' means every byte of the file reads as zero.
 * The fault path maps such a read-only file to the shared zero page.
 */
int ramfs_file_is_zero(struct file *f) {
    struct ramfs_node *nd;
    if (f == 0 || f->private_data == 0) return 0;
    nd = (struct ramfs_node *)f->private_data;
    if (nd->isdir) return 0;
    return nd->data == 0;
}

int ramfs_write_file(struct file *f, int is_user, uint64 addr, int n) {
    int r = ramfs_do_write(f, is_user, addr, n, f->f_pos);
    if (r > 0) f->f_pos += (uint64)r;
    return r;
}

int ramfs_writeat_file(struct file *f, int is_user, uint64 addr, int n,
                       uint64 off) {
    return ramfs_do_write(f, is_user, addr, n, off);
}

int64 ramfs_lseek_file(struct file *f, int64 off, int whence) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    int64 base;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (int64)f->f_pos; break;
        case SEEK_END: base = (int64)nd->size; break;
        default: return -EINVAL;
    }
    int64 pos = base + off;
    if (pos < 0) return -EINVAL;
    f->f_pos = (uint64)pos;
    return pos;
}

int ramfs_stat_file(struct file *f, struct kstat *st) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    ramfs_fill_stat(nd, st);
    return 0;
}

int ramfs_statx_file(struct file *f, struct statx *st) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    memset(st, 0, sizeof(*st));
    st->stx_ino = nd->ino;
    st->stx_mode = (uint16)((nd->isdir ? S_IFDIR : S_IFREG) | nd->mode);
    st->stx_blksize = 4096;
    st->stx_nlink = nd->isdir ? 2 : 1;
    st->stx_uid = nd->uid;
    st->stx_gid = nd->gid;
    st->stx_size = nd->isdir ? 0 : nd->size;
    st->stx_blocks = (st->stx_size + 511) / 512;
    st->stx_atime.tv_sec = nd->atime;
    st->stx_mtime.tv_sec = nd->mtime;
    st->stx_ctime.tv_sec = nd->ctime;
    return 0;
}

int ramfs_ftruncate_file(struct file *f, uint64 len) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    acquire(&ramfs_lock);
    if (len > nd->size && nd->data != 0) {
        int er = ramfs_ensure(nd, len);
        if (er != 0) {
            release(&ramfs_lock);
            return er;
        }
        memset(nd->data + nd->size, 0, len - nd->size);
    }
    nd->size = len;
    nd->mtime = nd->ctime = (uint64)ticks;
    release(&ramfs_lock);
    return 0;
}

int ramfs_fflush_file(struct file *f) { return 0; }

int ramfs_fchmod_file(struct file *f, uint32_t mode) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    nd->mode = (uint16)(mode & 07777);
    nd->ctime = (uint64)ticks;
    return 0;
}

int ramfs_fchown_file(struct file *f, uint32_t uid, uint32_t gid) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (uid != (uint32)-1) nd->uid = uid;
    if (gid != (uint32)-1) nd->gid = gid;
    nd->ctime = (uint64)ticks;
    return 0;
}

int ramfs_futimens_file(struct file *f, const struct timespec *ts) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (ts != 0) {
        nd->atime = (uint64)ts[0].tv_sec;
        nd->mtime = (uint64)ts[1].tv_sec;
    }
    nd->ctime = (uint64)ticks;
    return 0;
}

int ramfs_getdents_file(struct file *f, struct linux_dirent64 *dirp, int count) {
    (void)f;
    (void)dirp;
    (void)count;
    return 0;
}

int ramfs_stat_path(const char *path, struct kstat *st) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    ramfs_fill_stat(nd, st);
    ramfs_lock_exit(was_on);
    return 0;
}
int ramfs_is_dir_path(const char *path) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find(name, len);
    int r;
    if (nd == 0) r = -ENOENT;
    else r = nd->isdir ? 0 : -ENOTDIR;
    ramfs_lock_exit(was_on);
    return r;
}
int ramfs_mkdir_path(const char *path, uint64 mode) {
    const char *name;
    int len;
    struct proc *p = myproc();
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd != 0) {
        release(&ramfs_lock);
        return -EEXIST;
    }
    nd = ramfs_alloc_node(name, len, 1, (uint32)mode, (uint32)p->euid,
                          (uint32)p->egid);
    /*
     * ramfs_alloc_node() starts a node at refs=1 because for a regular file
     * that reference is owned by the creat() descriptor and dropped by
     * close().  A directory has no such descriptor: nobody will ever call
     * ramfs_close_file() for it, so rmdir() would mark it unlinked and then
     * leave it allocated forever.  lmbench's lat_fs creates and removes
     * thousands of directories (setup_names() builds one mkdir tree per
     * benchmark interval), so that leak accumulates until the node pool is
     * empty and every later mkdir returns ENOSPC.  Start directories
     * unreferenced; an open(2) of the directory takes its own reference and
     * the last close drops it.
     */
    if (nd != 0) nd->refs = 0;
    release(&ramfs_lock);
    return nd == 0 ? -ENOSPC : 0;
}

int ramfs_unlink_at(const char *path, int want_dir) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd == 0) {
        release(&ramfs_lock);
        return -ENOENT;
    }
    if (nd->isdir && !want_dir) {
        release(&ramfs_lock);
        return -EISDIR;
    }
    if (!nd->isdir && want_dir) {
        release(&ramfs_lock);
        return -ENOTDIR;
    }
    ramfs_detach(nd);
    if (nd->refs == 0) ramfs_free_node(nd);
    release(&ramfs_lock);
    return 0;
}

int ramfs_unlink_path(const char *path) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd == 0) {
        release(&ramfs_lock);
        return -ENOENT;
    }
    ramfs_detach(nd);
    if (nd->refs == 0) ramfs_free_node(nd);
    release(&ramfs_lock);
    return 0;
}

int ramfs_lstat_ino_path(const char *path, uint32_t *ino, int *isdir,
                         uint32_t *nlink) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd == 0) {
        release(&ramfs_lock);
        return -ENOENT;
    }
    if (ino) *ino = (uint32_t)nd->ino;
    if (isdir) *isdir = nd->isdir;
    if (nlink) *nlink = nd->isdir ? 2 : 1;
    release(&ramfs_lock);
    return 0;
}

int ramfs_rename_path(const char *oldpath, const char *newpath) {
    const char *oname, *nname;
    int olen, nlen;
    if (ramfs_parse(oldpath, &oname, &olen) != 0) return -ENOENT;
    if (ramfs_parse(newpath, &nname, &nlen) != 0) return -EXDEV;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *od = ramfs_find(oname, olen);
    if (od == 0) {
        release(&ramfs_lock);
        return -ENOENT;
    }
    struct ramfs_node *nd = ramfs_find(nname, nlen);
    if (nd != 0) {
        if (nd == od) {
            release(&ramfs_lock);
            return 0;
        }
        if (od->isdir && !nd->isdir) {
            release(&ramfs_lock);
            return -ENOTDIR;
        }
        if (!od->isdir && nd->isdir) {
            release(&ramfs_lock);
            return -EISDIR;
        }
        ramfs_detach(nd);
        if (nd->refs == 0) ramfs_free_node(nd);
    }
    ramfs_detach(od);
    od->unlinked = 0;
    memmove(od->name, nname, nlen);
    od->name[nlen] = 0;
    od->nlen = (uint8)nlen;
    od->nhash = ramfs_hash64(nname, nlen);
    uint32 h = ramfs_bucket(od->nhash);
    od->next = ramfs_buckets[h];
    ramfs_buckets[h] = od;
    od->ctime = (uint64)ticks;
    release(&ramfs_lock);
    return 0;
}

int ramfs_utimens_path(const char *path, const struct timespec *ts) {
    const char *name;
    int len;
    if (ramfs_parse(path, &name, &len) != 0) return -ENOENT;
    ramfs_init();
    acquire(&ramfs_lock);
    struct ramfs_node *nd = ramfs_find(name, len);
    if (nd == 0) {
        release(&ramfs_lock);
        return -ENOENT;
    }
    if (ts != 0) {
        nd->atime = (uint64)ts[0].tv_sec;
        nd->mtime = (uint64)ts[1].tv_sec;
    }
    nd->ctime = (uint64)ticks;
    release(&ramfs_lock);
    return 0;
}
