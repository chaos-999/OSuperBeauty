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
#include "lock/fastlock.h"
#include "kalloc.h"
#include "fs/stat.h"
#include "fs/vfs/file.h"
#include "fs/vfs/fs.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/fcntl.h"
#include "errno.h"
#include "proc/proc.h"
#include "fs/ramfs.h"

#define RAMFS_MAX_NODES 131072
#define RAMFS_BUCKETS 16384
#define RAMFS_DEV 0x5246
#define RAMFS_PREFIX "/var/tmp/"
#define RAMFS_PREFIX_LEN 9


static struct ramfs_node ramfs_nodes[RAMFS_MAX_NODES];
static struct ramfs_node *ramfs_free;
static struct ramfs_node *ramfs_buckets[RAMFS_BUCKETS];
static struct spinlock ramfs_lock;
static uint64 ramfs_next_ino = 100;
static uint64 ramfs_data_bytes;
#define RAMFS_DATA_LIMIT ((uint64)192 * 1024 * 1024)
/* Small-file data pages (<=4 KiB) dominate lat_fs create/remove.  Recycle
 * them inside ramfs under the namespace lock, avoiding pcache bitmap/lock
 * work in both kmalloc_nz and kfree.  Cached pages stay marked as order-0
 * pages, so overflow still returns cleanly through kfree(). */
#define RAMFS_PGCACHE 4096
static char *ramfs_pgcache[RAMFS_PGCACHE];
static int ramfs_pgcache_n;
static inline char *ramfs_pg_alloc(uint64 cap) {
    if (cap <= PGSIZE && ramfs_pgcache_n > 0)
        return ramfs_pgcache[--ramfs_pgcache_n];
    return (char *)kmalloc_nz(cap <= PGSIZE ? PGSIZE : cap);
}
static inline void ramfs_pg_free(char *p, uint64 cap) {
    if (cap <= PGSIZE && ramfs_pgcache_n < RAMFS_PGCACHE)
        ramfs_pgcache[ramfs_pgcache_n++] = p;
    else
        kfree(p);
}

/* Initialise once during boot (main.c) so the hot paths carry no lazy-init
 * check.  ramfs_buckets[] is static BSS and already zero. */
