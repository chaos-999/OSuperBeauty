/* a15 io-zone probe counters (diagnostic only; syscall 463 dumps them). */
#ifndef IOZSTAT_H
#define IOZSTAT_H

#include <stdint.h>

/* a15: 1 = keep the r_time() phase timers (diagnostics only: each rdtime is
 * a CSR read and the probe build pays ~1 us per 1 KiB read for them).
 * 0 = plain event counters only. */
#ifndef IOZ_PROBE
#define IOZ_PROBE 0
#endif

#if IOZ_PROBE
#include "platform.h"
#define IOZ_RT() r_time()
#else
#define IOZ_RT() 0ULL
#endif

/* Compile-time-gated counter bump: with IOZ_PROBE 0 the whole statement is
 * folded away, so the delivered kernel pays nothing for the probe. */
#define IOZ_ADD(f, v) do { if (IOZ_PROBE) ioz_st.f += (v); } while (0)

struct ioz_stats {
    uint64_t b68_read_call;
    uint64_t b68_hit;          /* served from the window, no refill */
    uint64_t b68_fill_pages;   /* 64 KiB page refilled through ext4_fread */
    uint64_t b68_zero_pages;   /* page past EOF, zero filled (no device read) */
    uint64_t b68_fallback;     /* b68 returned 0 -> direct ext4 path */
    uint64_t b68_fb_outside;   /* fallback: offset outside the window */
    uint64_t b68_fb_busy;      /* fallback: slot busy in this process */
    uint64_t b68_fb_noslot;    /* fallback: no free slot */
    uint64_t b68_evict;        /* slot recycled for another inode */
    uint64_t b68_slides;
    uint64_t b68_flush_pages;
    uint64_t b68_read_bytes;   /* bytes delivered out of the window */
    uint64_t blk_get;          /* bcache lookups */
    uint64_t blk_hit;          /* BC_UPTODATE -> RAM */
    uint64_t blk_miss;         /* device read required */
    uint64_t dev_read_calls;   /* ext4_bdif_bread() calls */
    uint64_t dev_read_blocks;  /* logical blocks read from the device */
    uint64_t dev_write_calls;
    uint64_t dev_write_blocks;
    uint64_t fread_calls;
    uint64_t fread_bytes;
    uint64_t dev_read_ticks;   /* r_time() ticks inside bread+bwrite */
    uint64_t dev_write_ticks;
    uint64_t b68_fill_ticks;   /* ticks inside b68_fill_page */
    uint64_t read_sys_calls;   /* vfs_ext_read() calls */
    uint64_t read_whole_ticks; /* ticks inside vfs_ext_read() */
    uint64_t read_b68_ticks;   /* ticks inside b68_read() */
    uint64_t read_copy_ticks;  /* ticks of the copyout loop */
    uint64_t read_fb_ticks;    /* ticks of the ext4 fallback path */
    uint64_t read_pf_ticks;    /* user_prefault inside b68_read */
    uint64_t read_flush_ticks; /* b68_flush_inode() at read entry */
    uint64_t read_alloc_ticks; /* b68_alloc + b68_wait_idle */
    uint64_t read_prep_ticks;  /* b68_prepare */
    uint64_t sysread_all_ticks;/* whole sys_read body */
    uint64_t sysread_pre_ticks;/* argfd/argcnt part of sys_read */
};

extern struct ioz_stats ioz_st;

#endif
