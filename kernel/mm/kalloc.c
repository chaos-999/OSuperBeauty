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
    if (is_zero_page(pa)) return;
    acquire(&page_ref_lock);
    page_ref[pref_idx(pa)]++;
    release(&page_ref_lock);
}
void page_ref_inc_many(uint64 *pas, int n) {
    if (n <= 0) return;
    acquire(&page_ref_lock);
    for (int i = 0; i < n; i++) {
        uint64 pa = pas[i];
        if (!is_zero_page(pa)) page_ref[pref_idx(pa)]++;
    }
    release(&page_ref_lock);
}
#ifdef LOONGARCH
void page_ref_set_block(void *base, int npages) {
    uint64 pa = (uint64)base;
    acquire(&page_ref_lock);
    for (int i = 0; i < npages; i++) {
        page_ref[pref_idx(pa + (uint64)i * PGSIZE)] = 0x4000;
    }
    release(&page_ref_lock);
}
void page_ref_clear_block(void *base, int npages) {
    uint64 pa = (uint64)base;
    acquire(&page_ref_lock);
    for (int i = 0; i < npages; i++) {
        page_ref[pref_idx(pa + (uint64)i * PGSIZE)] = 0;
    }
    release(&page_ref_lock);
}
#endif
int page_ref_dec(uint64 pa) {
    /* The shared zero page is never released; report it as still referenced. */
    if (is_zero_page(pa)) return 1;
    acquire(&page_ref_lock);
    int v = --page_ref[pref_idx(pa)];
    release(&page_ref_lock);
    return v;
}

/*
 * v21.47: the shared read-only zero page.
 *
 * Linux backs a hole in a read-only tmpfs mapping with one global zero page
 * (empty_zero_page).  We allocated a private page per fault instead, so a
 * large read-only mapping of a zero-filled file (lmbench's lat_pagefault
 * maps the 645 MiB /var/tmp/XXX) ran the 1 GiB guest out of memory, kalloc()
 * failed, and the fault path delivered SIGSEGV -- the benchmark then
 * measured garbage (a *negative* "Pagefaults" number, scored 0.0).
 *
 * The page is mapped read-only, so nothing can write into it; every free
 * path goes through page_ref_dec() and the increment/decrement are both
 * ignored for this page, so no unmap can ever release it.
 */
static uint64 zero_page_phys;

void zero_page_init(void) {
    void *z = kalloc();
    if (z == NULL) return;
    memset(z, 0, PGSIZE);
    zero_page_phys = PTE2PA(PA2PTE((uint64)z));
}

uint64 zero_page_pa(void) { return zero_page_phys; }

int is_zero_page(uint64 pa) {
    if (zero_page_phys == 0) return 0;
    return (PTE2PA(PA2PTE(pa)) == zero_page_phys);
}

// Initialize memory allocator using buddy system
void kinit() {
    initlock(&page_ref_lock, "page_ref");
    buddy_init();
    zero_page_init();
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

/* v2208: drop page references for a batch of user pages and free those
 * whose refcount reached zero, taking page_ref_lock once and paying kfree
 * per page.  Called from uvmunmap() for contiguous unmaps (brk shrink,
 * munmap, process teardown) instead of locking per page. */
void kfree_phys_many(uint64 *pas, int n)
{
    uint64 freeps[32];
    int nf = 0;
    if (n <= 0) return;
    acquire(&page_ref_lock);
    for (int i = 0; i < n; i++) {
        uint64 pa = pas[i];
        if (is_zero_page(pa)) continue;
        int v = --page_ref[pref_idx(pa)];
        if (v == 0) freeps[nf++] = pa;
    }
    release(&page_ref_lock);
    for (int i = 0; i < nf; i++) {
        uint64 pv = freeps[i];
#ifdef LOONGARCH
        pv |= DMWIN_MASK;
#endif
        kfree((void *)pv);
    }
}

// Allocate variable size memory
void *kmalloc(uint64 size) { return buddy_kalloc(size); }
/* Non-zeroing block: only for callers that overwrite or never read it. */
void *kmalloc_nz(uint64 size) { return buddy_kalloc_nz(size); }
/* v2225: batch of zeroed one-page blocks with one page_ref_lock. */
int kalloc_batch(int n, void **out)
{
    int got = buddy_kalloc_batch(n, out);
    if (got > 0) {
        acquire(&page_ref_lock);
        for (int i = 0; i < got; i++)
            page_ref[pref_idx((uint64)out[i])] = 1;
        release(&page_ref_lock);
    }
    return got;
}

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