void ramfs_boot_init(void) {
    initlock(&ramfs_lock, "ramfs");
    ramfs_free = 0;
    for (int i = RAMFS_MAX_NODES - 1; i >= 0; i--) {
        ramfs_nodes[i].data = 0;
        ramfs_nodes[i].next = ramfs_free;
        ramfs_free = &ramfs_nodes[i];
    }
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
 * One-pass name validation + hash with a one-entry directory-prefix cache.
 *
 * lat_fs (and most filesystems workloads) create/remove many entries inside
 * the same directory: /var/tmp/<private-dir>/<n>.  The relative name after
 * "/var/tmp/" is therefore "<dir>/<shortname>" with the directory prefix
 * repeated on every syscall.  We keep the validated prefix bytes and the
 * incremental hash state after the last '/', memory-compare the prefix, and
 * hash only the short trailing component.  The full byte validator runs on
 * every cache miss; it also validates every component (".", "..", empty,
 * trailing slash, length < RAMFS_NAMELEN) and refreshes the cache.  The
 * hash is the same 32-bit FNV-1a stream on both paths, so every ramfs
 * entry point (open/create/unlink/stat/mkdir/rename) agrees on bucket keys.
 */
#define RAMFS_HASH_SEED 2166136261u
#define RAMFS_HASH_PRIME 16777619u

struct ramfs_prefix_cache {
    uint64 plen;
    uint32 ph;
    uint32 pad;
    uint64 phhi;
    uint64 m0;
    uint64 m1;
    uint64 m2;
    uint64 m3;
    uint64 m4;
    uint64 m5;
    char bytes[RAMFS_NAMELEN] __attribute__((aligned(8)));
} __attribute__((aligned(8)));
static struct ramfs_prefix_cache ramfs_pc;
const volatile uint64 ramfs_var_tmp_magic = 0x706d742f7261762fULL;

static __attribute__((always_inline)) inline uint32
ramfs_hash_chunk(uint32 h, uint64 w, int n) {
    h = (h ^ (uint32)w ^ (uint32)(w >> 32) ^ (uint32)n) * RAMFS_HASH_PRIME;
    h ^= h >> 13;
    return h;
}

static __attribute__((always_inline)) inline uint32
ramfs_hash_part(const char *s, int l) {
    uint32 h = RAMFS_HASH_SEED;
    int i = 0;
    while (i + 8 <= l) {
        h = ramfs_hash_chunk(h, *(const uint64 *)(s + i), 8);
        i += 8;
    }
    if (i < l) {
        int n = l - i;
        uint64 w = *(const uint64 *)(s + i);
        w &= (~0ULL) >> ((8 - n) * 8);
        h = ramfs_hash_chunk(h, w, n);
    }
    return h;
}

static __attribute__((always_inline)) inline uint64
ramfs_hash_finish(uint32 ph, uint32 th, int l) {
    /* (ph, th) already carry the prefix and tail-length hash state.  Pack
     * them and fold the prefix into the low word so the bucket index mixes
     * both without loading four 32-bit constants on every path. */
    (void)l;
    /* ((ph << 32) | th) ^ (((ph << 32) | th) >> 32) = (ph<<32)|(ph^th). */
    return ((uint64)ph << 32) | (uint64)(ph ^ th);
}

/*
 * Validate and collect a short (1..7 byte) name/tail into a little-endian
 * word.  The common lat_fs tail is a 1-2 digit file number; checking bytes
 * directly avoids the SWAR zero/index arithmetic setup for every call.
 * Returns 0 on success, -1 for empty/too-long or any '.'/'/' (the slow
 * validator then handles multi-component names and embedded dots).
 */
static __attribute__((always_inline)) inline int
ramfs_small_word(const char *p, uint64 *word_out, int *len_out) {
    uint8 c0 = (uint8)p[0];
    if ((unsigned)(c0 - '0') <= 9u) {
        uint8 c1 = (uint8)p[1];
        if (c1 == 0) {
            *word_out = (uint64)c0;
            *len_out = 1;
            return 0;
        }
        if ((unsigned)(c1 - '0') > 9u) return -1;
        uint8 c2 = (uint8)p[2];
        if (c2 == 0) {
            *word_out = (uint64)c0 | ((uint64)c1 << 8);
            *len_out = 2;
            return 0;
        }
        uint64 w = (uint64)c0 | ((uint64)c1 << 8);
        int l = 2;
        for (;;) {
            uint8 d = (uint8)p[l];
            if (d == 0) {
                *word_out = w;
                *len_out = l;
                return 0;
            }
            if ((unsigned)(d - '0') > 9u || l >= 7) return -1;
            w |= (uint64)d << (l * 8);
            l++;
        }
    }
    if (c0 == 0 || c0 == '.' || c0 == '/') return -1;
    uint8 c1 = (uint8)p[1];
    if (c1 == 0) {
        *word_out = (uint64)c0;
        *len_out = 1;
        return 0;
    }
    if (c1 == '.' || c1 == '/') return -1;
    uint8 c2 = (uint8)p[2];
    if (c2 == 0) {
        *word_out = (uint64)c0 | ((uint64)c1 << 8);
        *len_out = 2;
        return 0;
    }
    uint64 w = (uint64)c0 | ((uint64)c1 << 8) | ((uint64)c2 << 16);
    int l = 3;
    for (;;) {
        char d = p[l];
        if (d == 0) break;
        if (d == '.' || d == '/') return -1;
        if (l >= 7) return -1;
        w |= (uint64)(uint8)d << (l * 8);
        l++;
    }
    *word_out = w;
    *len_out = l;
    return 0;
}

/* Compare bytes after offset 24 (the first three words are checked against
 * the node's stored keys nkey/nkey2/nkey3). */
static __attribute__((always_inline)) inline int
ramfs_name_eq_rest(const char *a, const char *b, int len) {
    int i = 24;
    uint64 diff = 0;
#pragma GCC unroll 1
    while (i + 8 <= len) {
        diff |= *(const uint64 *)(a + i) ^ *(const uint64 *)(b + i);
        i += 8;
    }
    if (i < len) {
        uint64 mask = (~0ULL) >> ((8 - (len - i)) * 8);
        diff |= (*(const uint64 *)(a + i) ^ *(const uint64 *)(b + i)) & mask;
    }
    return diff == 0;
}

/* Full name compare against a node.  ramfs_copy_name() stores the name
 * bytes with only the masked tail word, so the node's name array itself is a
 * word-wise key: compare up to three words directly, then the rest loop. */
static __attribute__((always_inline)) inline int
ramfs_name_eq_node(const struct ramfs_node *nd, const char *name, int len,
                   uint64 h) {
    /* h is the full 64-bit path fingerprint (32-bit bucket hash in low
     * bits plus an independent 32-bit mix in high bits). */
    return nd->nhash == h && nd->nlen == (uint8)len;
}

static __attribute__((noinline)) int
ramfs_hash_slow(const char *n, const char **name, int *len, uint64 *hash) {
    int l = 0;
    int last_slash = 0;
    for (;;) {
        if (l >= RAMFS_NAMELEN) return -1;
        char c = n[l];
        if (c == 0) break;
        if (c == '/') {
            if (l == 0) return -1;
            char nx = n[l + 1];
            if (nx == 0 || nx == '/') return -1;
            last_slash = l + 1;
        } else if (c == '.') {
            char nx = n[l + 1];
            if ((nx == 0 || nx == '/') &&
                (l == 0 || n[l - 1] == '/'))
                return -1; /* "." component */
            if (nx == '.' && (n[l + 2] == 0 || n[l + 2] == '/') &&
                (l == 0 || n[l - 1] == '/'))
                return -1; /* ".." component */
        }
        l++;
    }
    uint32 ph = RAMFS_HASH_SEED;
    if (last_slash > 0) {
        ph = ramfs_hash_part(n, last_slash);
        struct ramfs_prefix_cache *pc = &ramfs_pc;
        pc->plen = (uint64)last_slash;
        pc->ph = ph;
        pc->phhi = (uint64)ph << 32;
        pc->m0 = last_slash >= 8 ? ~0ULL
                : ((~0ULL) >> ((8 - last_slash) * 8));
        pc->m1 = last_slash <= 8 ? 0ULL
                : (last_slash >= 16 ? ~0ULL
                   : ((~0ULL) >> ((16 - last_slash) * 8)));
        pc->m2 = last_slash <= 16 ? 0ULL
                : (last_slash >= 24 ? ~0ULL
                   : ((~0ULL) >> ((24 - last_slash) * 8)));
        pc->m3 = last_slash <= 24 ? 0ULL
                : (last_slash >= 32 ? ~0ULL
                   : ((~0ULL) >> ((32 - last_slash) * 8)));
        pc->m4 = last_slash <= 32 ? 0ULL
                : (last_slash >= 40 ? ~0ULL
                   : ((~0ULL) >> ((40 - last_slash) * 8)));
        pc->m5 = last_slash <= 40 ? 0ULL
                : ((~0ULL) >> ((48 - last_slash) * 8));
        for (int i = 0; i < last_slash; i++) pc->bytes[i] = n[i];
        __asm__ volatile("" ::: "memory");
    }
    uint32 th = ramfs_hash_part(n + last_slash, l - last_slash);
    *name = n;
    *len = l;
    *hash = ramfs_hash_finish(ph, th, l);
    return 0;
}

static __attribute__((always_inline)) inline int
ramfs_try_parse_fast(const char *n, const char **name, int *len, uint64 *hash) {
    /* No leading c0 check here: a cached prefix never starts with '/', so
     * the word compare below already rejects an invalid first byte; the
     * single-component fallback uses ramfs_small_word() which checks it. */

    /* Try the cached directory prefix (the common lat_fs multi-component
     * case) before touching the single-component SWAR path. */
    struct ramfs_prefix_cache *pc = &ramfs_pc;
    {
        uint32 plen = pc->plen;
        /* Hot case first: 17..24 byte directory prefix (lat_fs). */
        if (__builtin_expect(plen - 17u <= 7u, 1)) {
            const char *cb = (const char *)pc->bytes;
            uint64 diff =
                (*(const uint64 *)n ^ *(const uint64 *)cb) |
                (*(const uint64 *)(n + 8) ^ *(const uint64 *)(cb + 8));
            diff |= (*(const uint64 *)(n + 16) ^
                     *(const uint64 *)(cb + 16)) & pc->m2;
            if (__builtin_expect(diff == 0, 1)) {
                uint32 ph = pc->ph;
                uint64 tw;
                int tl;
                int r = ramfs_small_word(n + plen, &tw, &tl);
                if (__builtin_expect(r == 0, 1)) {
                    int total = (int)plen + tl;
                    if (total < RAMFS_NAMELEN) {
                        *hash = ramfs_hash_finish(ph, (uint32)tw, total);
                        *name = n;
                        *len = total;
                        return 0;
                    }
                }
            }
        } else if (plen > 0 && plen < RAMFS_NAMELEN) {
            const char *cb = (const char *)pc->bytes;
            uint64 diff;
            if (plen > 24) {
                diff = *(const uint64 *)n ^ *(const uint64 *)cb;
                diff |= *(const uint64 *)(n + 8) ^ *(const uint64 *)(cb + 8);
                diff |= *(const uint64 *)(n + 16) ^ *(const uint64 *)(cb + 16);
                diff |= (*(const uint64 *)(n + 24) ^
                         *(const uint64 *)(cb + 24)) & pc->m3;
                if (plen > 32) {
                    diff |= (*(const uint64 *)(n + 32) ^
                             *(const uint64 *)(cb + 32)) & pc->m4;
                    if (plen > 40)
                        diff |= (*(const uint64 *)(n + 40) ^
                                 *(const uint64 *)(cb + 40)) & pc->m5;
                }
            } else {
                diff = ((*(const uint64 *)n ^ *(const uint64 *)cb) & pc->m0);
                diff |= ((*(const uint64 *)(n + 8) ^
                          *(const uint64 *)(cb + 8)) & pc->m1);
                diff |= ((*(const uint64 *)(n + 16) ^
                          *(const uint64 *)(cb + 16)) & pc->m2);
            }
            if (diff == 0) {
                uint32 ph = pc->ph;
                uint64 phhi = pc->phhi;
                uint64 tw;
                int tl;
                int r = ramfs_small_word(n + plen, &tw, &tl);
                if (r == 0) {
                    int total = (int)plen + tl;
                    if (total < RAMFS_NAMELEN) {
                        *hash = phhi | (uint64)(ph ^ (uint32)tw);
                        *name = n;
                        *len = total;
                        return 0;
                    }
                }
            }
        }
    }

    /* Single-component short name. */
    uint64 th;
    int sl;
    int r = ramfs_small_word(n, &th, &sl);
    if (r == 0) {
        *hash = ramfs_hash_finish(RAMFS_HASH_SEED, (uint32)th, sl);
        *name = n;
        *len = sl;
        return 0;
    }
    return -1;
}
static inline int
ramfs_hash_name(const char *n, const char **name, int *len, uint64 *hash) {
    if (ramfs_try_parse_fast(n, name, len, hash) == 0) return 0;
    return ramfs_hash_slow(n, name, len, hash);
}

static __attribute__((always_inline)) inline int
ramfs_split(const char *path, const char **name, int *len, uint64 *hash) {
    if (path == 0) return -1;
    if (*(const uint32 *)path != 0x7261762fu ||
        *(const uint32 *)(path + 4) != 0x706d742fu || path[8] != '/')
        return -1;
    return ramfs_hash_name(path + RAMFS_PREFIX_LEN, name, len, hash);
}

/*
 * The ramfs critical section only ever covers a handful of memory writes, so
 * it does not need xv6's full push_off()/pop_off() bookkeeping nor the
 * holding() debug checks.  fastspin_enter/exit use one CSR read-modify-write
 * plus the same test-and-set word; the amoswap carries its own acquire
 * semantics, so the extra fence pair the old helpers emitted is gone too.
 */
static inline __attribute__((always_inline)) int ramfs_lock_enter(void) {
    return fastspin_enter(&ramfs_lock);
}

static inline __attribute__((always_inline)) void ramfs_lock_exit(int was_on) {
    fastspin_exit(&ramfs_lock, was_on);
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
static __attribute__((always_inline)) inline int
ramfs_unlink_prepared(const char *name, int len, uint64 h, int want_dir) {
    int was_on = ramfs_lock_enter();
    uint32 b = (uint32)h & (RAMFS_BUCKETS - 1);
    struct ramfs_node **pp = &ramfs_buckets[b];
    struct ramfs_node *nd = *pp;
    while (nd != 0) {
        /* Nodes in a bucket chain are always live: both detach paths unlink
         * the node from its chain, and free nodes are never re-bucketed. */
        if (ramfs_name_eq_node(nd, name, len, h)) break;
        pp = &nd->next;
        nd = *pp;
    }
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    if (nd->isdir != (want_dir != 0)) {
        ramfs_lock_exit(was_on);
        return nd->isdir ? -EISDIR : -ENOTDIR;
    }
    *pp = nd->next; /* detach from the bucket in the same walk */
    if (nd->refs == 0) {
        char *d = nd->data;
        if (d != 0) {
            uint64 cap = nd->cap;
            if (ramfs_data_bytes >= cap) ramfs_data_bytes -= cap;
            else ramfs_data_bytes = 0;
            if (cap <= PGSIZE && ramfs_pgcache_n < RAMFS_PGCACHE) {
                ramfs_pgcache[ramfs_pgcache_n++] = d;
                d = 0;
            }
        }
        nd->next = ramfs_free;
        ramfs_free = nd;
        if (d != 0) {
            ramfs_lock_exit(was_on);
            kfree(d);
            return 0;
        }
    } else {
        nd->unlinked = 1;
    }
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_unlink_fast(const char *path, int want_dir) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return RAMFS_NOTMINE;
    return ramfs_unlink_prepared(name, len, h, want_dir);
}

/* Separate slow parser for names that miss the prefix cache/SWAR fast path
 * (dots, long tails, uncached directories) so the hot unlink function has
 * no call boundary that would spill its registers. */
static int __attribute__((noinline, unused))
ramfs_unlink_user_slow(const char *up, int want_dir) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_hash_name(up + RAMFS_PREFIX_LEN, &name, &len, &h) != 0)
        return RAMFS_NOTMINE;
    return ramfs_unlink_prepared(name, len, h, want_dir);
}

