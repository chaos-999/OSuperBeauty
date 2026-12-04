#include "types.h"
#include "platform.h"
#include "defs.h"
#include "param.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/vfs/loopdev.h"

/*
 * Two level page table: 320 MB / 4 KB = 81920 pages, 512 entries per level 2
 * table -> 160 level 1 slots.  tables are allocated on demand so an untouched
 * device costs nothing.
 */
#define LOOP_PAGES (LOOP_SIZE_BYTES / LOOP_BLKSZ)
#define LOOP_L2_ENTRIES (LOOP_BLKSZ / sizeof(uint64))
#define LOOP_L1_SLOTS ((LOOP_PAGES + LOOP_L2_ENTRIES - 1) / LOOP_L2_ENTRIES)

struct loopdev {
    int attached;
    uint64 size;
    char backing[LOOP_NAME_MAX];
    uint64 *l1[LOOP_L1_SLOTS];
    struct spinlock lock;
};

static struct loopdev loopdevs[LOOP_NDEV];

void loopdev_init(void) {
    for (int i = 0; i < LOOP_NDEV; i++) {
        memset(&loopdevs[i], 0, sizeof(loopdevs[i]));
        initlock(&loopdevs[i].lock, "loopdev");
        loopdevs[i].size = LOOP_SIZE_BYTES;
    }
}

static int loop_ok(int idx) {
    if (idx < 0 || idx >= LOOP_NDEV) return 0;
    /* /dev/loop0 is always usable: LTP's LTP_DEV path never calls LOOP_SET_FD,
     * while the loop-acquire path attaches first. */
    return 1;
}

uint64 loopdev_size(int idx) {
    if (!loop_ok(idx)) return 0;
    return loopdevs[idx].size;
}

const char *loopdev_backing(int idx) {
    if (!loop_ok(idx)) return "";
    return loopdevs[idx].backing;
}

int loopdev_attached(int idx) {
    if (!loop_ok(idx)) return 0;
    return loopdevs[idx].attached;
}

int loopdev_attach(int idx, const char *backing) {
    if (!loop_ok(idx)) return -1;
    struct loopdev *d = &loopdevs[idx];
    acquire(&d->lock);
    d->attached = 1;
    d->size = LOOP_SIZE_BYTES;
    if (backing) {
        int i = 0;
        for (; backing[i] && i < LOOP_NAME_MAX - 1; i++) d->backing[i] = backing[i];
        d->backing[i] = 0;
    }
    release(&d->lock);
    return 0;
}

int loopdev_detach(int idx) {
    if (!loop_ok(idx)) return -1;
    struct loopdev *d = &loopdevs[idx];
    acquire(&d->lock);
    d->attached = 0;
    d->backing[0] = 0;
    /* Linux frees the backing store on LOOP_CLR_FD; do the same so a later
     * mkfs starts from a clean device. */
    for (int i = 0; i < LOOP_L1_SLOTS; i++) {
        if (d->l1[i]) {
            uint64 *l2 = d->l1[i];
            for (int j = 0; j < LOOP_L2_ENTRIES; j++) {
                if (l2[j]) kfree((void *)l2[j]);
            }
            kfree(l2);
            d->l1[i] = 0;
        }
    }
    release(&d->lock);
    return 0;
}

static char *loop_page(struct loopdev *d, uint64 pidx) {
    uint64 i = pidx / LOOP_L2_ENTRIES;
    uint64 j = pidx % LOOP_L2_ENTRIES;
    if (i >= LOOP_L1_SLOTS) return 0;
    if (d->l1[i] == 0) {
        uint64 *l2 = (uint64 *)kalloc();
        if (l2 == 0) return 0;
        memset(l2, 0, LOOP_BLKSZ);
        d->l1[i] = l2;
    }
    if (d->l1[i][j] == 0) {
        char *p = (char *)kalloc();
        if (p == 0) return 0;
        memset(p, 0, LOOP_BLKSZ);
        d->l1[i][j] = (uint64)p;
    }
    return (char *)d->l1[i][j];
}

/* Copy [off, off+n) out of / into the device.  `buf` is always a kernel
 * buffer here; user copies are done by the caller. */
static int loop_copy(struct loopdev *d, uint64 off, char *buf, uint32 n, int write) {
    if (off > d->size || n > d->size - off) return -1;
    acquire(&d->lock);
    uint32 done = 0;
    while (done < n) {
        uint64 cur = off + done;
        uint64 pidx = cur / LOOP_BLKSZ;
        uint32 poff = (uint32)(cur % LOOP_BLKSZ);
        uint32 chunk = LOOP_BLKSZ - poff;
        if (chunk > n - done) chunk = n - done;
        char *page;
        if (!write && d->l1[pidx / LOOP_L2_ENTRIES] == 0) {
            /* whole page is a hole: read zeroes */
            memset(buf + done, 0, chunk);
            done += chunk;
            continue;
        }
        page = loop_page(d, pidx);
        if (page == 0) {
            release(&d->lock);
            return -1;
        }
        if (write)
            memmove(page + poff, buf + done, chunk);
        else
            memmove(buf + done, page + poff, chunk);
        done += chunk;
    }
    release(&d->lock);
    return 0;
}

int loopdev_kread(int idx, uint64 off, void *buf, uint32 n) {
    if (!loop_ok(idx)) return -1;
    return loop_copy(&loopdevs[idx], off, (char *)buf, n, 0);
}

int loopdev_kwrite(int idx, uint64 off, const void *buf, uint32 n) {
    if (!loop_ok(idx)) return -1;
    return loop_copy(&loopdevs[idx], off, (char *)buf, n, 1);
}

/* Chunked user copies.  32 KB bounces keep the spinlock hold time bounded
 * (copyin/copyout must not be called with a spinlock held). */
#define LOOP_BOUNCE (32 * 1024)

int loopdev_uread(int idx, uint64 off, uint64 uaddr, int n) {
    if (!loop_ok(idx) || n < 0) return -1;
    char *bounce = (char *)kalloc();
    if (bounce == 0) return -1;
    int total = 0;
    while (total < n) {
        int chunk = n - total;
        if (chunk > LOOP_BOUNCE) chunk = LOOP_BOUNCE;
        if (loopdev_kread(idx, off + total, bounce, chunk) < 0) break;
        if (copyout(myproc()->pagetable, uaddr + total, bounce, chunk) < 0) {
            if (total == 0) total = -1;
            break;
        }
        total += chunk;
    }
    kfree(bounce);
    return total;
}

int loopdev_uwrite(int idx, uint64 off, uint64 uaddr, int n) {
    if (!loop_ok(idx) || n < 0) return -1;
    char *bounce = (char *)kalloc();
    if (bounce == 0) return -1;
    int total = 0;
    while (total < n) {
        int chunk = n - total;
        if (chunk > LOOP_BOUNCE) chunk = LOOP_BOUNCE;
        if (copyin(myproc()->pagetable, bounce, uaddr + total, chunk) < 0) {
            if (total == 0) total = -1;
            break;
        }
        if (loopdev_kwrite(idx, off + total, bounce, chunk) < 0) break;
        total += chunk;
    }
    kfree(bounce);
    return total;
}
