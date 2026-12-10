// Physical memory allocator, now using buddy allocator
// Provides compatibility interface for existing kernel code

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include <lock/lock.h>
#include "platform.h"
#include "defs.h"
#include "buddy.h"

/* COW page references: one entry per physical page (1G / 4K max). */
#define MAX_PHYS_PAGES (1UL << 20)
static unsigned short page_ref[MAX_PHYS_PAGES];
static struct spinlock page_ref_lock;

static inline uint64 pref_idx(uint64 pa) {
#ifdef LOONGARCH
    pa &= PAMASK;
#endif
    return (pa >> PGSHIFT) & (MAX_PHYS_PAGES - 1);
}
int page_ref_get(uint64 pa) {
    acquire(&page_ref_lock);
    int v = page_ref[pref_idx(pa)];
    release(&page_ref_lock);
    return v;
}
void page_ref_inc(uint64 pa) {
    acquire(&page_ref_lock);
    page_ref[pref_idx(pa)]++;
    release(&page_ref_lock);
}
int page_ref_dec(uint64 pa) {
    acquire(&page_ref_lock);
    int v = --page_ref[pref_idx(pa)];
    release(&page_ref_lock);
    return v;
}

// Initialize memory allocator using buddy system
void kinit() {
    initlock(&page_ref_lock, "page_ref");
    buddy_init();
}

// Allocate one page of physical memory using buddy allocator
void *kalloc(void) {
    void *r = buddy_kalloc(PGSIZE);
    if (r) {
        acquire(&page_ref_lock);
        page_ref[pref_idx((uint64)r)] = 1;
        release(&page_ref_lock);
    }
    return r;
}

// Free memory using buddy allocator
void kfree(void *pa) {
    if (!pa) return;

    /*
     * Filling the page with junk catches dangling references, but it is a
     * 4 KiB memset on every single kfree() -- and kalloc() zeroes the page
     * again on reuse anyway.  Under emulation that memset is a measurable
     * part of munmap(), brk() shrink and exit() address-space teardown
     * (libcbench b_malloc_big1 frees 20008 pages in one brk shrink: 14 ms
     * of the 40 ms).  Off by default; turn it on when hunting a UAF.
     */
#ifndef KALLOC_DEBUG_JUNK
#define KALLOC_DEBUG_JUNK 0
#endif
#if KALLOC_DEBUG_JUNK
    memset(pa, 1, PGSIZE);
#endif
    buddy_kfree(pa);
}

// Allocate variable size memory
void *kmalloc(uint64 size) { return buddy_kalloc(size); }
/* Non-zeroing block: only for callers that overwrite or never read it. */
void *kmalloc_nz(uint64 size) { return buddy_kalloc_nz(size); }
/* Non-zeroing page: for callers that overwrite it before any user access. */
void *kalloc_nz(void) {
    void *r = buddy_kalloc_nz(PGSIZE);
    if (r) {
        acquire(&page_ref_lock);
        page_ref[pref_idx((uint64)r)] = 1;
        release(&page_ref_lock);
    }
    return r;
}

// Allocate cleared memory
void *kcalloc(uint n, uint64 size) {
    if (n == 0 || size == 0) return 0;

    // Check for overflow
    if (size != 0 && n > ((uint64)-1) / size) {
        return 0;
    }

    uint64 total = n * size;
    void *ptr = buddy_kalloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}