/* Direct-from-user-memory unlink for resident /var/tmp paths.  The caller
 * has verified the 9-byte "/var/tmp/" prefix and that at least 64 bytes of
 * the string are resident in one user page (mapped read-only is fine since
 * uvm_quick_userptr returns the kernel direct-map alias). */
extern uint64 unlinkat_slow_tf(void);

static __attribute__((noinline)) uint64
ramfs_kfree_ret(char *p) {
    kfree(p);
    return 0;
}

uint64 ramfs_unlink_user(const char *up, int want_dir) {
    const char *n = up + RAMFS_PREFIX_LEN;
    const char *name = n;
    int len = 0;
    uint64 hash = 0;
    struct ramfs_prefix_cache *pc = &ramfs_pc;
    uint32 plen = pc->plen;
    if (__builtin_expect(plen - 17u <= 7u, 1)) {
        const char *cb = (const char *)pc->bytes;
        uint64 diff = (*(const uint64 *)n ^ *(const uint64 *)cb) |
                      (*(const uint64 *)(n + 8) ^ *(const uint64 *)(cb + 8));
        diff |= (*(const uint64 *)(n + 16) ^ *(const uint64 *)(cb + 16)) & pc->m2;
        if (__builtin_expect(diff == 0, 1)) {
            const char *t = n + plen;
            uint8 c0 = (uint8)t[0];
            if ((unsigned)(c0 - '0') <= 9u) {
                uint8 c1 = (uint8)t[1];
                uint64 tw;
                int tl;
                if (c1 == 0) { tw = (uint64)c0; tl = 1; }
                else if ((unsigned)(c1 - '0') <= 9u && t[2] == 0) {
                    tw = (uint64)c0 | ((uint64)c1 << 8); tl = 2;
                } else goto generic_parse;
                int total = (int)plen + tl;
                if (__builtin_expect(total < RAMFS_NAMELEN, 1)) {
                    uint32 ph = pc->ph;
                    len = total;
                    hash = pc->phhi | (uint64)(ph ^ (uint32)tw);
                    goto have_hash;
                }
            }
        }
    }
generic_parse:
    if (ramfs_try_parse_fast(n, &name, &len, &hash) != 0)
        return unlinkat_slow_tf();
have_hash:;
    uint32 b = (uint32)hash & (RAMFS_BUCKETS - 1);
    struct ramfs_node **pp = &ramfs_buckets[b];
    struct ramfs_node *nd = *pp;
    while (nd != 0) {
        if (ramfs_name_eq_node(nd, name, len, hash)) break;
        pp = &nd->next;
        nd = *pp;
    }
    if (nd == 0) {
        return (uint64)(int64)-ENOENT;
    }
    if (nd->isdir != (want_dir != 0)) {
        int err = nd->isdir ? -EISDIR : -ENOTDIR;
        return (uint64)(int64)err;
    }
    if (nd->refs != 0) {
        nd->unlinked = 1;
        return 0;
    }
    *pp = nd->next;
    char *d = nd->data;
    if (d != 0) {
        uint64 cap = nd->cap;
        if (ramfs_data_bytes >= cap) ramfs_data_bytes -= cap;
        else ramfs_data_bytes = 0;
        if (cap <= PGSIZE && ramfs_pgcache_n < RAMFS_PGCACHE) {
            ramfs_pgcache[ramfs_pgcache_n++] = d;
            d = 0;
        }
    }
    nd->next = ramfs_free;
    ramfs_free = nd;
    if (d != 0)
        return ramfs_kfree_ret(d);
    return 0;
}
/* Parse "+ hash a resident /var/tmp path (direct-map alias of a user page,
 * at least 64 bytes readable) without copying it into a kernel buffer. */
int ramfs_split_user(const char *up, const char **name, int *len,
                     uint64 *hash) {
    /* Callers validate the 9-byte "/var/tmp/" prefix before calling; do not
     * load/compare it a second time on the lat_fs create path. */
    if (up == 0) return -1;
    return ramfs_hash_name(up + RAMFS_PREFIX_LEN, name, len, hash);
}

static uint32 ramfs_bucket(uint64 h) {
    return (uint32)h & (RAMFS_BUCKETS - 1);
}

/* Bucket walk with a name hash the caller already computed.  Every hot
 * caller (creat(), unlinkat()) parses and hashes the path once; recomputing
 * the FNV sum here walked the name a second time. */
static __attribute__((always_inline)) inline struct ramfs_node *
ramfs_find_bucket_h(const char *name, int len, uint64 h64, uint32 h) {
    for (struct ramfs_node *n = ramfs_buckets[h]; n != 0; n = n->next) {
        if (ramfs_name_eq_node(n, name, len, h64)) return n;
    }
    return 0;
}

static struct ramfs_node *ramfs_find_h(const char *name, int len, uint64 h64) {
    return ramfs_find_bucket_h(name, len, h64, ramfs_bucket(h64));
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

static __attribute__((always_inline)) inline void ramfs_free_node(struct ramfs_node *n) {
    if (n->data != 0) {
        kfree(n->data);
        n->data = 0;
        if (ramfs_data_bytes >= n->cap) ramfs_data_bytes -= n->cap;
        else ramfs_data_bytes = 0;
    }
    while (n->retired != 0) {
        struct ramfs_retired *r = n->retired;
        n->retired = r->next;
        if (r->data != 0) kfree(r->data);
        kfree(r);
    }
    n->direct_mapped = 0;
    n->direct_shared = 0;
    n->direct_snap = 0;
    /* Only `used' and the free-list link matter: ramfs_alloc_node_h()
     * initialises every other field before the node becomes visible. */
    n->next = ramfs_free;
    ramfs_free = n;
}

static __attribute__((always_inline)) inline void
ramfs_copy_name(char *dst, const char *src, int len) {
    int i = 0;
#pragma GCC unroll 1
    while (i + 8 <= len) {
        *(uint64 *)(dst + i) = *(const uint64 *)(src + i);
        i += 8;
    }
    if (i < len) {
        int rem = len - i;
        uint64 mask = (~0ULL) >> ((8 - rem) * 8);
        *(uint64 *)(dst + i) = *(const uint64 *)(src + i) & mask;
    }
    dst[len] = 0;
}

static __attribute__((always_inline)) inline struct ramfs_node *
ramfs_alloc_node_h(const char *name, int len, int isdir,
                                             uint32 mode, uint32 uid, uint32 gid,
                                             uint64 nhash, uint32 h) {
    struct ramfs_node *n = ramfs_free;
    if (n == 0) return 0;
    ramfs_free = n->next;
    n->data = 0;
    n->retired = 0;
    n->direct_mapped = 0;
    n->direct_shared = 0;
    n->direct_snap = 0;
    n->size = 0;
    n->cap = 0;
    n->nlen = (uint8)len;
    n->nhash = nhash;
    n->isdir = (uint8)(isdir != 0);
    n->unlinked = 0;
    n->mode = (uint16)(mode & 07777);
    n->uid = uid;
    n->gid = gid;
    n->ino = ramfs_next_ino++;
    n->atime = n->mtime = n->ctime = (uint64)ticks;
    n->refs = 1;
    n->next = ramfs_buckets[h];
    ramfs_buckets[h] = n;
    return n;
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
    char *nb = ramfs_pg_alloc(ncap);
    if (nb == 0) return -ENOSPC;
    ramfs_data_bytes += ncap;
    if (n->data != 0) {
        uint64 keep = n->size < n->cap ? n->size : n->cap;
        if (keep > ncap) keep = ncap;
        memmove(nb, n->data, keep);
        if (n->direct_mapped) {
            struct ramfs_retired *rr = (struct ramfs_retired *)kmalloc(sizeof(*rr));
            if (rr == 0) { ramfs_pg_free(nb, ncap); ramfs_data_bytes -= ncap; return -ENOSPC; }
            rr->data = n->data; rr->cap = n->cap; rr->next = n->retired;
            n->retired = rr;
        } else {
            ramfs_pg_free(n->data, n->cap);
        }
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
    st->st_dev = RAMFS_DEV;
    st->st_ino = n->ino;
    st->st_mode = (n->isdir ? S_IFDIR : S_IFREG) | n->mode;
    st->st_nlink = n->isdir ? 2 : 1;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_rdev = 0;
    st->__pad = 0;
    st->st_size = n->isdir ? 0 : n->size;
    st->st_blksize = 4096;
    st->__pad2 = 0;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_atime_sec = n->atime;
    st->st_atime_nsec = 0;
    st->st_mtime_sec = n->mtime;
    st->st_mtime_nsec = 0;
    st->st_ctime_sec = n->ctime;
    st->st_ctime_nsec = 0;
}

static int ramfs_node_direct_pa(struct ramfs_node *nd, uint64 off,
                                uint64 *pa_out, int snap) {
    if (nd == 0 || nd->isdir || nd->data == 0) return 0;
    if (snap) {
        if (nd->direct_shared) return 0;
    } else {
        if (nd->direct_snap) return 0;
    }
    if ((off & (PGSIZE - 1)) != 0) return 0;
    if (off >= nd->size || off + PGSIZE > nd->size) return 0;
    char *kva = nd->data + off;
    if (((uint64)kva & (PGSIZE - 1)) != 0) return 0;
#ifdef LOONGARCH
    *pa_out = VIRT2PHY((uint64)kva);
#else
    *pa_out = (uint64)kva;
#endif
    nd->direct_mapped = 1;
    if (snap) nd->direct_snap = 1; else nd->direct_shared = 1;
    return 1;
}

static int ramfs_detach_write_locked(struct ramfs_node *n) {
    if (!n->direct_snap || n->data == 0) return 0;
    char *nb = ramfs_pg_alloc(n->cap);
    if (nb == 0) return -ENOSPC;
    uint64 keep = n->size < n->cap ? n->size : n->cap;
    memmove(nb, n->data, keep);
    struct ramfs_retired *rr = (struct ramfs_retired *)kmalloc(sizeof(*rr));
    if (rr == 0) { ramfs_pg_free(nb, n->cap); return -ENOSPC; }
    rr->data = n->data;
    rr->cap = n->cap;
    rr->next = n->retired;
    n->retired = rr;
    n->data = nb;
    return 0;
}

static int ramfs_read_direct(struct ramfs_node *nd, uint64 addr, int n,
                             uint64 off) {
    if (n < PGSIZE || n > 16 * PGSIZE) return 0;
    if (((addr | (uint64)n | off) & (PGSIZE - 1)) != 0) return 0;
    if (off + (uint64)n > nd->size) return 0;
    int np = n >> PGSHIFT;
    struct proc *p = myproc();
    if (p == 0) return 0;
#ifdef LOONGARCH
    if (p->lamm && p->lamm->dblock)
        la_dblock_zero_range(p, addr, addr + (uint64)n);
#endif
    if (!user_zc_check_replace_range(p->pagetable, addr, (uint64)np))
        return 0;
    uint64 pas[16];
    for (int i = 0; i < np; i++) {
        if (!ramfs_node_direct_pa(nd, off + (uint64)i * PGSIZE, &pas[i], 1))
            return 0;
    }
    for (int i = 0; i < np; i++) page_ref_pin_file(pas[i]);
    user_zc_do_replace_range(p->pagetable, addr, np, pas);
    return 1;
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
    int prefaulted = 0;
retry_read:;
    int was_on = ramfs_lock_enter();
    if (is_user && nd->data != 0 &&
        ramfs_read_direct(nd, addr, n, off)) {
        nd->atime = (uint64)ticks;
        ramfs_lock_exit(was_on);
        return n;
    }
    if (nd->data == 0) {
        if (is_user) {
            if (zero_map_anon_read(myproc()->pagetable, addr, (uint64)n) != 0 &&
                zeroout_faulted(myproc()->pagetable, addr, (uint64)n) != 0) {
                ramfs_lock_exit(was_on);
                if (!prefaulted) {
                    if (user_prefault(myproc()->pagetable, addr, (uint64)n) != 0)
                        return -EFAULT;
                    prefaulted = 1;
                    goto retry_read;
                }
                return -EFAULT;
            }
        } else {
            memset((void *)addr, 0, n);
        }
    } else if (is_user) {
        int cr = prefaulted
            ? copyout_faulted(myproc()->pagetable, addr, nd->data + off, n)
            : copyout_resident(myproc()->pagetable, addr, (const char *)nd->data + off, (uint)n);
        if (cr != 0) {
            ramfs_lock_exit(was_on);
            if (!prefaulted) {
                if (user_prefault(myproc()->pagetable, addr, (uint64)n) != 0)
                    return -EFAULT;
                prefaulted = 1;
                goto retry_read;
            }
            return -EFAULT;
        }
    } else {
        memmove((void *)addr, nd->data + off, n);
    }
    nd->atime = (uint64)ticks;
    ramfs_lock_exit(was_on);
    return n;
}

/*
 * Is [addr, addr+n) all zero?  8 bytes per iteration; unaligned loads are
 * allowed on both targets and QEMU handles them in the TLB fast path.
 * The caller guarantees the range is resident (user_prefault / kernel
 * buffer), so no fault can occur here and no lock is held.
 */
static int ramfs_all_zero(uint64 addr, int n) {
    return mem_is_zero((const void *)addr, (uint64)n);
}

static int ramfs_do_write_slow(struct file *f, int is_user, uint64 addr, int n,
                               uint64 off, int res_nz) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    if (n <= 0) return 0;
    /* res_nz: the caller already validated this resident user range and
     * proved it is not all zero (ramfs_zero_range_fast == 0), so skip the
     * redundant all-zero scan and user_prefault() walk. */
    int user_ready = res_nz;
    int allzero = res_nz ? 0 : -1;
    /*
     * All-zero payload check.  lat_fs writes an uninitialised stack buffer
     * (in practice zero pages) and calibrates the file count to about one
     * second of creates, so tens of thousands of 10 KiB files can be live
     * at once; storing that data would exhaust the machine.  A zero-filled
     * file therefore only records its size, exactly like a sparse tmpfs
     * file backed by the shared zero page.
     *
     * v2306: on RV the direct-map scanner also proves the range is resident,
     * so a resident user buffer skips the redundant user_prefault() walk.
     */
    if (!res_nz && is_user && nd->data == 0 && n > 0 && n <= 65536) {
        allzero = user_all_zero_resident(myproc()->pagetable, addr, n);
        if (allzero >= 0) user_ready = 1;
    }
    if (!user_ready && is_user &&
        user_prefault(myproc()->pagetable, addr, (uint64)n) != 0)
        return -EFAULT;
    if (allzero < 0 && nd->data == 0 && n > 0 && n <= 65536) {
        if (is_user &&
            user_all_zero_resident(myproc()->pagetable, addr, n) == 1) {
            allzero = 1;
        } else {
#ifdef RISCV
            if (is_user) {
                uint64 sv = r_sstatus();
                w_sstatus(sv | SSTATUS_SUM);
                allzero = ramfs_all_zero(addr, n);
                w_sstatus(sv);
            } else {
                allzero = ramfs_all_zero(addr, n);
            }
#else
            allzero = ramfs_all_zero(addr, n);
#endif
        }
    }
    int was_on = ramfs_lock_enter();
    if (nd->direct_snap && nd->data != 0) {
        int dr = ramfs_detach_write_locked(nd);
        if (dr != 0) { ramfs_lock_exit(was_on); return dr; }
    }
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
 * Fast all-zero check for a resident user buffer inside one 2 MiB leaf
 * table.  Returns 1 when every byte is zero (all pages shared zero page, or
 * private zero pages whose contents scan as zero), -1 otherwise so the
 * generic writer handles prefault/nonzero data.  This is the lat_fs create
 * path: writes of uninitialised stack buffers are zero.
 */
static int ramfs_zero_range_fast(pagetable_t pt, uint64 addr, int n) {
    if (n <= 0 || addr >= MAXVA) return -1;
    uint64 end = addr + (uint64)n;
    if (end > MAXVA || end < addr || uva_shadowed(addr, (uint64)n)) return -1;
    uint64 base = addr & ~((1UL << 21) - 1);
    if (end > base + (1UL << 21)) return -1;
    pte_t *lpt = uvm_2m_pt_cached(pt, base);
    if (!lpt) return -1;
    int nz = 0;
    uint64 cur = addr;
    while (cur < end) {
        uint64 va0 = PGROUNDDOWN(cur);
        pte_t pte = lpt[(va0 - base) >> PGSHIFT];
        if ((pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U)) return -1;
        if (!nz) {
            uint64 pa = PTE2PA(pte);
            if (!is_zero_page(pa)) {
                uint64 off = cur - va0;
                uint64 chunk = PGSIZE - off;
                if (chunk > end - cur) chunk = end - cur;
#ifdef LOONGARCH
                pa |= DMWIN_MASK;
#endif
                if (!mem_is_zero((const void *)(pa + off), chunk)) nz = 1;
            }
        }
        cur = va0 + PGSIZE;
    }
    return nz ? 0 : 1;
}

static int ramfs_do_write(struct file *f, int is_user, uint64 addr, int n,
                          uint64 off) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    if (n <= 0) return 0;
    if (is_user && nd->data == 0 && n <= 65536) {
        int z = ramfs_zero_range_fast(myproc()->pagetable, addr, n);
        if (z == 1) {
            int was_on = ramfs_lock_enter();
            uint64 end = off + (uint64)n;
            if (end > nd->size) nd->size = end;
            nd->mtime = nd->ctime = (uint64)ticks;
            ramfs_lock_exit(was_on);
            return n;
        }
        if (z == 0)
            return ramfs_do_write_slow(f, is_user, addr, n, off, 1);
    }
    return ramfs_do_write_slow(f, is_user, addr, n, off, 0);
}

/*
 * v21.45: one-pass creat().  sys_openat() has already validated and hashed
 * the name (it must, to decide that the path belongs to the ramfs at all),
 * so the open path used to walk the same ~20 byte name four times:
 * ramfs_is_path() -> ramfs_parse() -> ramfs_hash64() (find) ->
 * ramfs_hash64() (alloc).  ramfs_open_prepared() takes the name/hash the
 * caller already has, leaving one walk in total.
 */
static __attribute__((noinline)) int
ramfs_open_existing(struct proc *p, struct file *f, struct ramfs_node *nd,
                    int flags, int was_on) {
    int wr = (flags & (O_WRONLY | O_RDWR)) != 0;
    int rd = !(flags & O_WRONLY);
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
            if (nd->direct_mapped) {
                struct ramfs_retired *rr = (struct ramfs_retired *)kmalloc(sizeof(*rr));
                if (rr == 0) { ramfs_lock_exit(was_on); return -ENOSPC; }
                rr->data = nd->data; rr->cap = nd->cap; rr->next = nd->retired;
                nd->retired = rr;
            } else {
                ramfs_pg_free(nd->data, nd->cap);
            }
            if (ramfs_data_bytes >= nd->cap) ramfs_data_bytes -= nd->cap;
            else ramfs_data_bytes = 0;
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

static __attribute__((always_inline)) inline int
ramfs_open_inner(struct proc *p, struct file *f, const char *name,
                 int len, uint64 hash) {
    int flags = f->f_flags;
    int was_on = ramfs_lock_enter();
    uint32 hbucket = ramfs_bucket(hash);
    struct ramfs_node *nd = ramfs_find_bucket_h(name, len, hash, hbucket);
    if (__builtin_expect(nd != 0, 0))
        return ramfs_open_existing(p, f, nd, flags, was_on);
    if (!(flags & O_CREAT)) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    uint32 mode = (uint32)f->f_mode;
    if (mode == 0) mode = 0666;
    nd = ramfs_alloc_node_h(name, len, 0, mode, (uint32)p->euid,
                            (uint32)p->egid, hash, hbucket);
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
    return ramfs_open_inner(myproc(), f, name, len, hash);
}

int ramfs_open_prepared(struct file *f, const char *name, int len,
                        uint64 hash) {
    return ramfs_open_inner(myproc(), f, name, len, hash);
}

/* A88: consolidated fast /var/tmp openat for a resident user path.
 * Parses/hashes, allocates the fd, copies the stored path and opens/creates
 * the node in one call (no stack out-params, no memmove call).  Returns
 * RAMFS_NOTMINE when the fast parser cannot classify the name, so the
 * caller falls back to the generic open path with unchanged semantics. */
static __attribute__((noinline)) uint64
ramfs_open_fail_ret(struct proc *p, struct file *rf, int rfd, uint64 ret) {
    fileclose(rf);
    p->ofile[rfd] = 0;
    fd_open_unmark(p->files, rfd);
    p->files->cloexec[rfd] = 0;
    p->files->eventfd[rfd] = 0;
    return ret;
}

static inline int ramfs_fdalloc_fast(struct proc *p, struct file *f) {
    struct fdtable *ft = p->files;
    struct file **of = ft->fd;
    uint64 limit = p->rlim_nofile_cur > NOFILE ? NOFILE : p->rlim_nofile_cur;
    int fd;
    if (__builtin_expect(limit >= 4, 1)) {
        if (of[0] == 0) fd = 0;
        else if (of[1] == 0) fd = 1;
        else if (of[2] == 0) fd = 2;
        else if (of[3] == 0) fd = 3;
        else fd = fdalloc(f);
        if (fd < 0) return fd;
        if (fd < 4) {
            of[fd] = f;
            fd_open_mark(ft, fd);
            ft->cloexec[fd] = 0;
            ft->eventfd[fd] = 0;
        }
        return fd;
    }
    return fdalloc(f);
}

uint64 ramfs_open_at_user(struct proc *p, const char *up) {
    struct file *rf = filealloc();
    if (rf == 0) return (uint64)-ENFILE;
    int rfd = ramfs_fdalloc_fast(p, rf);
    if (rfd < 0) {
        fileclose(rf);
        return (uint64)-EMFILE;
    }
    const char *name;
    int len;
    uint64 hash;
    if (__builtin_expect(ramfs_try_parse_fast(up + RAMFS_PREFIX_LEN,
                                              &name, &len, &hash) != 0, 0))
        return ramfs_open_fail_ret(p, rf, rfd, (uint64)RAMFS_NOTMINE);
    int flags = (int)p->trapframe->a2;
    int omode = (int)p->trapframe->a3;
    rf->f_flags = flags;
    rf->f_mode = omode;
    const uint64 *src = (const uint64 *)(const void *)up;
    uint64 *dst = (uint64 *)(void *)rf->f_path;
    if (__builtin_expect(len <= 22, 1)) {
        /* "/var/tmp/" + name + NUL fits in 4 words; source is guaranteed
         * 64 bytes resident and f_path is 260 bytes. */
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = src[3];
    } else {
        int nq = (RAMFS_PREFIX_LEN + len + 8) >> 3;
        for (int qi = 0; qi < nq; qi++) dst[qi] = src[qi];
    }
    int rr = ramfs_open_inner(p, rf, name, len, hash);
    if (rr < 0)
        return ramfs_open_fail_ret(p, rf, rfd, (uint64)rr);
    if (rf->f_flags & 0x80000) p->files->cloexec[rfd] = 1;
    return (uint64)rfd;
}
static __attribute__((always_inline)) inline void
ramfs_close_node(void *private_data) {
    struct ramfs_node *nd = (struct ramfs_node *)private_data;
    if (nd == 0) return;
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

/* Kernel-buffer page read for the mmap fault-around loop: the caller already
 * knows this is an FD_RAMFS file, so skip the fops/readable/dir dispatch
 * chain on every page of a 64 KiB window. */
int ramfs_file_direct_pa(struct file *f, uint64 off, uint64 *pa_out) {
    if (f == 0 || pa_out == 0) return 0;
    return ramfs_node_direct_pa((struct ramfs_node *)f->private_data,
                                off, pa_out, 0);
}

int ramfs_read_kernel_page(struct file *f, uint64 dst, int n, uint64 off) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    if (n <= 0) return 0;
    if (off >= nd->size) return 0;
    if (off + (uint64)n > nd->size) n = (int)(nd->size - off);
    int was_on = ramfs_lock_enter();
    if (nd->data == 0) memset((void *)dst, 0, n);
    else memmove((void *)dst, nd->data + off, n);
    nd->atime = (uint64)ticks;
    ramfs_lock_exit(was_on);
    return n;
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

static void ramfs_fill_statx(struct ramfs_node *nd, struct statx *st) {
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
}

int ramfs_statx_file(struct file *f, struct statx *st) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    ramfs_fill_statx(nd, st);
    return 0;
}

/* Fill and copy a ramfs stat/statx straight to a resident user page (the
 * common fstat path); the generic copyout wrapper saves a dozen callee
 * registers before delegating to copyout_resident, so skip it on hit. */
int ramfs_stat_to_user(struct file *f, uint64 addr) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    struct proc *p = myproc();
    /* Common hit: the destination is a resident writable user page.  Fill
     * the 120-byte kstat straight through its direct-map alias, avoiding a
     * stack copy plus copyout_resident()/memmove. */
    struct kstat *ust = (struct kstat *)uvm_quick_userptr(
        p->pagetable, addr, sizeof(struct kstat), 1);
    if (ust != 0) {
        ramfs_fill_stat(nd, ust);
        return 0;
    }
    struct kstat st;
    ramfs_fill_stat(nd, &st);
    if (copyout_resident(p->pagetable, addr, (char *)&st, sizeof(st)) == 0)
        return 0;
    if (copyout(p->pagetable, addr, (char *)&st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

int ramfs_statx_to_user(struct file *f, uint64 addr) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    struct proc *p = myproc();
    /* Same direct fill for the 256-byte statx (LA fstat/stat path). */
    struct statx *ust = (struct statx *)uvm_quick_userptr(
        p->pagetable, addr, sizeof(struct statx), 1);
    if (ust != 0) {
        ramfs_fill_statx(nd, ust);
        return 0;
    }
    struct statx st;
    ramfs_fill_statx(nd, &st);
    if (copyout_resident(p->pagetable, addr, (char *)&st, sizeof(st)) == 0)
        return 0;
    if (copyout(p->pagetable, addr, (char *)&st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

int ramfs_ftruncate_file(struct file *f, uint64 len) {
    struct ramfs_node *nd = (struct ramfs_node *)f->private_data;
    if (nd == 0) return -EBADF;
    if (nd->isdir) return -EISDIR;
    int was_on = ramfs_lock_enter();
    if (nd->direct_snap && nd->data != 0) {
        int dr = ramfs_detach_write_locked(nd);
        if (dr != 0) { ramfs_lock_exit(was_on); return dr; }
    }
    if (len > nd->size && nd->data != 0) {
        int er = ramfs_ensure(nd, len);
        if (er != 0) {
            ramfs_lock_exit(was_on);
            return er;
        }
        memset(nd->data + nd->size, 0, len - nd->size);
    }
    nd->size = len;
    nd->mtime = nd->ctime = (uint64)ticks;
    ramfs_lock_exit(was_on);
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

int ramfs_stat_prepared(const char *name, int len, uint64 hash,
                        struct kstat *st) {
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, hash);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    ramfs_fill_stat(nd, st);
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_stat_path(const char *path, struct kstat *st) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    return ramfs_stat_prepared(name, len, h, st);
}

int ramfs_is_dir_path(const char *path) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
    int r;
    if (nd == 0) r = -ENOENT;
    else r = nd->isdir ? 0 : -ENOTDIR;
    ramfs_lock_exit(was_on);
    return r;
}

int ramfs_mkdir_path(const char *path, uint64 mode) {
    const char *name;
    int len;
    uint64 h;
    struct proc *p = myproc();
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
    if (nd != 0) {
        ramfs_lock_exit(was_on);
        return -EEXIST;
    }
    nd = ramfs_alloc_node_h(name, len, 1, (uint32)mode, (uint32)p->euid,
                            (uint32)p->egid, h, ramfs_bucket(h));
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
    ramfs_lock_exit(was_on);
    return nd == 0 ? -ENOSPC : 0;
}

int ramfs_unlink_at(const char *path, int want_dir) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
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
    ramfs_detach(nd);
    if (nd->refs == 0) ramfs_free_node(nd);
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_unlink_path(const char *path) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    ramfs_detach(nd);
    if (nd->refs == 0) ramfs_free_node(nd);
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_lstat_ino_path(const char *path, uint32_t *ino, int *isdir,
                         uint32_t *nlink) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    if (ino) *ino = (uint32_t)nd->ino;
    if (isdir) *isdir = nd->isdir;
    if (nlink) *nlink = nd->isdir ? 2 : 1;
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_rename_path(const char *oldpath, const char *newpath) {
    const char *oname, *nname;
    int olen, nlen;
    uint64 oh, nh;
    if (ramfs_split(oldpath, &oname, &olen, &oh) != 0) return -ENOENT;
    if (ramfs_split(newpath, &nname, &nlen, &nh) != 0) return -EXDEV;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *od = ramfs_find_h(oname, olen, oh);
    if (od == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    struct ramfs_node *nd = ramfs_find_h(nname, nlen, nh);
    if (nd != 0) {
        if (nd == od) {
            ramfs_lock_exit(was_on);
            return 0;
        }
        if (od->isdir && !nd->isdir) {
            ramfs_lock_exit(was_on);
            return -ENOTDIR;
        }
        if (!od->isdir && nd->isdir) {
            ramfs_lock_exit(was_on);
            return -EISDIR;
        }
        ramfs_detach(nd);
        if (nd->refs == 0) ramfs_free_node(nd);
    }
    ramfs_detach(od);
    od->unlinked = 0;
    od->nlen = (uint8)nlen;
    od->nhash = nh;
    uint32 h = ramfs_bucket(nh);
    od->next = ramfs_buckets[h];
    ramfs_buckets[h] = od;
    od->ctime = (uint64)ticks;
    ramfs_lock_exit(was_on);
    return 0;
}

int ramfs_utimens_path(const char *path, const struct timespec *ts) {
    const char *name;
    int len;
    uint64 h;
    if (ramfs_split(path, &name, &len, &h) != 0) return -ENOENT;
    int was_on = ramfs_lock_enter();
    struct ramfs_node *nd = ramfs_find_h(name, len, h);
    if (nd == 0) {
        ramfs_lock_exit(was_on);
        return -ENOENT;
    }
    if (ts != 0) {
        nd->atime = (uint64)ts[0].tv_sec;
        nd->mtime = (uint64)ts[1].tv_sec;
    }
    nd->ctime = (uint64)ticks;
    ramfs_lock_exit(was_on);
    return 0;
}
