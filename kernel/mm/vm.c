#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "platform.h"
#include "defs.h"
#include <fs/vfs/fs.h>
#include "fs/ramfs.h"
#include <mem.h>
#ifdef LOONGARCH
#include <dev/pci/pci.h>
#endif

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;
struct uvm_pt_cache_entry uvm_pt_cache[2];
struct uvm_str64_cache_entry uvm_str64_cache[4];
struct uvm_str64_page_entry uvm_str64_last_page;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[];  // trampoline.S


#ifdef LOONGARCH
/* LA huge-TLB metadata shared with kernel/trap/la/tlbrefill.S. */
volatile uint64 la_h_code_va;
volatile uint64 la_h_code_span;
volatile uint64 la_h_code_limit;
volatile uint64 la_h_code_n;
volatile uint64 la_h_code_rng[LA_MAX_CODE_WIN * 2];
volatile uint64 la_h_code_elo0[LA_MAX_CODE_WIN];
volatile uint64 la_h_code_elo1[LA_MAX_CODE_WIN];
volatile uint64 la_h_code_ps[LA_MAX_CODE_WIN];
volatile uint64 la_h_data_va;
volatile uint64 la_h_data_limit;
volatile uint64 la_h_data_elo;
volatile int la_h_cur_gen;

static uint64 la_gen_next = 1;

static inline void la_inv_g_all(void) {
    asm volatile("invtlb 0x2,$zero,$zero" : : : "memory");
}
static inline void la_inv_asid(uint32 asid) {
    asm volatile("invtlb 0x4,%0,$zero" : : "r"(asid) : "memory");
}

struct la_mm *la_mm_alloc(void) {
    struct la_mm *m = (struct la_mm *)kmalloc(sizeof(struct la_mm));
    if (!m) return 0;
    m->refcnt = 1;
    m->img = 0;
    m->dblock = 0;
    m->dheap_va = 0;
    m->dheap_disabled = 0;
    m->dheap_mapped = 0;
    return m;
}

struct la_image *la_image_alloc(void) {
    struct la_image *im = (struct la_image *)kmalloc(sizeof(struct la_image));
    if (!im) return 0;
    im->gen = la_gen_next++;
    im->refcnt = 1;
    im->code_ok = 0;
    im->code_n = 0;
    im->code_va = 0;
    im->code_span = 0;
    im->code_loadmask = 0;
    im->code_trim_mask = 0;
    for (int i = 0; i < LA_MAX_CODE_WIN; i++) {
        im->code_va_arr[i] = 0;
        im->code_size[i] = 0; im->code_mem[i] = 0;
        im->code_elo0[i] = 0; im->code_elo1[i] = 0; im->code_ps[i] = 0;
    }
    return im;
}

void la_image_put(struct la_image *im) {
    if (!im) return;
    if (--im->refcnt > 0) return;
    for (int i = 0; i < LA_MAX_CODE_WIN; i++) {
        if (im->code_mem[i]) {
            page_ref_clear_block((void *)im->code_mem[i], (int)(im->code_size[i] / PGSIZE));
            kfree((void *)im->code_mem[i]);
        }
    }
    kfree(im);
}

static void la_dblock_free(struct la_dblock *db) {
    if (!db) return;
    if (db->mem) {
        page_ref_clear_block((void *)db->mem, (int)(LA_DBLOCK_SIZE / PGSIZE));
        kfree((void *)db->mem);
    }
    kfree(db);
}

static struct la_dblock *la_dblock_alloc(uint64 va) {
    struct la_dblock *db = (struct la_dblock *)kmalloc(sizeof(struct la_dblock));
    if (!db) return 0;
    db->mem = (uint64)kmalloc(LA_DBLOCK_SIZE);
    if (!db->mem) { kfree(db); return 0; }
    db->va = va;
    page_ref_set_block((void *)db->mem, (int)(LA_DBLOCK_SIZE / PGSIZE));
    return db;
}

void la_mm_put(struct la_mm *m) {
    if (!m) return;
    if (--m->refcnt > 0) return;
    if (m->img) la_image_put(m->img);
    if (m->dblock) la_dblock_free(m->dblock);
    kfree(m);
}

/* Called for non-CLONE_VM fork: new address space sharing code image,
 * private copy of the heap huge block (if any). */
struct la_mm *la_mm_fork(struct la_mm *old) {
    struct la_mm *m = la_mm_alloc();
    if (!m) return 0;
    if (!old) return m;
    m->img = old->img;
    if (m->img) m->img->refcnt++;
    m->dheap_va = old->dheap_va;
    m->dheap_disabled = old->dheap_disabled;
    if (old->dblock) {
        /* The parent block is fully initialized (its create path zeroes the
         * whole 128 KiB), and we overwrite every byte from it, so allocate
         * the child copy non-zeroed instead of paying a 128 KiB memset. */
        struct la_dblock *db = (struct la_dblock *)kmalloc(sizeof(struct la_dblock));
        if (!db) { la_mm_put(m); return 0; }
        db->mem = (uint64)kmalloc_nz(LA_DBLOCK_SIZE);
        if (!db->mem) { kfree(db); la_mm_put(m); return 0; }
        db->va = old->dblock->va;
        page_ref_set_block((void *)db->mem, (int)(LA_DBLOCK_SIZE / PGSIZE));
        memmove((void *)db->mem, (void *)old->dblock->mem, LA_DBLOCK_SIZE);
        m->dblock = db;
    }
    return m;
}

/* Update the handler-visible globals for the process about to run. */
void la_mm_sync(struct proc *p) {
    struct la_mm *m = (p && p->lamm) ? p->lamm : 0;
    struct la_image *im = m ? m->img : 0;
    int gen = im ? (int)im->gen : 0;
    if (gen != la_h_cur_gen) {
        la_inv_g_all();
        la_h_cur_gen = gen;
    }
    /* Single-hart: these globals are only written here, so skip the rewrite
     * when every input that determines them is unchanged (context switches
     * between threads of the same image, and the many brk() calls of one
     * process). */
    struct la_dblock *db = (m && !m->dheap_disabled) ? m->dblock : 0;
    int code_on = (im && im->code_ok && im->code_n > 0) ? 1 : 0;
    uint32 lm = code_on ? im->code_loadmask : 0;
    uint32 tm = code_on ? im->code_trim_mask : 0;
    int cn = code_on ? im->code_n : 0;
    int data_on = (db && p->sz >= db->va + LA_DBLOCK_SIZE) ? 1 : 0;
    /*
     * Cache the code-window and data-window exposure separately: forked
     * processes of one image share the code windows (same im/gen/masks)
     * but own private dblocks, so the old combined key missed on every
     * context switch and rewrote all code-range entries for nothing.
     */
    static int s_cvalid, s_code_on, s_cn;
    static uint32 s_cgen, s_lm, s_tm;
    static struct la_image *s_cim;
    static int s_dvalid, s_data_on;
    static struct la_dblock *s_ddb;
    int code_same = s_cvalid && s_cgen == (uint32)gen && s_code_on == code_on &&
                    s_cim == im && s_lm == lm && s_tm == tm && s_cn == cn;
    int data_same = s_dvalid && s_ddb == db && s_data_on == data_on;
    if (code_same && data_same)
        return;
    if (!code_same) {
    s_cvalid = 1; s_cgen = (uint32)gen; s_code_on = code_on;
    s_cim = im; s_lm = lm; s_tm = tm; s_cn = cn;
    if (code_on) {
        /* v2321: only expose code windows whose file pages have been
         * populated (lazy code-window loading).  Kept sorted by VA; the
         * TLB refill asm scans start[]/end[] for the matching window. */
        int n = 0;
        for (int i = 0; i < im->code_n && i < LA_MAX_CODE_WIN; i++) {
            if (!(im->code_loadmask & (1u << i))) continue;
            if (im->code_trim_mask & (1u << i)) continue;
            la_h_code_rng[n * 2] = im->code_va_arr[i];
            la_h_code_rng[n * 2 + 1] = im->code_va_arr[i] + im->code_size[i];
            la_h_code_elo0[n] = im->code_elo0[i];
            la_h_code_elo1[n] = im->code_elo1[i];
            la_h_code_ps[n] = im->code_ps[i];
            n++;
        }
        if (n > 0) {
            la_h_code_va = la_h_code_rng[0];
            la_h_code_limit = la_h_code_rng[(n - 1) * 2 + 1];
            la_h_code_span = la_h_code_limit - la_h_code_va;
            la_h_code_n = (uint64)n;
        } else {
            la_h_code_va = 0;
            la_h_code_span = 0;
            la_h_code_limit = 0;
            la_h_code_n = 0;
        }
    } else {
        la_h_code_va = 0;
        la_h_code_span = 0;
        la_h_code_limit = 0;
        la_h_code_n = 0;
    }
    }
    if (!data_same) {
        s_dvalid = 1; s_ddb = db; s_data_on = data_on;
        if (data_on) {
            la_h_data_va = db->va;
            la_h_data_limit = db->va + LA_DBLOCK_SIZE;
            la_h_data_elo = PA2PTE(db->mem) | PTE_V | PTE_PLV | PTE_MAT | PTE_D;
        } else {
            la_h_data_va = 0;
            la_h_data_limit = 0;
            la_h_data_elo = 0;
        }
    }
}

static int la_vm_perm_wr(void) {
    return PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
}

/* Convert a PAGE in the heap huge window to the block (first use).  Any
 * existing pages in the window are copied into the block so walkaddr and
 * user mappings stay coherent. */
static int la_dblock_create(struct proc *p, struct la_mm *m, uint64 va) {
    uint64 base = m->dheap_va;
    /* v2321: if lazy ELF pages live inside the first 128K heap window,
     * materialize them before the block copies/fills the window so their
     * file content is not lost to the huge data TLB. */
    if (p->eximg && p->heap_start > base) {
        uint64 pe = base + LA_DBLOCK_SIZE;
        if (pe > p->heap_start) pe = p->heap_start;
        if (pe > base) exec_img_prepare_range(p, base, pe - base);
    }
    struct la_dblock *db = la_dblock_alloc(base);
    if (!db) return -1;
    for (uint64 a = base; a < base + LA_DBLOCK_SIZE; a += PGSIZE) {
        pte_t *pte = walk(p->pagetable, a, 0);
        if (!pte || (*pte & PTE_V) == 0) continue;
        if (PTE_FLAGS(*pte) == PTE_V) continue; /* not a leaf */
        uint64 opa = PTE2PA(*pte);
        uint64 off = a - base;
        if (!is_zero_page(opa)) {
            uint64 oldva = opa | DMWIN_MASK;
            memmove((void *)(db->mem + off), (void *)oldva, PGSIZE);
            if (page_ref_dec(opa) == 0) kfree((void *)oldva);
        }
        uint64 flags = PTE_FLAGS(*pte);
        if (flags & PTE_COW) {
            flags = (flags & ~PTE_COW) | PTE_W | PTE_D;
        }
        *pte = PA2PTE(db->mem + off) | flags;
    }
    m->dblock = db;
    (void)va;
    la_inv_asid((uint32)p->asid);
    return 0;
}

static void la_dblock_map_all(struct proc *p, struct la_mm *m) {
    struct la_dblock *db = m->dblock;
    if (!db || m->dheap_mapped) return;
    int all = 1;
    pte_t *l0 = 0;
    uint64 w0 = db->va, w1 = db->va + LA_DBLOCK_SIZE;
    for (uint64 a = w0; a < w1; a += PGSIZE) {
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(p->pagetable, a, 1);
            if (!pte) { all = 0; l0 = 0; continue; }
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) continue;
        uint64 off = a - w0;
        *pte = PA2PTE(db->mem + off) | la_vm_perm_wr() | PTE_V;
    }
    if (all) m->dheap_mapped = 1;
}

/* Called after p->sz grows/shrinks or on fault to enable data huge. */
void la_mm_after_sz(struct proc *p) {
    if (!p || !p->lamm) return;
    struct la_mm *m = p->lamm;
    if (m->dblock && !m->dheap_disabled &&
        p->sz >= m->dblock->va + LA_DBLOCK_SIZE) {
        la_dblock_map_all(p, m);
    }
    if (myproc() == p) la_mm_sync(p);
}

/* Called from the heap fault path.  Returns 1 if handled/mapped, 0 if the
 * address is outside the heap huge window or huge is disabled, -1 on OOM. */
int la_dblock_ensure(struct proc *p, uint64 va) {
    if (!p || !p->lamm) return 0;
    struct la_mm *m = p->lamm;
    if (!m->dheap_va || m->dheap_disabled) return 0;
    va = PGROUNDDOWN(va);
    if (va < m->dheap_va || va >= m->dheap_va + LA_DBLOCK_SIZE) return 0;
    if (!m->dblock) {
        if (la_dblock_create(p, m, va) < 0) return -1;
    }
    struct la_dblock *db = m->dblock;
    uint64 off = va - db->va;
    pte_t *pte = walk(p->pagetable, va, 1);
    if (!pte) return -1;
    if (!(*pte & PTE_V)) {
        *pte = PA2PTE(db->mem + off) | la_vm_perm_wr() | PTE_V;
    }
    if (p->sz >= db->va + LA_DBLOCK_SIZE) {
        la_dblock_map_all(p, m);
    }
    if (myproc() == p) la_mm_sync(p);
    return 1;
}

void la_dblock_zero_range(struct proc *p, uint64 lo, uint64 hi) {
    if (!p || !p->lamm || !p->lamm->dblock) return;
    struct la_dblock *db = p->lamm->dblock;
    uint64 w0 = db->va, w1 = db->va + LA_DBLOCK_SIZE;
    if (lo < w1 && hi > w0) {
        p->lamm->dheap_disabled = 1;
        if (myproc() == p) {
            la_inv_asid((uint32)p->asid);
            la_mm_sync(p);
        }
    }
}

void la_huge_touch_range(struct proc *p, uint64 va, uint64 len) {
    if (!p || !p->lamm || len == 0) return;
    struct la_mm *m = p->lamm;
    uint64 end = va + len;
    if (end < va) end = ~0ULL;
    if (m->dheap_va) {
        uint64 w0 = m->dheap_va, w1 = m->dheap_va + LA_DBLOCK_SIZE;
        if (va < w1 && end > w0) {
            m->dheap_disabled = 1;
            if (myproc() == p) {
                la_inv_asid((uint32)p->asid);
                la_mm_sync(p);
            }
        }
    }
    if (m->img && m->img->code_ok) {
        uint64 c0 = m->img->code_va, c1 = c0 + m->img->code_span;
        if (va < c1 && end > c0) {
            m->img->code_ok = 0;
            la_inv_g_all();
            if (myproc() == p) la_mm_sync(p);
        }
    }
}


void la_fork_heap_fixup(struct proc *p, struct proc *np) {
    if (!np || !np->lamm || !np->lamm->dblock) return;
    struct la_dblock *cdb = np->lamm->dblock;
    uint64 base = cdb->va & ~((1UL << 21) - 1);
    int i0 = (int)((cdb->va - base) >> PGSHIFT);
    int npages = (int)(LA_DBLOCK_SIZE / PGSIZE);
    /* Remap child window pages to its private copy (writable).  The 128K
     * block is aligned inside one 2MB leaf table, so fetch that table once
     * instead of doing 32 four-level walks. */
    pte_t *cp = uvm_2m_pt_cached(np->pagetable, base);
    if (cp) {
        for (int i = 0; i < npages; i++) {
            pte_t *cpte = &cp[i0 + i];
            if (!(*cpte & PTE_V)) continue;
            if (PTE_FLAGS(*cpte) == PTE_V) continue;
            uint64 flags = PTE_FLAGS(*cpte);
            if (flags & PTE_COW) {
                flags = (flags & ~PTE_COW) | PTE_W | PTE_D;
            }
            *cpte = PA2PTE(cdb->mem + (uint64)i * PGSIZE) | flags;
        }
    }
    /* Parent no longer shares: restore its window PTEs to writable. */
    struct la_dblock *pdb = (p && p->lamm) ? p->lamm->dblock : 0;
    if (pdb && pdb->va == cdb->va) {
        pte_t *pp = uvm_2m_pt_cached(p->pagetable, base);
        if (pp) {
            for (int i = 0; i < npages; i++) {
                pte_t *ppte = &pp[i0 + i];
                if (!(*ppte & PTE_V)) continue;
                if (PTE_FLAGS(*ppte) == PTE_V) continue;
                uint64 flags = PTE_FLAGS(*ppte);
                if (flags & PTE_COW) {
                    flags = (flags & ~PTE_COW) | PTE_W | PTE_D;
                    *ppte = (*ppte & PAMASK) | flags;
                }
            }
        }
    }
}

void la_code_disable(struct proc *p) {
    if (!p || !p->lamm || !p->lamm->img) return;
    if (p->lamm->img->code_ok) {
        p->lamm->img->code_ok = 0;
        la_inv_g_all();
        if (myproc() == p) la_mm_sync(p);
    }
}
#endif

#ifdef LOONGARCH
void tlbinit(void) {
    asm volatile("invtlb  0x0,$zero,$zero");
    w_csr_stlbps(0xcU);
    w_csr_asid(0x0U);
    cur_asid = 0;
    w_csr_tlbrehi(0xcU);
}
#endif

// Make a direct-map page table for the kernel.
pagetable_t kvmmake(void) {
    pagetable_t kpgtbl;

    kpgtbl = (pagetable_t)kalloc();
    memset(kpgtbl, 0, PGSIZE);

#ifdef RISCV
    // uart registers
    kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

#ifndef VF2
    // virtio mmio disk interface (physical identity map; drivers use the
    // KDEV_BASE alias below)
    kvmmap(kpgtbl, VIRTIO0_PA, VIRTIO0_PA, PGSIZE, PTE_R | PTE_W);
#endif

    kvmmap(kpgtbl, CLINT, CLINT, 0x10000, PTE_R | PTE_W);

    // PLIC (physical identity map; plic.c uses the KDEV_BASE alias)
    kvmmap(kpgtbl, PLIC_PA, PLIC_PA, 0x400000, PTE_R | PTE_W);

    // map kernel text executable and read-only.
    kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

    // map kernel data and the physical RAM we'll make use of.
    kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext, PTE_R | PTE_W);

    // map the trampoline for trap entry/exit to
    // the highest virtual address in the kernel.
    kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

    // v21.14 non-KPTI: shared supervisor-only device alias window at
    // KDEV_BASE (root index 3).  The first 512 MiB of physical space are
    // mapped with 2 MiB leaves; proc_pagetable() installs this same level-1
    // page in every user page table.  Only PLIC/UART/virtio-mmio are touched
    // through it, and no user mapping may enter this window (uva_shadowed).
    {
        pagetable_t devl1 = (pagetable_t)kalloc();
        if (devl1 == 0) panic("kvmmake: devl1");
        memset(devl1, 0, PGSIZE);
        for (int i = 0; i < (int)(KDEV_SIZE >> 21); i++)
            devl1[i] = PA2PTE((uint64)i << 21) | PTE_R | PTE_W | PTE_V;
        kpgtbl[PX(2, KDEV_BASE)] = PA2PTE((uint64)devl1) | PTE_V;
    }

#elif defined(LOONGARCH)
    kvmmap(kpgtbl, ((uint64)etext) & (~(DMWIN_MASK)), (uint64)etext, PHYSTOP - (uint64)etext,
           PTE_R | PTE_W);
#endif

    // allocate and map a kernel stack for each process.
    proc_mapstacks(kpgtbl);

    return kpgtbl;
}

// Initialize the one kernel_pagetable
void kvminit(void) { kernel_pagetable = kvmmake(); }

// Switch h/w page table register to the kernel's page table,
// and enable paging.
void kvminithart() {
#ifdef RISCV
    // wait for any previous writes to the page table memory to finish.
    printf("kvminithart come here\n");
    sfence_vma();
    printf("kvminithart finish first sfence_vma\n");

    printf("Current stack pointer: %lx\n", r_sp());
    printf("etext: %lx, PHYSTOP: %lx\n", (uint64)etext, (uint64)PHYSTOP);

    w_satp(MAKE_SATP(kernel_pagetable));
    cur_satp = MAKE_SATP(kernel_pagetable);
    printf("kvminithart finish w_satp\n");

    // flush stale entries from the TLB.
    sfence_vma();
    printf("kvminithart finish second sfence_vma\n");
#endif
#ifdef LOONGARCH
#ifndef LA2K1000
    w_csr_pgdl((uint64)kernel_pagetable);
    cur_pgdl = (uint64)kernel_pagetable;
#else
    // LA2K1000: 硬件页表根必须使用物理地址
    w_csr_pgdl(VIRT2PHY((uint64)kernel_pagetable));
    cur_pgdl = VIRT2PHY((uint64)kernel_pagetable);
    w_csr_pgdh(VIRT2PHY((uint64)kernel_pagetable));
#endif
    // flush the tlb(tlbinit)
    tlbinit();

    w_csr_pwcl((PTEWIDTH << 30) | (DIR2WIDTH << 25) | (DIR2BASE << 20) | (DIR1WIDTH << 15) |
               (DIR1BASE << 10) | (PTWIDTH << 5) | (PTBASE << 0));
    w_csr_pwch((DIR4WIDTH << 18) | (DIR3WIDTH << 6) | (DIR3BASE << 0) | (PWCH_HPTW_EN << 24));

#endif
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *walk(pagetable_t pagetable, uint64 va, int alloc) {
    /* A user fault can carry any stval, including non-canonical addresses
     * produced by a bad stack pointer.  That must become SIGSEGV, never a
     * kernel panic (LTP clone04/fstatfs02 hit this). */
    if (va >= MAXVA) return 0;
    pagetable_t cache_root = pagetable;
    uint64 cache_base = va & ~(uint64)UVM_CHUNK_MASK;
    struct uvm_pt_cache_entry *ce = uvm_pt_cache;
    if (ce[0].pg == cache_root && ce[0].base == cache_base)
        return &ce[0].pt[PX(0, va)];
    if (ce[1].pg == cache_root && ce[1].base == cache_base)
        return &ce[1].pt[PX(0, va)];
#ifdef RISCV
    for (int level = 2; level > 0; level--) {
        pte_t *pte = &pagetable[PX(level, va)];
        if (*pte & PTE_V) {
            /*
             * v21.14: the device alias window (root index 3) is mapped
             * with 2 MiB leaves at level 1.  This kernel has no superpage
             * walker, so a non-table PTE here means "not a user mapping":
             * returning 0 prevents walk() from descending into device MMIO
             * (a wild user pointer in the alias window would otherwise make
             * walkaddr read PLIC registers as PTEs).
             */
            if (PTE_FLAGS(*pte) != PTE_V) return 0;
            pagetable = (pagetable_t)PTE2PA(*pte);
        } else {
            if (!alloc || (pagetable = (pde_t *)kalloc()) == 0) return 0;
            *pte = PA2PTE(pagetable) | PTE_V;
        }
    }
#elif defined(LOONGARCH)
    for (int level = 3; level > 0; level--) {
        pte_t *pte = &pagetable[PX(level, va)];
        if (*pte & PTE_V) {
            pagetable = (pagetable_t)(PTE2PA(*pte) | DMWIN_MASK);
        } else {
            if (!alloc || (pagetable = (pde_t *)kalloc()) == 0) {
                return 0;
            }

            *pte = PA2PTE(pagetable) | PTE_V;
        }
    }
#endif
    ce[1] = ce[0];
    ce[0].pg = cache_root;
    ce[0].base = cache_base;
    ce[0].pt = pagetable;
    return &pagetable[PX(0, va)];
}

pte_t *walk_device(pagetable_t pagetable, uint64 va, int alloc) {
#ifdef LOONGARCH
    for (int level = 3; level > 0; level--) {
        pte_t *pte = &pagetable[PX(level, va)];
        if (*pte & PTE_V) {
            pagetable = (pagetable_t)(PTE2PA(*pte) | DMWIN1_MASK);
        } else {
            if (!alloc || (pagetable = (pde_t *)kalloc()) == 0) {
                return 0;
            }

            *pte = PA2PTE(pagetable) | PTE_V | DMWIN1_MASK;
        }
    }
    return &pagetable[PX(0, va)];
#else
    // For RISC-V, return NULL as this function is not implemented
    return 0;
#endif
}

int mappages_device(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, uint64 perm) {
    uint64 a, last;
    pte_t *pte;

    if (size == 0) panic("mappages: size");

    a = PGROUNDDOWN(va);
    last = PGROUNDDOWN(va + size - 1);
    for (;;) {
        if ((pte = walk_device(pagetable, a, 1)) == 0) return -1;
        if (*pte & PTE_V) panic("mappages: remap");
        *pte = PA2PTE(pa) | perm | PTE_V;
        if (a == last) break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}

void pci_map(int bus, int dev, int func, void *pages) {
#ifdef LOONGARCH
    uint64 va = PCIE0_ECAM_V + ((bus << 16) | (dev << 11) | (func << 8));
    uint64 pa = PCIE0_ECAM + ((bus << 16) | (dev << 11) | (func << 8));
    mappages_device(kernel_pagetable, va, PGSIZE, pa, PTE_MAT | PTE_W | PTE_P | PTE_D);
    static int first = 0;
    if (!first) {
        va = PCIE0_MMIO_V;
        pa = PCIE0_MMIO;
        mappages(kernel_pagetable, va, 16 * PGSIZE, pa, PTE_MAT | PTE_W | PTE_P | PTE_D);
        first = 1;
    }
#endif
}

/*
 * v21.14 non-KPTI: address ranges reserved for the kernel in every user page
 * table.  The user half shares the kernel direct map at root index 2 and the
 * device alias window at root index 3, so a user VMA there would make
 * walk(..., 1) allocate into (or uvmunmap clear) the shared kernel subtrees.
 * All user mapping paths reject these ranges.
 */
int uva_shadowed(uint64 addr, uint64 len) {
#ifdef RISCV
    uint64 end;
    if (len == 0) return 0;
    end = addr + len;
    if (end < addr) return 1;
    if (addr < PHYSTOP && end > KERNBASE) return 1;
    if (addr < KDEV_TOP && end > KDEV_BASE) return 1;
#endif
    return 0;
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64 walkaddr(pagetable_t pagetable, uint64 va) {
    if (va >= MAXVA) return 0;
    /* v21.14: never resolve user pointers through the shared kernel windows. */
    if (uva_shadowed(va, 1)) return 0;

    pte_t *pt = uvm_2m_pt_cached(pagetable, va);
    if (pt == 0) return 0;
    pte_t pte = pt[PX(0, va)];
    if ((pte & PTE_V) == 0 || (pte & PTE_U) == 0) return 0;
#ifdef RISCV
    return PTE2PA(pte);
#elif defined(LOONGARCH)
    return PTE2PA(pte) | DMWIN_MASK;
#endif
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, uint64 perm) {
    if (mappages(kpgtbl, va, sz, pa, perm) != 0) panic("kvmmap");
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa. va and size might not
// be page-aligned. Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, uint64 perm) {
    uint64 a, last;
    pte_t *pte;

    if (size == 0) panic("mappages: size");

    a = PGROUNDDOWN(va);
    last = PGROUNDDOWN(va + size - 1);
    // printf("mappages: va: %lx, size: %lx, pa: %lx, perm: %lx\n", va, size, pa, perm);
    pte_t *l0 = 0;
    for (;;) {
        int li = PX(0, a);
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) return -1;
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) {
            // printf("mappages remap panic: va=%lx, pte=%lx, pa=%lx, perm=%lx, DMWIN_MASK=%lx\n",
            //        a, *pte, PTE2PA(*pte), perm, DMWIN_MASK);
            panic("mappages: remap");
        }
#ifdef VF2
        *pte = PA2PTE(pa) | perm | PTE_V | PTE_A | PTE_D;
#else
        *pte = PA2PTE(pa) | perm | PTE_V;
#endif
        if (a == last) break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}

/*
 * Demand-paging variant: two threads of one process can fault on the same
 * VA.  The loser of the race must free its page and treat the page as
 * installed instead of panicking in mappages().  Returns -2 if the PTE
 * was already valid.
 */
/* Map every still-empty page in [w0, w1) to the shared zero page, sharing
 * one leaf-table lookup per 2MB chunk instead of a full walk per page. */
void map_zero_window(pagetable_t pagetable, uint64 w0, uint64 w1, uint64 perm) {
    uint64 pa = zero_page_pa();
    pte_t *l0 = 0;
    for (uint64 a = w0; a < w1; a += PGSIZE) {
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) return;
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) continue;
        *pte = PA2PTE(pa) | perm | PTE_V;
    }
}

/* v2209: map up to n demand-zero pages starting at va, reusing the leaf
 * page-table page across the batch.  Pages already present are skipped.
 * Returns 0 on success, -1 on page-table allocation failure, -2 on OOM. */
int map_anon_batch(pagetable_t pagetable, uint64 va, int n, int perm)
{
    pte_t *l0 = 0;
    pte_t *pp[64];
    void *pb[64];
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        uint64 a = va + (uint64)i * PGSIZE;
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) return -1;
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) continue;
        if (cnt >= 64) return -2;
        pp[cnt++] = pte;
    }
    if (cnt == 0) return 0;
    int got = kalloc_batch(cnt, pb);
    if (got < cnt) {
        for (int i = got; i < cnt; i++) {
            pb[i] = kalloc();
            if (pb[i] == 0) {
                for (int j = 0; j < i; j++) kfree(pb[j]);
                return -2;
            }
            got = i + 1;
        }
    }
    for (int i = 0; i < cnt; i++)
        *pp[i] = PA2PTE((uint64)pb[i]) | perm | PTE_V;
    return 0;
}

/* Allocate and map n fresh anonymous pages with one batch allocation.  Used
 * by the sequential-fault fast path so it does not pay a separate kalloc()
 * refill plus kalloc_batch() drain for the same 64-page batch. */
int map_anon_batch_alloc(pagetable_t pagetable, uint64 va, int n, int perm) {
    if (n <= 0 || n > 64) return -2;
    void *pages[64];
    int got = kalloc_batch(n, pages);
    if (got != n) {
        for (int i = 0; i < got; i++) kfree(pages[i]);
        return -1;
    }
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    int i = 0;
    if (__builtin_expect(va + (uint64)n * PGSIZE <= base + (1UL << 21), 1)) {
        int li0 = PX(0, va);
        pte_t *l0 = uvm_2m_pt_cached(pagetable, base);
        if (l0 == 0) {
            pte_t *p0 = walk(pagetable, va, 1);
            if (p0 == 0) goto fail;
            l0 = p0 - li0;
        }
        int mapped = 0;
        for (int i = 0; i < n; i++) {
            pte_t *pte = &l0[li0 + i];
            if (*pte & PTE_V) goto fail_fast;
            *pte = PA2PTE((uint64)pages[i]) | perm | PTE_V;
            mapped++;
        }
        return 0;
fail_fast:
        for (int j = 0; j < mapped; j++) l0[li0 + j] = 0;
        for (int j = 0; j < n; j++) kfree(pages[j]);
        return -1;
    }
    pte_t *l0 = 0;
    for (; i < n; i++) {
        uint64 a = va + (uint64)i * PGSIZE;
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) goto fail;
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) goto fail;
        *pte = PA2PTE((uint64)pages[i]) | perm | PTE_V;
    }
    return 0;
fail:
    for (int j = 0; j < i; j++) {
        uint64 a = va + (uint64)j * PGSIZE;
        pte_t *pte = walk(pagetable, a, 0);
        if (pte) *pte = 0;
    }
    for (int j = 0; j < n; j++) kfree(pages[j]);
    return -1;
}

int mappages_try(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, uint64 perm) {
    uint64 a, last;
    pte_t *pte;

    if (size == 0) return -1;
    a = PGROUNDDOWN(va);
    last = PGROUNDDOWN(va + size - 1);
    pte_t *l0 = 0;
    for (;;) {
        int li = PX(0, a);
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) return -1;
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) return -2;
        *pte = PA2PTE(pa) | perm | PTE_V;
        if (a == last) break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}


/*
 * End (exclusive) of the empty page-table subtree that contains va, or 0 if
 * the 2MB chunk at va has a level-1 page table.  Only called with va aligned
 * to 2MB.  Reading a level-1 PTE without the parent levels present would be
 * a wild access, so the upper levels are checked first and the whole covered
 * span is skipped when they are missing.
 *
 * Exported so mprotect()/munmap() can skip lazily-mapped ranges without
 * walking every 4KB page: glibc's pthread_create mprotects the whole 8MB
 * thread stack, which has no present PTE at all until the thread runs.
 */
uint64 uvm_hole_end(pagetable_t pagetable, uint64 va) {
    pte_t pte;
#ifdef RISCV
    pte = pagetable[PX(2, va)];
    if (!(pte & PTE_V)) return (va | ((1UL << 30) - 1)) + 1;
    if (PTE_FLAGS(pte) != PTE_V) return 0; /* huge/leaf: let walk() decide */
    pagetable = (pagetable_t)PTE2PA(pte);
#else
    pte = pagetable[PX(3, va)];
    if (!(pte & PTE_V)) return (va | ((1UL << 39) - 1)) + 1;
    if (PTE_FLAGS(pte) != PTE_V) return 0; /* huge/leaf: let walk() decide */
    pagetable = (pagetable_t)(PTE2PA(pte) | DMWIN_MASK);
    pte = pagetable[PX(2, va)];
    if (!(pte & PTE_V)) return (va | ((1UL << 30) - 1)) + 1;
    if (PTE_FLAGS(pte) != PTE_V) return 0;
    pagetable = (pagetable_t)(PTE2PA(pte) | DMWIN_MASK);
#endif
    pte = pagetable[PX(1, va)];
    if (!(pte & PTE_V)) return (va | ((1UL << 21) - 1)) + 1;
    return 0;
}

#define UVM_CHUNK_MASK ((1UL << 21) - 1)

/*
 * Return the page of 4KB PTEs covering the 2MB chunk that starts at va
 * (va must be 2MB aligned), or 0 when the chunk has no PTE page.
 *
 * mprotect()/munmap() on a lazily mapped pthread stack must not call walk()
 * 2048 times.  RV leaves the whole 2MB subtree absent, so uvm_hole_end()
 * skips it; LA's mmap pre-creates the intermediate levels (its TLB refill
 * handler cannot resolve a missing level), so the chunk exists but has no
 * valid leaf.  Scanning the 512 entries directly is ~20x cheaper than 512
 * dependent four-level walks under TCG.
 */
pte_t *uvm_2m_pt_walk(pagetable_t pagetable, uint64 va) {
    pte_t pte;
#ifdef RISCV
    pte = pagetable[PX(2, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    pagetable = (pagetable_t)PTE2PA(pte);
    pte = pagetable[PX(1, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    return (pte_t *)PTE2PA(pte);
#else
    pte = pagetable[PX(3, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    pagetable = (pagetable_t)(PTE2PA(pte) | DMWIN_MASK);
    pte = pagetable[PX(2, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    pagetable = (pagetable_t)(PTE2PA(pte) | DMWIN_MASK);
    pte = pagetable[PX(1, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    return (pte_t *)(PTE2PA(pte) | DMWIN_MASK);
#endif
}

pte_t *uvm_2m_pt(pagetable_t pagetable, uint64 va) {
    return uvm_2m_pt_cached(pagetable, va);
}

static inline __attribute__((always_inline)) pte_t *vm_leaf_pt_inl(pagetable_t pagetable, uint64 va) {
    return uvm_2m_pt_cached(pagetable, va);
}

// Remove npages of mappings starting from va. va must be
// page-aligned. The mappings must exist.
// Optionally free the physical memory.
void uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free) {
    uint64 a;
    pte_t *pte;

    if ((va % PGSIZE) != 0)
        panic("uvmunmap: not aligned");
    pte_t *l0 = 0;

    uint64 fb[32];
    int nfb = 0;
    uint64 end = va + npages * PGSIZE;
    for (a = va; a < end; a += PGSIZE) {
        if ((a & UVM_CHUNK_MASK) == 0) {
            uint64 he = uvm_hole_end(pagetable, a);
            if (he > a) {
                a = (he < end ? he : end) - PGSIZE;
                l0 = 0;
                continue;
            }
        }
        int li = PX(0, a);
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 0);
            if (pte == 0) { l0 = 0; continue; }
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        /* Fold 8 empty PTEs into one union check (same trick as freewalk /
         * vmaunmap); brk shrink of an 80 MB lazy heap scans mostly-empty
         * leaf tables. */
        if ((li & 7) == 0 && li + 8 <= 512 && a + 8 * PGSIZE <= end) {
            pte_t *q = &l0[li];
            pte_t any = q[0] | q[1] | q[2] | q[3] |
                        q[4] | q[5] | q[6] | q[7];
            if ((any & PTE_V) == 0) {
                a += 7 * PGSIZE;
                continue;
            }
        }
        if ((*pte & PTE_V) == 0)
            continue;
        if (PTE_FLAGS(*pte) == PTE_V)
            panic("uvmunmap: not a leaf");
        if (do_free) {
            fb[nfb++] = PTE2PA(*pte);
            if (nfb == 32) { kfree_phys_many(fb, nfb); nfb = 0; }
        }
        *pte = 0;
    }
    if (nfb) kfree_phys_many(fb, nfb);
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t uvmcreate() {
    pagetable_t pagetable;
    pagetable = (pagetable_t)kalloc();
    if (pagetable == 0) return 0;
    return pagetable;
}

// Load the user initcode into address 0 of pagetable,
// for the very first process.
// sz must be less than a page.
void uvmfirst(pagetable_t pagetable, uchar *src, uint sz) {
    if (sz > INIT_STACK_TOP - PGSIZE) panic("uvmfirst: initcode too large");
    printf("sz: %d\n", sz);
    for (int i = 0; i < INIT_PAGES; i++) {
        char *mem = kalloc();
        if (mem == 0) panic("uvmfirst: kalloc");
        memset(mem, 0, PGSIZE);
        uint64 va = (uint64)i * PGSIZE;
#ifdef RISCV
        int perm = PTE_W | PTE_R | PTE_X | PTE_U;
#elif defined(LOONGARCH)
#ifdef LA2K1000
        int perm = PTE_W | PTE_MAT | PTE_PLV | PTE_D | PTE_P | PTE_U;
#else
        int perm = PTE_W | PTE_MAT | PTE_PLV | PTE_D | PTE_P;
#endif
#endif
        if (mappages(pagetable, va, PGSIZE, (uint64)mem, perm) != 0)
            panic("uvmfirst: mappages");
        if (va < sz) {
            uint64 n = MIN((uint64)sz - va, (uint64)PGSIZE);
            memmove(mem, src + va, n);
        }
    }
}

// Allocate PTEs and physical memory to grow process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
/* v21.43: same as uvmalloc() but the pages are not zeroed.  Only for
 * callers that overwrite or zero every byte before any user access. */
uint64 uvmalloc_nz(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm) {
    char *mem;
    uint64 a;

    if (newsz < oldsz) return oldsz;
#ifdef RISCV
    if (uva_shadowed(oldsz, newsz - oldsz)) return 0;
    int flags = PTE_R | PTE_U | xperm;
#elif defined(LA2K1000)
    int flags = PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D | PTE_U;
    (void)xperm;
#else
    int flags = PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D;
    (void)xperm;
#endif
#ifdef VF2
    flags |= PTE_A | PTE_D;
#endif
    oldsz = PGROUNDUP(oldsz);
    /* Cache the lowest-level page-table page across consecutive pages
     * instead of calling walk() (and its per-page lock) for every 4 KiB.
     * execve() maps every page of an ELF image through this loop. */
    pte_t *l0 = 0;
    for (a = oldsz; a < newsz; a += PGSIZE) {
        mem = kalloc_nz();
        if (mem == 0) {
            uvmdealloc(pagetable, a, oldsz);
            return 0;
        }
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) {
                kfree(mem);
                uvmdealloc(pagetable, a, oldsz);
                return 0;
            }
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) panic("mappages: remap");
        *pte = PA2PTE((uint64)mem) | flags | PTE_V;
    }
    return newsz;
}

uint64 uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm) {
#ifdef RISCV
    char *mem;
    uint64 a;

    if (newsz < oldsz) return oldsz;
    /* Never grow into the kernel windows shared into every user table. */
    if (uva_shadowed(oldsz, newsz - oldsz)) return 0;

    oldsz = PGROUNDUP(oldsz);
    pte_t *l0 = 0;
    for (a = oldsz; a < newsz; a += PGSIZE) {
        mem = kalloc();
        if (mem == 0) {
            uvmdealloc(pagetable, a, oldsz);
            return 0;
        }
        /* v2208: cache the lowest-level page-table page across consecutive
         * pages instead of calling walk() for every 4 KiB. */
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) {
                kfree(mem);
                uvmdealloc(pagetable, a, oldsz);
                return 0;
            }
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) panic("mappages: remap");
        *pte = PA2PTE((uint64)mem) | (PTE_R | PTE_U | xperm) | PTE_V;
    }
#elif defined(LOONGARCH)
    char *mem;
    uint64 a;

    if (newsz < oldsz) return oldsz;

    oldsz = PGROUNDUP(oldsz);
    pte_t *l0 = 0;
    for (a = oldsz; a < newsz; a += PGSIZE) {
        mem = kalloc();
        if (mem == 0) {
            uvmdealloc(pagetable, a, oldsz);
            return 0;
        }
        /* kalloc() already zeroes the page; see the RISC-V branch above. */
        int li = PX(0, a);
        pte_t *pte;
        if (l0 == 0 || li == 0) {
            pte = walk(pagetable, a, 1);
            if (pte == 0) {
                kfree(mem);
                uvmdealloc(pagetable, a, oldsz);
                return 0;
            }
            l0 = (li == 0) ? pte : (pte - li);
        } else {
            pte = &l0[li];
        }
        if (*pte & PTE_V) panic("mappages: remap");
#ifdef LA2K1000
        *pte = PA2PTE((uint64)mem) | (PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D | PTE_U) | PTE_V;
#else
        *pte = PA2PTE((uint64)mem) | (PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D) | PTE_V;
#endif
    }
#endif
    return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64 uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz) {
    if (newsz >= oldsz) return oldsz;

    if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
        int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
        uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
    }

    return newsz;
}

// Recursively free every leaf page and page-table page.
//
// v2321: this used to be preceded by uvmunmap([0,sz)) + uvmunmap(USTACK),
// which walked every present 2 MiB leaf table once and then freewalk()
// walked the same tables again.  A single recursive pass that batches leaf
// frees with kfree_phys_many() frees the same set of pages (uvmunmap only
// dropped COW references too) and skips empty PTE groups four at a time:
// a 4.5 GiB sparse LA address space spends most of its time scanning
// mostly-empty 512-entry tables under icount.
void freewalk(pagetable_t pagetable) {
    uint64 fb[64];
    int nfb = 0;

    for (int i = 0; i < 512; ) {
        if (i + 8 <= 512) {
            pte_t any = pagetable[i] | pagetable[i + 1] |
                        pagetable[i + 2] | pagetable[i + 3] |
                        pagetable[i + 4] | pagetable[i + 5] |
                        pagetable[i + 6] | pagetable[i + 7];
            if ((any & PTE_V) == 0) { i += 8; continue; }
        }
        pte_t pte = pagetable[i++];
        if ((pte & PTE_V) == 0) continue;
        if (PTE_FLAGS(pte) == PTE_V) {
            // this PTE points to a lower-level page table.
#ifdef RISCV
            uint64 child = PTE2PA(pte);
#elif defined(LOONGARCH)
            uint64 child = (PTE2PA(pte) | DMWIN_MASK);
#endif
            freewalk((pagetable_t)child);
        } else {
            /* Leaf page: drop our reference (COW-shared pages stay
             * alive in the peer) and free it when this was the last. */
            fb[nfb++] = PTE2PA(pte);
            if (nfb == 64) { kfree_phys_many(fb, nfb); nfb = 0; }
        }
    }
    if (nfb) kfree_phys_many(fb, nfb);

    /* a65: any page-table page may be the leaf-table page cached by
     * uvm_2m_pt_cached().  Clear both entries before the page returns to the
     * allocator so no lookup can observe a freed/reused page-table page. */
    uvm_pt_cache[0].pg = 0;
    uvm_pt_cache[1].pg = 0;
    for (int _ci = 0; _ci < 4; _ci++) uvm_str64_cache[_ci].pt = 0;
    kfree((void *)pagetable);
}

// Free user memory pages, then free page-table pages.
// All user leaves (including VMA/interp mappings outside [0,sz)) are
// released by freewalk(); the special kernel/trampoline leaves must have
// been cleared by proc_freepagetable() beforehand.
void uvmfree(pagetable_t pagetable, uint64 sz) {
    (void)sz;
    freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.

#ifdef LOONGARCH
/* LoongArch: QEMU/hardware grants stores when D=1 even if W=0, and raises
 * PME (ecode 4) when D=0.  COW must clear and restore both bits. */
#define COW_WRITE_BITS (PTE_W | PTE_D)
#else
#define COW_WRITE_BITS PTE_W
#endif

static inline void cow_flush_tlb(void) {
#ifdef RISCV
    sfence_vma();
#elif defined(LOONGARCH)
    asm volatile("invtlb 0x0,$zero,$zero");
#endif
}

#ifdef LOONGARCH
void la_tlb_reload_va(pagetable_t pt, uint64 va) {
    uint64 pair = va & ~0x1fffull;
    pte_t *p = walk(pt, pair, 0);
    if (!p) {
        invtlb_va(va);
        return;
    }
    la_tlb_update_pair(pair, p[0], p[1]);
}
#endif

/* v2267: single-page invalidation for COW/zero-page PTE updates on the
 * current address space; full flush for shared/forked tables. */
static inline void cow_flush_tlb_va(pagetable_t pt, uint64 va) {
    if (myproc() != 0 && pt == myproc()->pagetable) {
#ifdef RISCV
        sfence_vma_va(va);
#else
        invtlb_va(va);
#endif
    } else {
        cow_flush_tlb();
    }
}

/* Return the page table whose 512 entries are the 2MB leaf-table pointers
 * covering the 1 GiB region containing va, or 0 if that level is absent. */
static inline pte_t *uvm_1g_tbl(pagetable_t pagetable, uint64 va) {
#ifdef RISCV
    pte_t pte = pagetable[PX(2, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    return (pte_t *)PTE2PA(pte);
#else
    pte_t pte = pagetable[PX(3, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    pagetable_t l2 = (pagetable_t)(PTE2PA(pte) | DMWIN_MASK);
    pte = l2[PX(2, va)];
    if (!(pte & PTE_V) || PTE_FLAGS(pte) != PTE_V) return 0;
    return (pte_t *)(PTE2PA(pte) | DMWIN_MASK);
#endif
}

/* v2292/v2338: copy a whole 2MB leaf table at a time.  The outer loop
 * walks the 1 GiB table (512 leaf-table pointers) with the same four-entry
 * union check as freewalk(), so absent 2MB chunks never pay a page-table
 * walk, and the inner loop keeps the fast paths to a few instructions per
 * resident page: COW-adjusted PTEs are identical in parent and child. */
static int cow_map_range(pagetable_t old, pagetable_t new, uint64 start, uint64 end,
                         int shared, int *defer) {
    uint64 a = PGROUNDDOWN(start);
    uint64 e = PGROUNDUP(end);
    if (e <= a) return 0;
    uint64 incbuf[64];
    int incn = 0;
    int deferred = 0;
    while (a < e) {
        uint64 reg = a & ~((1UL << 30) - 1);
        uint64 reg_end = reg + (1UL << 30);
        if (reg_end > e) reg_end = e;
        pte_t *oldt = uvm_1g_tbl(old, reg);
        if (oldt == 0) {
            a = reg_end;
            continue;
        }
        int j0 = (int)((a - reg) >> 21);
        int j1 = (int)(((reg_end - reg) + (1UL << 21) - 1) >> 21);
        if (j1 > 512) j1 = 512;
        for (int j = j0; j < j1; ) {
            if (j + 8 <= j1) {
                pte_t any = oldt[j] | oldt[j + 1] | oldt[j + 2] | oldt[j + 3] |
                            oldt[j + 4] | oldt[j + 5] | oldt[j + 6] | oldt[j + 7];
                if ((any & PTE_V) == 0) { j += 8; continue; }
            }
            int jj = j++;
            pte_t pte1 = oldt[jj];
            if (!(pte1 & PTE_V)) continue;
            if (PTE_FLAGS(pte1) != PTE_V) continue;
            uint64 chunk = reg + ((uint64)jj << 21);
            uint64 seg_end = chunk + (1UL << 21);
            if (seg_end > reg_end) seg_end = reg_end;
#ifdef RISCV
            pte_t *oldpt = (pte_t *)PTE2PA(pte1);
#else
            pte_t *oldpt = (pte_t *)(PTE2PA(pte1) | DMWIN_MASK);
#endif
            int i0 = (int)(((a > chunk ? a - chunk : 0)) >> PGSHIFT);
            int i1 = (int)((seg_end - chunk) >> PGSHIFT);
            if (i1 > 512) i1 = 512;
            pte_t *newpt = uvm_2m_pt_cached(new, chunk);
            for (int i = i0; i < i1; ) {
                if (i + 8 <= i1) {
                    pte_t any = oldpt[i] | oldpt[i + 1] | oldpt[i + 2] | oldpt[i + 3] |
                                oldpt[i + 4] | oldpt[i + 5] | oldpt[i + 6] | oldpt[i + 7];
                    if ((any & PTE_V) == 0) { i += 8; continue; }
                }
                int idx = i++;
                pte_t p = oldpt[idx];
                if ((p & PTE_V) == 0) continue;
                if (newpt == 0) {
                    pte_t *leaf = walk(new, chunk, 1);
                    if (leaf == 0) {
                        if (incn) page_ref_inc_many(incbuf, incn);
                        if (deferred) *defer = 1;
                        return -1;
                    }
                    newpt = leaf;
                }
                if (newpt[idx] & PTE_V) continue;
                if (!shared && (p & COW_WRITE_BITS)) {
                    p = (p & ~COW_WRITE_BITS) | PTE_COW;
                    oldpt[idx] = p;
                    deferred = 1;
                }
                newpt[idx] = p;
                incbuf[incn++] = PTE2PA(p);
                if (incn == 64) { page_ref_inc_many(incbuf, incn); incn = 0; }
            }
        }
        a = reg_end;
    }
    if (incn) page_ref_inc_many(incbuf, incn);
    if (deferred) *defer = 1;
    return 0;
}

/* MAP the child's page as a fresh zero page (MADV_WIPEONFORK). */
static int wipe_map_va(pagetable_t old, pagetable_t new, uint64 va) {
    pte_t *pte = walk(old, va, 0);
    if (pte == 0 || (*pte & PTE_V) == 0)
        return 0;  /* never touched: the child zero-faults anyway */
    void *mem = kalloc();
    if (mem == 0)
        return -1;
    if (mappages(new, va, PGSIZE, (uint64)mem, PTE_W | PTE_R | PTE_U) != 0) {
        kfree(mem);
        return -1;
    }
    return 0;
}

int uvmcopy(pagetable_t old, pagetable_t new, uint64 sz) {
    int cow_defer = 0;

    if (cow_map_range(old, new, 0, sz, 0, &cow_defer) != 0)
        goto err;

    /* [0, sz) is already copied above; skip VMA/interp/stack subranges
     * that lie completely inside it instead of scanning the same leaf
     * tables a second time.  LA's high link addresses make p->sz cover
     * almost the whole address space for non-PIE binaries, so this avoids
     * a duplicate walk of every VMA and the interpreter on fork. */
    uint64 covered = PGROUNDUP(sz);
    {
        struct proc *pp = proc_vma_owner(myproc());
        for (int vi = 0; vi < pp->vma_n; vi++) {
            struct vma *v = &pp->vmas[vi];
            if (!v->valid) continue;
            if (v->wipe_on_fork) {
                for (uint64 i = v->addr; i < v->addr + v->length; i += PGSIZE)
                    if (wipe_map_va(old, new, i) != 0)
                        goto err;
                continue;
            }
            uint64 va0 = v->addr, ve0 = v->addr + v->length;
            if (ve0 <= covered) continue;
            if (va0 < covered) va0 = covered;
            if (cow_map_range(old, new, va0, ve0,
                              (v->flags & MAP_SHARED) != 0, &cow_defer) != 0)
                goto err;
        }
    }

    {
        struct proc *pp = myproc();
        if (pp->interp_end > pp->interp_start) {
            uint64 ia = pp->interp_start, ie = pp->interp_end;
            if (ie > covered) {
                if (ia < covered) ia = covered;
                if (cow_map_range(old, new, ia, ie, 0, &cow_defer) != 0)
                    goto err;
            }
        }
    }

    if (myproc()->pid != 1 && USTACK_TOP > covered) {
        uint64 sa = USTACK < covered ? covered : USTACK;
        if (cow_map_range(old, new, sa, USTACK_TOP, 0, &cow_defer) != 0)
            goto err;
    }

    if (cow_defer) cow_flush_tlb();
    return 0;

err:
    uvmunmap(new, 0, PGROUNDUP(sz) / PGSIZE, 1);
    if (cow_defer) cow_flush_tlb();
    return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void uvmclear(pagetable_t pagetable, uint64 va) {
    pte_t *pte;

    pte = walk(pagetable, va, 0);
    if (pte == 0) panic("uvmclear");
    *pte &= ~PTE_U;
}

/*
 * B82/F1+F2: fault in every lazily-mapped user page covering [va, va+len)
 * *before* the caller takes any spinlock.
 *
 * copyin()/copyout() call vmatrylazytouch() on a not-present page.  For a
 * file-backed mapping that runs the VFS readat path, which may take the B68
 * cache spinlock (re-entrant -> `panic: acquire`) or sleep in ext4/virtio
 * (while the caller holds e.g. the pipe lock -> `panic: sched locks`).
 * Pre-touching the pages while no lock is held makes the subsequent copy
 * fault-free.  Only the current process's own pagetable can be faulted.
 *
 * Returns 0 if every page is resident afterwards, -1 otherwise.  Callers
 * that may legitimately see a bad buffer should treat -1 as "not prefaulted"
 * and let the normal copy path produce its historical result.
 */
/*
 * Map a missing anonymous-VMA page as the shared zero page (read-only, COW)
 * when the fault comes from a kernel prefault rather than a user store.
 * A page the user never writes stays a zero-page mapping, so read-only
 * consumers such as an all-zero write source can detect it in O(pages)
 * instead of scanning every byte.  Any real write (user store or kernel
 * copyout) breaks COW through the existing cow_break()/zero_page_unshare()
 * path and gets a private page before the write takes effect.
 * Shared mappings (MAP_SHARED anonymous / shmat shm) must keep real shared
 * pages; only private anonymous memory and the lazy exec stack qualify.
 */
static int user_prefault_touch(struct proc *p, pagetable_t pagetable, uint64 va) {
    struct vma *v = findvma(p, va);
    int anon = v != 0 && v->f == NULL && v->shm == 0 &&
               !(v->flags & MAP_SHARED) &&
               (v->prot & (PROT_READ | PROT_WRITE)) != 0 &&
               !(v->prot & PROT_EXEC);
    if (!anon && v == 0 && va >= USTACK && va < USTACK_TOP)
        anon = 1; /* lazy exec stack: anonymous zero pages */
    if (anon) {
        uint64 va_al = PGROUNDDOWN(va);
        pte_t *pte = walk(pagetable, va_al, 1);
        if (pte == 0) return 0;
        if (*pte & PTE_V) return vmatrylazytouch(va);
        if (v != 0) vma_note_mapped(v, va_al, PGSIZE);
#ifdef RISCV
        *pte = PA2PTE(zero_page_pa()) | PTE_V | PTE_R | PTE_U | PTE_COW;
#else
        uint64 zf = PTE_V | PTE_P | PTE_PLV | PTE_MAT | PTE_COW | PTE_NX;
        *pte = PA2PTE(zero_page_pa()) | zf;
#endif
        return 1;
    }
    return vmatrylazytouch(va);
}

int user_prefault(pagetable_t pagetable, uint64 va, uint64 len) {
    struct proc *p = myproc();
    if (len == 0) return 0;
    if (p == 0 || pagetable != p->pagetable) return 0;
    uint64 end = va + len;
    if (end < va) return -1; /* wrap */
    /* v2220: resident fast path.  Most copies are into already-faulted user
     * buffers; one 2MB-page-table walk + direct PTE checks beats walkaddr()
     * (two/three level walks) for every 4 KiB page. */
    if (va < MAXVA && end <= MAXVA && !uva_shadowed(va, len)) {
        if (((va & (PGSIZE - 1)) + len <= PGSIZE)) {
            pte_t *pt = vm_leaf_pt_inl(pagetable, va);
            if (pt) {
                pte_t pte = pt[PX(0, va)];
                if ((pte & PTE_V) && (pte & PTE_U)) return 0;
            }
        }
#ifdef LOONGARCH
        /* v2330: validate 4 PTEs per iteration in one leaf-table walk. */
        uint64 a = PGROUNDDOWN(va);
        int all = 1;
        while (a < end) {
            uint64 base = a & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = vm_leaf_pt_inl(pagetable, base);
            if (!pt) { all = 0; break; }
            uint64 idx = (a - base) >> PGSHIFT;
            uint64 last = (seg_end - 1) & ~(uint64)(PGSIZE - 1);
            uint64 n = ((last - a) >> PGSHIFT) + 1;
            uint64 i = 0;
            for (; i + 4 <= n; i += 4) {
                pte_t q = pt[idx + i] & pt[idx + i + 1] &
                          pt[idx + i + 2] & pt[idx + i + 3];
                if (!(q & PTE_V) || !(q & PTE_U)) { all = 0; break; }
            }
            if (!all) break;
            for (; i < n; i++) {
                pte_t pte = pt[idx + i];
                if (!(pte & PTE_V) || !(pte & PTE_U)) { all = 0; break; }
            }
            if (!all) break;
            a = base + (1UL << 21);
        }
        if (all) return 0;
        /* Batch fault-in through the same leaf tables: resident pages need
         * only a direct PTE load, and missing pages go straight to
         * vmatrylazytouch() instead of a full walkaddr() per 4 KiB page. */
        uint64 s = PGROUNDDOWN(va);
        while (s < end) {
            uint64 base = s & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = vm_leaf_pt_inl(pagetable, base);
            if (!pt) {
                for (; s < seg_end; s += PGSIZE)
                    if (!user_prefault_touch(p, pagetable, s)) return -1;
                continue;
            }
            uint64 idx = (s - base) >> PGSHIFT;
            while (s < seg_end) {
                pte_t pte = pt[idx++];
                if (!(pte & PTE_V) || !(pte & PTE_U)) {
                    if (!user_prefault_touch(p, pagetable, s)) return -1;
                }
                s += PGSIZE;
            }
        }
        return 0;
#else
        uint64 a = PGROUNDDOWN(va);
        int all = 1;
        while (a < end) {
            uint64 base = a & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = vm_leaf_pt_inl(pagetable, a);
            if (!pt) { all = 0; break; }
            uint64 idx = (a - base) >> PGSHIFT;
            for (; a < seg_end; a += PGSIZE, idx++) {
                pte_t pte = pt[idx];
                if (!(pte & PTE_V) || !(pte & PTE_U)) { all = 0; break; }
            }
            if (!all) break;
        }
        if (all) return 0;
#endif
    }
    for (uint64 a = PGROUNDDOWN(va); a < end; a += PGSIZE) {
        if (walkaddr(pagetable, a) == 0) {
            if (!user_prefault_touch(p, pagetable, a)) return -1;
        }
    }
    return 0;
}

/*
 * Resolve a single-page resident user buffer to its kernel direct-map
 * pointer.  Returns NULL when the range crosses a page, is not resident, or
 * (for a destination) would need COW/zero-page handling, so callers fall
 * back to the generic copy path.  This lets the hot 1 KiB read/write path
 * skip two independent page-table walks (user_prefault + copy*_faulted).
 */
void *uvm_quick_userptr_slow(pagetable_t pagetable, uint64 va, uint64 len, int write) {
    if (len == 0 || len > PGSIZE) return 0;
    uint64 end = va + len;
    if (end < va || va >= MAXVA || end > MAXVA || uva_shadowed(va, len))
        return 0;
    uint64 va0 = PGROUNDDOWN(va);
    if (PGROUNDDOWN(end - 1) != va0) return 0;
    uint64 base = va & ~((1UL << 21) - 1);
    pte_t *pt = uvm_2m_pt_cached(pagetable, base);
    if (!pt) return 0;
    pte_t pte = pt[(va0 - base) / PGSIZE];
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    if (write) {
        if (!(pte & PTE_W) || (pte & PTE_COW) || is_zero_page(PTE2PA(pte)))
            return 0;
    }
    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return (void *)(pa + (va - va0));
}

/*
 * v21.47: is this VMA a read-only mapping of an all-zero ramfs file?  Those
 * pages are mapped to the shared zero page (see zero_page_init()).
 */
int vma_zero_backed(struct vma *v) {
    if (v == 0 || v->f == 0) return 0;
    if (!(v->prot & PROT_READ)) return 0;
    if (v->prot & PROT_WRITE) return 0;
    if (v->f->f_type != FD_RAMFS) return 0;
    return ramfs_file_is_zero(v->f);
}

/*
 * Give the caller its own zeroed page where `va' currently maps the shared
 * zero page, so the page may be written (mprotect(PROT_WRITE) or a store
 * after the VMA was upgraded).  No-op for any other page.
 */
int zero_page_unshare(pagetable_t pagetable, uint64 va) {
    va = PGROUNDDOWN(va);
    pte_t *pte = walk(pagetable, va, 0);
    if (pte == 0 || (*pte & PTE_V) == 0) return 0;
    if (!is_zero_page(PTE2PA(*pte))) return 0;
    char *mem = kalloc();
    if (mem == NULL) return -1;
    uint64 flags = PTE_FLAGS(*pte) & ~PTE_COW;
    *pte = PA2PTE((uint64)mem) | flags;
    cow_flush_tlb_va(pagetable, va);
    return 0;
}

/* Break a shared zero-page mapping for a heap/stack write fault: allocate a
 * private zeroed page and grant write access in one shot. */
int zero_page_break_writable(pagetable_t pagetable, uint64 va) {
    va = PGROUNDDOWN(va);
    pte_t *pte = walk(pagetable, va, 0);
    if (pte == 0 || (*pte & PTE_V) == 0) return -1;
    if (!is_zero_page(PTE2PA(*pte))) return -1;
    char *mem = kalloc();
    if (mem == NULL) return -1;
    uint64 flags = PTE_FLAGS(*pte) & ~PTE_COW;
#ifdef RISCV
    flags |= PTE_R | PTE_W | PTE_U;
#else
    flags |= PTE_W | PTE_D | PTE_U;
#endif
    *pte = PA2PTE((uint64)mem) | flags;
    cow_flush_tlb_va(pagetable, va);
    return 0;
}

#ifdef LOONGARCH
static int la_pa_in_data_block(struct proc *p, uint64 pa) {
    if (!p || !p->lamm) return 0;
    struct la_dblock *db = p->lamm->dblock;
    if (db && db->mem && pa >= db->mem && pa < db->mem + LA_DBLOCK_SIZE) return 1;
    return 0;
}
#endif

/* Fast path for read() of an all-zero ramfs file into a private anonymous
 * user buffer: replace each page with the shared zero page (read-only; a
 * later write faults and gets a private zeroed page).  Semantically identical
 * to zeroing the bytes but avoids touching every byte. */
int zero_map_anon_read(pagetable_t pagetable, uint64 addr, uint64 len) {
    struct proc *p = myproc();
    if (!p || pagetable != p->pagetable || len == 0) return -1;
    if ((addr & (PGSIZE - 1)) || (len & (PGSIZE - 1))) return -1;
    uint64 end = addr + len;
    if (end < addr || end > MAXVA) return -1;
    struct proc *owner = proc_vma_owner(p);
    struct vma *v = findvma(p, addr);
    if (v) {
        if (addr < v->addr || end > v->addr + v->length ||
            v->f != 0 || v->shm != 0 || (v->flags & MAP_SHARED) ||
            !(v->prot & PROT_WRITE))
            return -1;
    } else {
        if (!owner || owner->heap_start == 0 ||
            addr < owner->heap_start || end > owner->sz)
            return -1;
    }
    /* Fast resident leaf-table path: repeated zero reads into the same
     * buffer already map the shared zero page, so just validate and return. */
    pte_t *pt = 0;
    uint64 base = 0;
    if (addr < MAXVA && end <= MAXVA && !uva_shadowed(addr, len)) {
        base = addr & ~((1UL << 21) - 1);
        if (end <= base + (1UL << 21))
            pt = uvm_2m_pt_cached(pagetable, base);
    }
    int allzero = 1;
    for (uint64 a = addr; a < end; a += PGSIZE) {
        pte_t *pte = pt ? &pt[(a - base) / PGSIZE] : walk(pagetable, a, 0);
        if (pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
            return -1;
        if (!(is_zero_page(PTE2PA(*pte)) && !(*pte & PTE_W)))
            allzero = 0;
    }
    if (allzero) return 0;
#ifdef LOONGARCH
    la_dblock_zero_range(p, addr, end - addr);
#endif
    int changed = 0;
    for (uint64 a = addr; a < end; a += PGSIZE) {
        pte_t *pte = pt ? &pt[(a - base) / PGSIZE] : walk(pagetable, a, 0);
        if (pte == 0 || (*pte & PTE_V) == 0) return -1;
        uint64 pa = PTE2PA(*pte);
        if (is_zero_page(pa) && !(*pte & PTE_W)) continue;
        if (!is_zero_page(pa)) {
            int keep = 0;
#ifdef LOONGARCH
            keep = la_pa_in_data_block(p, pa);
#endif
            if (!keep && page_ref_dec(pa) == 0) {
#ifdef LOONGARCH
                kfree((void *)(pa | DMWIN_MASK));
#else
                kfree((void *)pa);
#endif
            }
        }
#ifdef RISCV
        *pte = PA2PTE(zero_page_pa()) | PTE_V | PTE_R | PTE_U | PTE_COW;
#else
        *pte = PA2PTE(zero_page_pa()) | PTE_V | PTE_P | PTE_PLV | PTE_MAT | PTE_COW;
#endif
        changed = 1;
    }
    if (changed) cow_flush_tlb();
    return 0;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int cow_break(pagetable_t pagetable, uint64 va) {
    va = PGROUNDDOWN(va);
    pte_t *pte = walk(pagetable, va, 0);
    if (!pte || (*pte & PTE_V) == 0 || (*pte & PTE_COW) == 0)
        return 0;

    uint64 pa = PTE2PA(*pte);
    uint64 flags = PTE_FLAGS(*pte);
    if (is_zero_page(pa)) {
        char *mem = kalloc();
        if (!mem) return -1;
        *pte = PA2PTE((uint64)mem) | ((flags | COW_WRITE_BITS) & ~PTE_COW);
        cow_flush_tlb_va(pagetable, va);
        return 0;
    }
    if (page_ref_get(pa) == 1) {
        *pte = (*pte | COW_WRITE_BITS) & ~PTE_COW;
        cow_flush_tlb_va(pagetable, va);
        return 0;
    }

    /* memmove() overwrites every byte below, so skip kalloc's 4 KiB
     * zeroing; fork-heavy workloads take many COW faults right after fork. */
    char *mem = kalloc_nz();
    if (!mem) return -1;
    uint64 oldva = pa;
#ifdef LOONGARCH
    oldva |= DMWIN_MASK;
#endif
    memmove(mem, (char *)oldva, PGSIZE);
    *pte = PA2PTE((uint64)mem) | ((flags | COW_WRITE_BITS) & ~PTE_COW);
    cow_flush_tlb_va(pagetable, va);
    if (page_ref_dec(pa) == 0)
        kfree((void *)oldva);
    return 0;
}

/*
 * v21.45: variants for callers that have already prefaulted the range
 * (the socket loopback copies run inside a ring lock and must not fault).
 * They skip the redundant user_prefault() walk that copyin/copyout repeat.
 */
#ifdef LOONGARCH
/* v2330: batched LoongArch user <-> kernel copy through the direct-map
 * window.  Every page in the covering 2MB leaf table(s) is validated once
 * (read: V|U, write: V|U|P|W, !COW, !shared-zero); then runs of physically
 * contiguous pages are coalesced into one LASX memmove, so big copies pay
 * one leaf-table walk, one validation pass and one vector register
 * save/restore per contiguous run instead of per 4 KiB page. */
static inline int la_pte_ok(pte_t pte, int to_user, uint64 zpa) {
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    if (to_user) {
        if (!(pte & PTE_P) || !(pte & PTE_W) || (pte & PTE_COW)) return 0;
        if (zpa && PTE2PA(pte) == zpa) return 0;
    }
    return 1;
}

static int la_validate_seg(pte_t *pt, uint64 a, uint64 seg_end,
                           int to_user, uint64 zpa) {
    a &= ~(uint64)(PGSIZE - 1);
    uint64 last = (seg_end - 1) & ~(uint64)(PGSIZE - 1);
    uint64 idx = (a & ((1UL << 21) - 1)) >> PGSHIFT;
    for (;;) {
        if (!la_pte_ok(pt[idx], to_user, zpa)) return 0;
        if (a == last) break;
        a += PGSIZE;
        idx++;
    }
    return 1;
}

static void la_copy_seg(pte_t *pt, uint64 base, uint64 *pcur,
                        uint64 end, void **pkptr, int to_user) {
    uint64 cur = *pcur;
    char *kptr = (char *)*pkptr;
    uint64 idx = (cur - base) >> PGSHIFT;
    uint64 run_start = 0, run_len = 0;
    char *run_k = 0;
    while (cur < end) {
        uint64 va0 = cur & ~(uint64)(PGSIZE - 1);
        uint64 ua = (PTE2PA(pt[idx++]) | DMWIN_MASK) + (cur - va0);
        uint64 n = PGSIZE - (cur - va0);
        if (n > end - cur) n = end - cur;
        if (run_len && (uint64)ua == run_start + run_len &&
            run_len + n <= 0xffffffffULL) {
            run_len += n;
        } else {
            if (run_len) {
                if (to_user) memmove((void *)run_start, run_k, (uint)run_len);
                else memmove(run_k, (void *)run_start, (uint)run_len);
            }
            run_start = ua;
            run_k = kptr;
            run_len = n;
        }
        kptr += n;
        cur += n;
    }
    if (run_len) {
        if (to_user) memmove((void *)run_start, run_k, (uint)run_len);
        else memmove(run_k, (void *)run_start, (uint)run_len);
    }
    *pcur = cur;
    *pkptr = kptr;
}

static int __attribute__((noinline))
la_copy_user(pagetable_t pagetable, void *kbuf, uint64 uva, uint64 len,
             int to_user) {
    if (len == 0) return 0;
    uint64 end = uva + len;
    if (uva >= MAXVA || end > MAXVA || end < uva || uva_shadowed(uva, len))
        return -1;
    uint64 zpa = to_user ? zero_page_pa() : 0;
    uint64 base0 = uva & ~((1UL << 21) - 1);
    uint64 seg_end0 = base0 + (1UL << 21);
    if (end <= seg_end0) {
        /* Common case: the whole range lives in one leaf table, so reuse
         * the same pt pointer for validation and copy (one 3-level walk). */
        pte_t *pt = uvm_2m_pt_cached(pagetable, base0);
        if (!pt || !la_validate_seg(pt, uva, end, to_user, zpa))
            return -1;
        void *kp = kbuf;
        uint64 cur = uva;
        la_copy_seg(pt, base0, &cur, end, &kp, to_user);
        return 0;
    }
    /* Validate the whole range before copying any byte: callers may hold
     * locks and rely on no partial copy when the fallback path runs. */
    uint64 a = uva;
    while (a < end) {
        uint64 base = a & ~((1UL << 21) - 1);
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > end) seg_end = end;
        pte_t *pt = uvm_2m_pt_cached(pagetable, base);
        if (!pt || !la_validate_seg(pt, a, seg_end, to_user, zpa))
            return -1;
        a = seg_end;
    }
    void *kp = kbuf;
    uint64 cur = uva;
    while (cur < end) {
        uint64 base = cur & ~((1UL << 21) - 1);
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > end) seg_end = end;
        pte_t *pt = uvm_2m_pt_cached(pagetable, base);
        la_copy_seg(pt, base, &cur, seg_end, &kp, to_user);
    }
    return 0;
}
#endif

/* v2256: single-walk user copy for resident buffers (pipe fast path).
 * Returns 0 on success, -1 if the range is not wholly resident / not
 * writable; the caller then takes the prefault fallback.
 * Copying through the direct-map alias avoids the per-copy SUM CSR toggles on
 * RV and the duplicate leaf-table walk on LA. */
static int __attribute__((noinline))
copyin_resident_slow(pagetable_t pagetable, char *dst, uint64 srcva, uint len) {
    if (len == 0) return 0;
#ifdef LOONGARCH
    return la_copy_user(pagetable, dst, srcva, (uint64)len, 0);
#else
    uint64 end = srcva + len;
    if (srcva >= MAXVA || end > MAXVA || end < srcva || uva_shadowed(srcva, len))
        return -1;
    /* Validate every page through the 2MB leaf tables (a range may span
     * several of them; the old single-table test made large copies fall
     * back to the per-page walk path). */
    {
        uint64 a = PGROUNDDOWN(srcva);
        while (a < end) {
            uint64 base = a & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = uvm_2m_pt_cached(pagetable, base);
            if (!pt) return -1;
            uint64 idx = (a - base) >> PGSHIFT;
            for (; a < seg_end; a += PGSIZE, idx++) {
                pte_t pte = pt[idx];
                if (!(pte & PTE_V) || !(pte & PTE_U)) return -1;
            }
        }
    }
    if (len <= 32 && ((srcva & (PGSIZE - 1)) + len <= PGSIZE)) {
        uint64 va0 = PGROUNDDOWN(srcva);
        uint64 base = va0 & ~((1UL << 21) - 1);
        pte_t *pt = uvm_2m_pt_cached(pagetable, base);
        pte_t pte = pt[(va0 - base) >> PGSHIFT];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        const char *sp = (const char *)(pa + (srcva - va0));
        uint i = 0;
        for (; i + 8 <= len; i += 8)
            *(uint64 *)(dst + i) = *(const uint64 *)(sp + i);
        for (; i < len; i++) dst[i] = sp[i];
        return 0;
    }
#ifdef RISCV
    /* Large resident copies: one SUM-enabled memmove over the user range
     * beats one memmove per 4K page plus a second leaf lookup per page.
     * Only legal when the address space is the current one. */
    if (len > 32) {
        struct proc *cur = myproc();
        if (cur && pagetable == cur->pagetable) {
            uint64 sv = r_sstatus();
            w_sstatus(sv | SSTATUS_SUM);
            memmove(dst, (void *)srcva, len);
            w_sstatus(sv);
            return 0;
        }
    }
#endif
    {
        uint64 cur = srcva;
        while (cur < end) {
            uint64 base = cur & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = uvm_2m_pt_cached(pagetable, base);
            if (!pt) return -1;
            uint64 idx = (cur - base) >> PGSHIFT;
            while (cur < seg_end) {
                uint64 va0 = cur & ~(uint64)(PGSIZE - 1);
                pte_t pte = pt[idx++];
                uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
                pa |= DMWIN_MASK;
#endif
                uint64 n = PGSIZE - (cur - va0);
                if (n > end - cur) n = end - cur;
                memmove(dst, (void *)(pa + (cur - va0)), (uint)n);
                dst += n;
                cur += n;
            }
        }
    }
    return 0;
#endif
}

static int __attribute__((noinline))
copyout_resident_slow(pagetable_t pagetable, uint64 dstva, const char *src, uint len) {
    if (len == 0) return 0;
#ifdef LOONGARCH
    return la_copy_user(pagetable, (void *)src, dstva, (uint64)len, 1);
#else
    uint64 end = dstva + len;
    if (dstva >= MAXVA || end > MAXVA || end < dstva || uva_shadowed(dstva, len))
        return -1;
    {
        uint64 a = PGROUNDDOWN(dstva);
        while (a < end) {
            uint64 base = a & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = uvm_2m_pt_cached(pagetable, base);
            if (!pt) return -1;
            uint64 idx = (a - base) >> PGSHIFT;
            for (; a < seg_end; a += PGSIZE, idx++) {
                pte_t pte = pt[idx];
                if (!(pte & PTE_V) || !(pte & PTE_U) || !(pte & PTE_W) ||
                    (pte & PTE_COW) || is_zero_page(PTE2PA(pte)))
                    return -1;
            }
        }
    }
    if (len <= 32 && ((dstva & (PGSIZE - 1)) + len <= PGSIZE)) {
        uint64 va0 = PGROUNDDOWN(dstva);
        uint64 base = va0 & ~((1UL << 21) - 1);
        pte_t *pt = uvm_2m_pt_cached(pagetable, base);
        pte_t pte = pt[(va0 - base) >> PGSHIFT];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        char *dp = (char *)(pa + (dstva - va0));
        uint i = 0;
        for (; i + 8 <= len; i += 8)
            *(uint64 *)(dp + i) = *(const uint64 *)(src + i);
        for (; i < len; i++) dp[i] = src[i];
        return 0;
    }
#ifdef RISCV
    if (len > 32) {
        struct proc *cur = myproc();
        if (cur && pagetable == cur->pagetable) {
            uint64 sv = r_sstatus();
            w_sstatus(sv | SSTATUS_SUM);
            memmove((void *)dstva, src, len);
            w_sstatus(sv);
            return 0;
        }
    }
#endif
    {
        uint64 cur = dstva;
        while (cur < end) {
            uint64 base = cur & ~((1UL << 21) - 1);
            uint64 seg_end = base + (1UL << 21);
            if (seg_end > end) seg_end = end;
            pte_t *pt = uvm_2m_pt_cached(pagetable, base);
            if (!pt) return -1;
            uint64 idx = (cur - base) >> PGSHIFT;
            while (cur < seg_end) {
                uint64 va0 = cur & ~(uint64)(PGSIZE - 1);
                pte_t pte = pt[idx++];
                uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
                pa |= DMWIN_MASK;
#endif
                uint64 n = PGSIZE - (cur - va0);
                if (n > end - cur) n = end - cur;
                memmove((void *)(pa + (cur - va0)), src, (uint)n);
                src += n;
                cur += n;
            }
        }
    }
    return 0;
#endif
}

int copyin_resident(pagetable_t pagetable, char *dst, uint64 srcva, uint len) {
    if (len == 0) return 0;
    /* Single-page fast path covers up to one full page: UDP/socket chunks
     * of 1-4 KiB previously fell into copyin_resident_slow, which walked the
     * leaf table a second time and looped per page just to copy one PTE. */
    if (len <= PGSIZE && ((srcva & (PGSIZE - 1)) + len <= PGSIZE) &&
        srcva < MAXVA && !uva_shadowed(srcva, len)) {
        uint64 va0 = PGROUNDDOWN(srcva);
        pte_t *pt = vm_leaf_pt_inl(pagetable, va0);
        if (!pt) return -1;
        pte_t pte = pt[PX(0, va0)];
        if (!(pte & PTE_V) || !(pte & PTE_U)) return -1;
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        const char *sp = (const char *)(pa + (srcva - va0));
#ifdef LOONGARCH
        if (len >= 32) {
            memmove(dst, sp, len);
            return 0;
        }
#else
        if (len >= 64) {
            memmove(dst, sp, len);
            return 0;
        }
#endif
        if (len == 4) { *(uint32 *)dst = *(const uint32 *)sp; return 0; }
        if (len == 8) { *(uint64 *)dst = *(const uint64 *)sp; return 0; }
        if (len == 1) { *(uint8 *)dst = *(const uint8 *)sp; return 0; }
        /* Small resident copies (lat_ctx 4 B, lat_pipe 1 B, select
         * fd_set/timespec) used to unroll the byte tail into ~14
         * instructions per byte under -funroll-loops.  Split the length
         * into 8/4/2/1 chunks instead: fixed ~10-20 instructions for any
         * size below the memmove threshold. */
        uint i = 0;
#pragma GCC unroll 1
        while (len - i >= 8) {
            *(uint64 *)(dst + i) = *(const uint64 *)(sp + i);
            i += 8;
        }
        if (len - i >= 4) {
            *(uint32 *)(dst + i) = *(const uint32 *)(sp + i);
            i += 4;
        }
        if (len - i >= 2) {
            *(uint16 *)(dst + i) = *(const uint16 *)(sp + i);
            i += 2;
        }
        if (i < len) dst[i] = sp[i];
        return 0;
    }
    return copyin_resident_slow(pagetable, dst, srcva, len);
}

int copyout_resident(pagetable_t pagetable, uint64 dstva, const char *src, uint len) {
    if (len == 0) return 0;
    if (len <= PGSIZE && ((dstva & (PGSIZE - 1)) + len <= PGSIZE) &&
        dstva < MAXVA && !uva_shadowed(dstva, len)) {
        uint64 va0 = PGROUNDDOWN(dstva);
        pte_t *pt = vm_leaf_pt_inl(pagetable, va0);
        if (!pt) return -1;
        pte_t pte = pt[PX(0, va0)];
        if (!(pte & PTE_V) || !(pte & PTE_U) || !(pte & PTE_W) ||
            (pte & PTE_COW) || is_zero_page(PTE2PA(pte))
#ifdef LOONGARCH
            || !(pte & PTE_P)
#endif
            )
            return -1;
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        char *dp = (char *)(pa + (dstva - va0));
#ifdef LOONGARCH
        if (len >= 32) {
            memmove(dp, src, len);
            return 0;
        }
#else
        if (len >= 64) {
            memmove(dp, src, len);
            return 0;
        }
#endif
        if (len == 4) { *(uint32 *)dp = *(const uint32 *)src; return 0; }
        if (len == 8) { *(uint64 *)dp = *(const uint64 *)src; return 0; }
        if (len == 1) { *(uint8 *)dp = *(const uint8 *)src; return 0; }
        uint i = 0;
#pragma GCC unroll 1
        while (len - i >= 8) {
            *(uint64 *)(dp + i) = *(const uint64 *)(src + i);
            i += 8;
        }
        if (len - i >= 4) {
            *(uint32 *)(dp + i) = *(const uint32 *)(src + i);
            i += 4;
        }
        if (len - i >= 2) {
            *(uint16 *)(dp + i) = *(const uint16 *)(src + i);
            i += 2;
        }
        if (i < len) dp[i] = src[i];
        return 0;
    }
#ifdef RISCV
    /* <= PGSIZE copy crossing a 4 KiB boundary: validate the two pages and
     * do one SUM memmove instead of splitting into per-page memmoves. */
    if (len <= PGSIZE && dstva < MAXVA && dstva + len <= MAXVA &&
        !uva_shadowed(dstva, len)) {
        uint64 va0 = PGROUNDDOWN(dstva);
        uint64 va1 = PGROUNDDOWN(dstva + len - 1);
        int ok = 1;
        for (uint64 va = va0; va <= va1; va += PGSIZE) {
            pte_t *pt = vm_leaf_pt_inl(pagetable, va);
            if (!pt) { ok = 0; break; }
            pte_t pte = pt[PX(0, va)];
            if (!(pte & PTE_V) || !(pte & PTE_U) || !(pte & PTE_W) ||
                (pte & PTE_COW) || is_zero_page(PTE2PA(pte))) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            uint64 sv = r_sstatus();
            w_sstatus(sv | SSTATUS_SUM);
            memmove((void *)dstva, src, len);
            w_sstatus(sv);
            return 0;
        }
    }
#endif
    return copyout_resident_slow(pagetable, dstva, src, len);
}

/* Zero-copy socket support: pin a resident user range by reference.
 *
 * Every page in [uva, uva+len) must already be present, user-accessible,
 * non-zero-page, and writable (or already COW).  Writable pages are turned
 * into COW mappings (read-only + PTE_COW, TLB invalidated) and get one extra
 * page reference owned by the caller's zc_seg array.  If the user process
 * later writes to those virtual addresses, cow_break() copies the page and
 * leaves the pinned snapshot intact, so the bytes observed by the peer are
 * exactly those present at pin time (POSIX write/send snapshot semantics).
 * On any validation failure the page table is left untouched and -1 is
 * returned so the caller can fall back to its ordinary copy path. */
int user_pin_range(pagetable_t pt, uint64 uva, uint32 len,
                   struct zc_seg *segs, int max_segs) {
    if (len == 0) return 0;
    uint64 end = uva + len;
    if (end < uva || uva >= MAXVA || end > MAXVA || uva_shadowed(uva, len))
        return -1;
    /* Only private anonymous mappings may be COW-pinned; file/shared/shm
     * mappings rely on their own write-back/visibility rules and are copied
     * through the normal path instead. */
    struct proc *cp = myproc();
    if (!cp || pt != cp->pagetable) return -1;
    struct vma *v = findvma(cp, uva);
    int anon = 0;
    /* MAP_PRIVATE mappings (anonymous or file-backed) have private physical
     * pages once faulted, so COW-pinning preserves their snapshot semantics.
     * MAP_SHARED / shmat mappings are excluded. */
    if (v && v->shm == 0 && !(v->flags & MAP_SHARED) &&
        (v->prot & (PROT_READ | PROT_WRITE)) != 0 &&
        !(v->prot & PROT_EXEC) &&
        uva >= v->addr && end <= v->addr + v->length)
        anon = 1;
    if (!anon && v == 0) {
        if (uva >= USTACK && end <= USTACK_TOP) {
            anon = 1;
        } else {
            struct proc *owner = proc_vma_owner(cp);
            if (owner->heap_start != 0 && uva >= owner->heap_start &&
                end <= owner->sz)
                anon = 1;
        }
    }
    if (!anon) return -1;
#ifdef LOONGARCH
    if (cp->lamm && cp->lamm->dblock) {
        struct la_dblock *db = cp->lamm->dblock;
        if (uva < db->va + LA_DBLOCK_SIZE && end > db->va) return -1;
    }
#endif
    uint64 va0 = PGROUNDDOWN(uva);
    uint64 va_last = PGROUNDDOWN(end - 1);
    uint64 va_end = va_last + PGSIZE;
    int npages = (int)((va_last - va0) / PGSIZE) + 1;
    if (npages > max_segs) return -1;
    /* Validate in 2 MiB leaf-table chunks: one leaf lookup per chunk instead
     * of one per 4 KiB page (iperf/netperf pin 32+ pages per send). */
    uint64 a = va0;
    while (a < va_end) {
        uint64 base = a & ~(uint64)UVM_CHUNK_MASK;
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > va_end) seg_end = va_end;
        pte_t *tbl = uvm_2m_pt_cached(pt, base);
        if (!tbl) return -1;
        uint64 idx = (a - base) >> PGSHIFT;
        uint64 cnt = (seg_end - a) >> PGSHIFT;
        for (uint64 i = 0; i < cnt; i++, idx++) {
            pte_t p = tbl[idx];
            if (!(p & PTE_V) || !(p & PTE_U)) return -1;
            if (!(p & PTE_COW) && !(p & PTE_W)) return -1;
            if (is_zero_page(PTE2PA(p))) return -1;
#ifdef LOONGARCH
            if (!(p & PTE_P)) return -1;
#endif
        }
        a = seg_end;
    }
    uint64 pasbuf[32];
    int pn = 0;
    int si = 0;
    uint64 cur = uva;
    a = va0;
    while (a < va_end) {
        uint64 base = a & ~(uint64)UVM_CHUNK_MASK;
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > va_end) seg_end = va_end;
        pte_t *tbl = uvm_2m_pt_cached(pt, base);
        if (!tbl) return -1;
        uint64 idx = (a - base) >> PGSHIFT;
        uint64 cnt = (seg_end - a) >> PGSHIFT;
        for (uint64 i = 0; i < cnt; i++, idx++) {
            pte_t p = tbl[idx];
            uint64 pa = PTE2PA(p);
            if ((p & PTE_COW) == 0 || (p & COW_WRITE_BITS)) {
                tbl[idx] = (p & ~COW_WRITE_BITS) | PTE_COW;
                cow_flush_tlb_va(pt, a);
            }
            pasbuf[pn++] = pa;
            if (pn == 32) { page_ref_inc_many(pasbuf, pn); pn = 0; }
            uint32 off = (uint32)(cur - a);
            uint32 seglen = PGSIZE - off;
            if (seglen > (uint32)(end - cur)) seglen = (uint32)(end - cur);
            segs[si].pa = pa;
            segs[si].off = off;
            segs[si].len = seglen;
            si++;
            cur += seglen;
            a += PGSIZE;
        }
    }
    if (pn) page_ref_inc_many(pasbuf, pn);
    return si;
}

void zc_release_pages(struct zc_seg *segs, int n) {
    uint64 pas[32];
    int k = 0;
    for (int i = 0; i < n; i++) {
        pas[k++] = segs[i].pa;
        if (k == 32) { kfree_phys_many(pas, k); k = 0; }
    }
    if (k) kfree_phys_many(pas, k);
}

/* Receiver-side zero-copy support.  The destination page must be a private
 * writable anonymous mapping of the current process, resident and non-zero.
 * check validates; replace swaps in the sender's pinned physical page and
 * transfers the caller's zc_seg reference to the new PTE (no inc/dec on the
 * new page), dropping the old page's reference.  The PTE is left read-only
 * + COW so a later user write on either side breaks COW and preserves the
 * POSIX snapshot isolation.  The caller may only call replace after check
 * succeeded (replace does not allocate and cannot fail). */
int user_zc_check_replace(pagetable_t pt, uint64 va) {
    if ((va & (PGSIZE - 1)) != 0) return 0;
    if (va >= MAXVA || va + PGSIZE < va || uva_shadowed(va, PGSIZE))
        return 0;
    struct proc *cp = myproc();
    if (!cp || pt != cp->pagetable) return 0;
    struct vma *v = findvma(cp, va);
    int anon = 0;
    /* MAP_PRIVATE mappings (anonymous mmap or private file-backed, which is
     * how the allocator's large buffers appear here) own private physical
     * pages once faulted, so replacing the page preserves snapshot
     * semantics; MAP_SHARED/shm/exec mappings are excluded. */
    if (v && v->shm == 0 && !(v->flags & MAP_SHARED) &&
        (v->prot & PROT_WRITE) && !(v->prot & PROT_EXEC) &&
        va >= v->addr && va + PGSIZE <= v->addr + v->length)
        anon = 1;
    if (!anon && v == 0) {
        if (va >= USTACK && va + PGSIZE <= USTACK_TOP) {
            anon = 1;
        } else {
            struct proc *owner = proc_vma_owner(cp);
            if (owner->heap_start != 0 && va >= owner->heap_start &&
                va + PGSIZE <= owner->sz)
                anon = 1;
        }
    }
    if (!anon) return 0;
#ifdef LOONGARCH
    if (cp->lamm && cp->lamm->dblock && !cp->lamm->dheap_disabled) {
        struct la_dblock *db = cp->lamm->dblock;
        if (va < db->va + LA_DBLOCK_SIZE && va + PGSIZE > db->va)
            return 0;
    }
#endif
    pte_t *tbl = vm_leaf_pt_inl(pt, va);
    if (!tbl) return 0;
    pte_t p = tbl[PX(0, va)];
    if (!(p & PTE_V) || !(p & PTE_U)) return 0;
#ifdef LOONGARCH
    if (!(p & PTE_P)) return 0;
#endif
    if (!(p & PTE_W) && !(p & PTE_COW)) return 0;
    if (is_zero_page(PTE2PA(p))) return 0;
    return 1;
}

int user_zc_do_replace(pagetable_t pt, uint64 va, uint64 pa) {
    pte_t *tbl = vm_leaf_pt_inl(pt, va);
    if (!tbl) return -1;
    pte_t old = tbl[PX(0, va)];
    uint64 flags = (PTE_FLAGS(old) & ~COW_WRITE_BITS) | PTE_COW | PTE_V;
#ifdef LOONGARCH
    flags |= PTE_P;
#endif
    tbl[PX(0, va)] = PA2PTE(pa) | flags;
    cow_flush_tlb_va(pt, va);
    uint64 oldpa = PTE2PA(old);
    if (!is_zero_page(oldpa)) {
#ifdef LOONGARCH
        uint64 oldva = oldpa | DMWIN_MASK;
#else
        uint64 oldva = oldpa;
#endif
        if (page_ref_dec(oldpa) == 0) kfree((void *)oldva);
    }
    return 0;
}
/* Range forms of the receiver-side zero-copy replace check/commit.  A
 * multi-page receive buffer is validated with one findvma() and one leaf
 * walk per 2 MiB chunk instead of per page, and old pages are released in
 * batches with a single TLB flush for the whole remap. */
int user_zc_check_replace_range(pagetable_t pt, uint64 va, uint64 npages) {
    if (npages == 0) return 1;
    if ((va & (PGSIZE - 1)) != 0) return 0;
    uint64 len = npages * PGSIZE;
    if (len / PGSIZE != npages) return 0;
    uint64 end = va + len;
    if (end < va || va >= MAXVA || end > MAXVA || uva_shadowed(va, len))
        return 0;
    struct proc *cp = myproc();
    if (!cp || pt != cp->pagetable) return 0;
    struct vma *v = findvma(cp, va);
    int anon = 0;
    if (v && v->shm == 0 && !(v->flags & MAP_SHARED) &&
        (v->prot & PROT_WRITE) && !(v->prot & PROT_EXEC) &&
        va >= v->addr && end <= v->addr + v->length)
        anon = 1;
    if (!anon && v == 0) {
        if (va >= USTACK && end <= USTACK_TOP) {
            anon = 1;
        } else {
            struct proc *owner = proc_vma_owner(cp);
            if (owner->heap_start != 0 && va >= owner->heap_start &&
                end <= owner->sz)
                anon = 1;
        }
    }
    if (!anon) return 0;
#ifdef LOONGARCH
    if (cp->lamm && cp->lamm->dblock && !cp->lamm->dheap_disabled) {
        struct la_dblock *db = cp->lamm->dblock;
        if (va < db->va + LA_DBLOCK_SIZE && end > db->va) return 0;
    }
#endif
    uint64 a = va;
    while (a < end) {
        uint64 base = a & ~((1UL << 21) - 1);
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > end) seg_end = end;
        pte_t *tbl = uvm_2m_pt_cached(pt, base);
        if (!tbl) return 0;
        uint64 idx = (a - base) >> PGSHIFT;
        uint64 cnt = (seg_end - a) >> PGSHIFT;
        for (uint64 i = 0; i < cnt; i++, idx++) {
            pte_t p = tbl[idx];
            if (!(p & PTE_V) || !(p & PTE_U)) return 0;
#ifdef LOONGARCH
            if (!(p & PTE_P)) return 0;
#endif
            if (!(p & PTE_W) && !(p & PTE_COW)) return 0;
            if (is_zero_page(PTE2PA(p))) return 0;
        }
        a = seg_end;
    }
    return 1;
}

int user_zc_do_replace_range(pagetable_t pt, uint64 va, int npages,
                             const uint64 *pas) {
    uint64 end = va + (uint64)npages * PGSIZE;
    uint64 dead[32];
    int dn = 0;
    int pi = 0;
    uint64 a = va;
    while (a < end) {
        uint64 base = a & ~((1UL << 21) - 1);
        uint64 seg_end = base + (1UL << 21);
        if (seg_end > end) seg_end = end;
        pte_t *tbl = uvm_2m_pt_cached(pt, base);
        if (!tbl) return -1;
        uint64 idx = (a - base) >> PGSHIFT;
        uint64 cnt = (seg_end - a) >> PGSHIFT;
        for (uint64 i = 0; i < cnt; i++, idx++, pi++) {
            pte_t old = tbl[idx];
            uint64 npa = pas[pi];
            uint64 flags = (PTE_FLAGS(old) & ~COW_WRITE_BITS) | PTE_COW | PTE_V;
#ifdef LOONGARCH
            flags |= PTE_P;
#endif
            tbl[idx] = PA2PTE(npa) | flags;
#ifdef LOONGARCH
            invtlb_va(a + (uint64)((idx - ((a - base) >> PGSHIFT)) * PGSIZE));
#endif
            uint64 oldpa = PTE2PA(old);
            if (!is_zero_page(oldpa)) {
                dead[dn++] = oldpa;
                if (dn == 32) { kfree_phys_many(dead, dn); dn = 0; }
            }
        }
        a = seg_end;
    }
    if (dn) kfree_phys_many(dead, dn);
#ifdef RISCV
    if (npages > 0) cow_flush_tlb();
#endif
    return 0;
}


/* Validate that [va, va+len) is entirely covered by resident writable
 * non-COW user pages so that copyout_resident() cannot fail midway. */
int user_copyout_check(pagetable_t pt, uint64 va, uint32 len) {
    if (len == 0) return 0;
    uint64 end = va + len;
    if (end < va || va >= MAXVA || end > MAXVA || uva_shadowed(va, len))
        return -1;
    for (uint64 a = PGROUNDDOWN(va); a < end; a += PGSIZE) {
        pte_t *tbl = vm_leaf_pt_inl(pt, a);
        if (!tbl) return -1;
        pte_t p = tbl[PX(0, a)];
        if (!(p & PTE_V) || !(p & PTE_U) || !(p & PTE_W) ||
            (p & PTE_COW) || is_zero_page(PTE2PA(p))
#ifdef LOONGARCH
            || !(p & PTE_P)
#endif
            )
            return -1;
    }
    return 0;
}

/* v2265: check whether a resident user range is all zero through the direct
 * map; returns 1 all-zero, 0 nonzero, -1 if not resident/fallback. */
int user_all_zero_resident(pagetable_t pagetable, uint64 addr, int n) {
    if (n <= 0) return 1;
    uint64 end = addr + (uint64)n;
    if (addr >= MAXVA || end > MAXVA || end < addr || uva_shadowed(addr, (uint64)n))
        return -1;
    uint64 base = addr & ~((1UL << 21) - 1);
    if (end > base + (1UL << 21)) return -1;
    pte_t *pt = uvm_2m_pt_cached(pagetable, base);
    if (!pt) return -1;
    int all_zp = 1;
    for (uint64 a = PGROUNDDOWN(addr); a < end; a += PGSIZE) {
        pte_t pte = pt[(a - base) / PGSIZE];
        if (!(pte & PTE_V) || !(pte & PTE_U)) return -1;
        /* A page mapped to the shared zero page is all-zero by construction:
         * skip reading its bytes (lat_fs writes zero pages). */
        if (!is_zero_page(PTE2PA(pte))) all_zp = 0;
    }
    if (all_zp) return 1;
    uint64 cur = addr;
    int left = n;
    const char *run = 0;
    uint64 run_len = 0;
    while (left > 0) {
        uint64 va0 = PGROUNDDOWN(cur);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 off = cur - va0;
        uint64 chunk = PGSIZE - off;
        if (chunk > (uint64)left) chunk = (uint64)left;
        if (is_zero_page(PTE2PA(pte))) {
            /* Zero-page-mapped chunks are all-zero by construction; flush
             * any pending contiguous run before skipping the hole. */
            if (run_len) {
                if (!mem_is_zero(run, run_len)) return 0;
                run_len = 0;
            }
            cur += chunk;
            left -= (int)chunk;
            continue;
        }
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        const char *q = (const char *)(pa + off);
        if (run_len && q == run + run_len &&
            run_len + chunk <= 0xffffffffULL) {
            run_len += chunk;
        } else {
            if (run_len && !mem_is_zero(run, run_len)) return 0;
            run = q;
            run_len = chunk;
        }
        cur += chunk;
        left -= (int)chunk;
    }
    if (run_len && !mem_is_zero(run, run_len)) return 0;
    return 1;
}

int copyin_faulted(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len) {
    if (len == 0) return 0;
#ifdef RISCV
    if (len <= 0xffffffffULL &&
        copyin_resident(pagetable, dst, srcva, (uint)len) == 0)
        return 0;
    uint64 sv = r_sstatus();
    w_sstatus(sv | SSTATUS_SUM);
    memmove(dst, (void *)srcva, len);
    w_sstatus(sv);
    return 0;
#else
    /* Caller prefaulted.  Resolve the range through the LoongArch direct-map
     * (DMW) batch copy helper (one leaf-table validation pass + coalesced
     * LASX memmove); a kernel-mode access through the user VA itself can hit
     * a stale invalid TLB entry and kerneltrap. */
    if (len <= 0xffffffffULL &&
        copyin_resident(pagetable, dst, srcva, (uint)len) == 0)
        return 0;
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(srcva);
        uint64 pa0 = walkaddr(pagetable, va0);
        if (pa0 == 0) return -1;
        uint64 n = PGSIZE - (srcva - va0);
        if (n > len) n = len;
        memmove(dst, (void *)(pa0 + (srcva - va0)), n);
        len -= n;
        dst += n;
        srcva = va0 + PGSIZE;
    }
    return 0;
#endif
}

int copyout_faulted(pagetable_t pagetable, uint64 dstva, char *src, uint64 len) {
    if (len == 0) return 0;
#ifdef RISCV
    if (len <= 0xffffffffULL &&
        copyout_resident(pagetable, dstva, src, (uint)len) == 0)
        return 0;
    /* v2220: single 2MB leaf-table lookup replaces per-page walk(). */
    {
        uint64 end = dstva + len;
        if (dstva < MAXVA && end <= MAXVA && end >= dstva &&
            !uva_shadowed(dstva, len)) {
            uint64 base = dstva & ~((1UL << 21) - 1);
            if (end <= base + (1UL << 21)) {
                pte_t *pt = uvm_2m_pt_cached(pagetable, base);
                if (pt) {
                    int ok = 1;
                    for (uint64 a = PGROUNDDOWN(dstva); a < end; a += PGSIZE) {
                        pte_t pte = pt[(a - base) / PGSIZE];
                        if (!(pte & PTE_V) || (pte & PTE_COW) || !(pte & PTE_W)) {
                            ok = 0;
                            break;
                        }
                    }
                    if (ok) {
                        uint64 sv = r_sstatus();
                        w_sstatus(sv | SSTATUS_SUM);
                        memmove((void *)dstva, src, len);
                        w_sstatus(sv);
                        return 0;
                    }
                }
            }
        }
    }
    for (uint64 a = PGROUNDDOWN(dstva); a < dstva + len; a += PGSIZE) {
        pte_t *cpte = walk(pagetable, a, 0);
        if (cpte == 0 || (*cpte & PTE_V) == 0) return -1;
        if ((*cpte & PTE_COW) && cow_break(pagetable, a) < 0) return -1;
        if ((*cpte & PTE_W) == 0) return -1;
    }
    uint64 sv = r_sstatus();
    w_sstatus(sv | SSTATUS_SUM);
    memmove((void *)dstva, src, len);
    w_sstatus(sv);
    return 0;
#else
    /* One walk per page in the fallback (COW break / zero page / error);
     * common resident ranges go through the batched DMW copy helper, which
     * also handles ranges spanning multiple 2MB leaf tables.  A kernel-mode
     * store through the user VA is avoided: stale invalid TLB entries turn
     * it into a kerneltrap (LTP read02). */
    if (len <= 0xffffffffULL &&
        copyout_resident(pagetable, dstva, src, (uint)len) == 0)
        return 0;
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(dstva);
        pte_t *cpte = walk(pagetable, va0, 0);
        if (cpte == 0 || (*cpte & PTE_V) == 0 || (*cpte & PTE_P) == 0)
            return -1;
        if ((*cpte & PTE_COW) && cow_break(pagetable, va0) < 0) return -1;
        if ((*cpte & PTE_W) == 0) return -1;
        if (is_zero_page(PTE2PA(*cpte))) return -1;
        uint64 pa = PTE2PA(*cpte) | DMWIN_MASK;
        uint64 n = PGSIZE - (dstva - va0);
        if (n > len) n = len;
        memmove((void *)(pa + (dstva - va0)), src, n);
        len -= n;
        src += n;
        dstva = va0 + PGSIZE;
    }
    return 0;
#endif
}

int copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len) {
    uint64 n, va0, pa0;
    uint64 original_len = len;
#ifdef RISCV
    /* v2259: resident copies go through the direct map with one leaf-table
     * walk; avoids user_prefault duplication and the 3 SUM CSR instructions
     * (r_sstatus + set + clear) per call.  Non-resident/COW ranges fall
     * through to the historical path below. */
    if (len <= 0xffffffffULL &&
        copyout_resident(pagetable, dstva, src, (uint)len) == 0)
        return 0;
#endif

#ifdef RISCV
    /*
     * v21.34: SUM fast path (see copyin).  COW pages must be broken before
     * the S-mode store; everything else is already faulted and mapped.
     */
    {
        struct proc *pp = myproc();
        if (pp != 0 && pagetable == pp->pagetable && len >= 512 &&
            (dstva + len) > dstva) {
            if (user_prefault(pagetable, dstva, len) != 0) return -1;
            int ok = 1;
            for (uint64 a = PGROUNDDOWN(dstva); a < dstva + len; a += PGSIZE) {
                pte_t *cpte = walk(pagetable, a, 0);
                if (cpte == 0 || (*cpte & PTE_V) == 0) { ok = 0; break; }
                if ((*cpte & PTE_COW) && cow_break(pagetable, a) < 0) { ok = 0; break; }
                /* A read-only PTE would take an S-mode store fault under
                 * SUM; keep the historical behaviour of the slow path. */
                if ((*cpte & PTE_W) == 0) { ok = 0; break; }
            }
            if (ok) {
                uint64 sv = r_sstatus();
                w_sstatus(sv | SSTATUS_SUM);
                memmove((void *)dstva, src, len);
                w_sstatus(sv);
                return 0;
            }
        }
    }
#endif
#ifdef LOONGARCH
    /* v2330: resident copies use the batched DMW helper (multi-2MB leaf
     * validation + contiguous-run coalescing).  COW / zero-page / read-only
     * / non-resident ranges fall through to the historical per-page path. */
    if (len <= 0xffffffffULL &&
        copyout_resident(pagetable, dstva, src, (uint)len) == 0)
        return 0;
#endif

    while (len > 0) {
        va0 = PGROUNDDOWN(dstva);
        pte_t *cpte = walk(pagetable, va0, 0);
        pa0 = 0;
        if (cpte && (*cpte & PTE_V) && (*cpte & PTE_U)) {
            if (*cpte & PTE_COW) {
                if (cow_break(pagetable, va0) < 0)
                    return -1;
                cpte = walk(pagetable, va0, 0);
                if (!cpte || (*cpte & PTE_V) == 0) cpte = 0;
            }
            if (cpte) {
                pa0 = PTE2PA(*cpte);
#ifdef LOONGARCH
                pa0 |= DMWIN_MASK;
#endif
            }
        }
        if (pa0 == 0) {
            // Try lazy allocation for user pages
            if (!vmatrylazytouch(va0)) {
                printf(
                    "copyout failed: va0 = %lx, dstva = %lx, remaining len = %ld, copied = %ld\n",
                    va0, dstva, len, original_len - len);
                return -1;
            }
            // Retry after lazy allocation
            cpte = walk(pagetable, va0, 0);
            if (cpte == 0 || (*cpte & PTE_V) == 0 || (*cpte & PTE_U) == 0) {
                printf("copyout failed after lazy touch: va0 = %lx\n", va0);
                return -1;
            }
            pa0 = PTE2PA(*cpte);
#ifdef LOONGARCH
            pa0 |= DMWIN_MASK;
#endif
        }
        /*
         * v21.47: the shared read-only zero page is mapped read-only in every
         * process, so a kernel store here would corrupt it for all of them
         * (Linux serves a read() into a PROT_READ mapping with EFAULT).
         */
        if (is_zero_page(pa0)) return -1;
        n = PGSIZE - (dstva - va0);
        if (n > len) n = len;
        memmove((void *)(pa0 + (dstva - va0)), src, n);

        len -= n;
        src += n;
        dstva = va0 + PGSIZE;
    }
    return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len) {
    uint64 n, va0, pa0;
#ifdef RISCV
    if (len <= 0xffffffffULL &&
        copyin_resident(pagetable, dst, srcva, (uint)len) == 0)
        return 0;
#endif

#ifdef RISCV
    /*
     * v21.34: SUM fast path.  The kernel runs on the process's own page
     * table (non-KPTI design), so with sstatus.SUM a single memmove can
     * read the whole user range instead of one walk + 4 KiB memmove per
     * page (the socket loopback hit ~316 MB/s on the per-page path).
     */
    {
        struct proc *pp = myproc();
        if (pp != 0 && pagetable == pp->pagetable && len >= 512 &&
            (srcva + len) > srcva) {
            if (user_prefault(pagetable, srcva, len) != 0) return -1;
            uint64 sv = r_sstatus();
            w_sstatus(sv | SSTATUS_SUM);
            memmove(dst, (void *)srcva, len);
            w_sstatus(sv);
            return 0;
        }
    }
#endif
#ifdef LOONGARCH
    /* v2330: resident copies use the batched DMW helper (multi-2MB leaf
     * validation + contiguous-run coalescing).  Non-resident ranges fall
     * through to the historical lazy-touch path. */
    if (len <= 0xffffffffULL &&
        copyin_resident(pagetable, dst, srcva, (uint)len) == 0)
        return 0;
#endif

    while (len > 0) {
        va0 = PGROUNDDOWN(srcva);
        pa0 = walkaddr(pagetable, va0);
        if (pa0 == 0) {
            /*
             * User buffers can live on a lazily populated file-backed page
             * (glibc's mmapped libc rodata contains "/etc/nsswitch.conf").
             * copyout() already faults such pages in; copyin()/copyinstr()
             * must too, otherwise argstr() returns -EINVAL and NSS fails
             * before it ever opens /etc/passwd.
             */
            struct proc *p = myproc();
            if (p == 0 || pagetable != p->pagetable || !vmatrylazytouch(va0))
                return -1;
            pa0 = walkaddr(pagetable, va0);
            if (pa0 == 0) return -1;
        }
        n = PGSIZE - (srcva - va0);
        if (n > len) n = len;
        memmove(dst, (void *)(pa0 + (srcva - va0)), n);

        len -= n;
        dst += n;
        srcva = va0 + PGSIZE;
    }
    return 0;
}

/* v2210: zero a user range whose pages are already resident.  A zero-filled
 * ramfs read used to copy every 4 KiB chunk from a static zero page; memset
 * through the resolved physical/DMW alias halves the memory traffic (load +
 * store) and removes the per-chunk call overhead (bw_file_rd open2close). */
int zeroout_faulted(pagetable_t pagetable, uint64 dstva, uint64 len)
{
    /* v2226: reuse the 2MB leaf table across pages instead of a full
     * three-level walk per 4 KiB page. */
    uint64 cur_base = (uint64)-1;
    pte_t *cur_pt = 0;
    char *run = 0;
    uint64 run_len = 0;
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(dstva);
        uint64 pa0 = 0;
        if (dstva < MAXVA && !uva_shadowed(dstva, 1)) {
            uint64 base = va0 & ~((1UL << 21) - 1);
            if (base != cur_base) {
                cur_base = base;
                cur_pt = uvm_2m_pt_cached(pagetable, base);
            }
            if (cur_pt) {
                pte_t pte = cur_pt[(va0 - base) / PGSIZE];
                if ((pte & PTE_V) && (pte & PTE_U)) {
                    uint64 zpa = PTE2PA(pte);
                    if (is_zero_page(zpa)) {
                        if (run_len) {
                            memset(run, 0, (uint)run_len);
                            run_len = 0;
                        }
                        uint64 n = PGSIZE - (dstva - va0);
                        if (n > len) n = len;
                        dstva += n;
                        len -= n;
                        continue;
                    }
                    pa0 = zpa;
#ifdef LOONGARCH
                    pa0 |= DMWIN_MASK;
#endif
                }
            }
        } else {
            cur_base = (uint64)-1;
            cur_pt = 0;
        }
        if (pa0 == 0) {
            if (run_len) memset(run, 0, (uint)run_len);
            return -1;
        }
        uint64 n = PGSIZE - (dstva - va0);
        if (n > len) n = len;
        char *q = (char *)(pa0 + (dstva - va0));
        if (run_len && q == run + run_len &&
            run_len + n <= 0xffffffffULL) {
            run_len += n;
        } else {
            if (run_len) memset(run, 0, (uint)run_len);
            run = q;
            run_len = n;
        }
        dstva += n;
        len -= n;
    }
    if (run_len) memset(run, 0, (uint)run_len);
    return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max) {
    uint64 n, va0, pa0;
    int got_null = 0;
    int tlen = 0;
    uint64 str_base = (uint64)-1;
    pte_t *str_pt = 0;

    while (got_null == 0 && max > 0) {
        va0 = PGROUNDDOWN(srcva);
        uint64 b2 = va0 & ~UVM_CHUNK_MASK;
        if (b2 != str_base) {
            str_base = b2;
            str_pt = (srcva < MAXVA) ? uvm_2m_pt_cached(pagetable, b2) : 0;
        }
        pa0 = 0;
        if (str_pt) {
            pte_t pte = str_pt[(va0 - b2) / PGSIZE];
            if ((pte & PTE_V) && (pte & PTE_U)) {
                pa0 = PTE2PA(pte);
#ifdef LOONGARCH
                pa0 |= DMWIN_MASK;
#endif
            }
        }
        if (pa0 == 0) {
            pa0 = walkaddr(pagetable, va0);
        }
        if (pa0 == 0) {
            struct proc *p = myproc();
            if (p == 0 || pagetable != p->pagetable || !vmatrylazytouch(va0))
                return -1;
            pa0 = walkaddr(pagetable, va0);
            if (pa0 == 0) return -1;
        }
        n = PGSIZE - (srcva - va0);
        if (n > max) n = max;

        char *p = (char *)(pa0 + (srcva - va0));
        /* v2215: scan for NUL a word at a time, then memmove the prefix;
         * lets openat/unlinkat/exec path fetch stride 8 bytes per loop. */
        uint64 k = 0;
        while (k + 8 <= n) {
            uint64 w = *(const uint64 *)(p + k);
            if (((w - 0x0101010101010101ULL) & ~w & 0x8080808080808080ULL) != 0)
                break;
            k += 8;
        }
        while (k < n && p[k] != '\0') k++;
        if (k > 0) {
            memmove(dst, p, k);
            dst += k;
            tlen += (int)k;
            max -= k;
        }
        if (k < n) {
            *dst = '\0';
            got_null = 1;
            break;
        }
        srcva = va0 + PGSIZE;
    }
    if (got_null) {
        return tlen;
    } else {
        return -1;
    }
}

uint64 kwalkaddr(uint64 va) {
    pagetable_t kpt = kernel_pagetable;
    uint64 off = va % PGSIZE;
    pte_t *pte;
    uint64 pa;

#ifdef LOONGARCH
    /*
     * v21.15 non-KPTI (LA): the kernel stack is a DMW address (0x9000...),
     * which is above MAXVA and therefore not walkable.  DMW addresses are a
     * direct map, so the physical address is just the low part.  Needed by
     * virtio_disk_rw()'s descriptor for the on-stack virtio_blk_outhdr.
     */
    if (va & VIRT_DMWIN_MASK) return VIRT2PHY(va);
#endif
    pte = walk(kpt, va, 0);
    if (pte == 0) panic("kvmpa");
    if ((*pte & PTE_V) == 0) panic("kvmpa");
    pa = PTE2PA(*pte);
    return pa + off;
}

// void
// vmaunmap(pagetable_t pagetable, uint64 va, uint64 nbytes, struct vma *v)
// {
//   uint64 a;
//   pte_t *pte;
//   struct ext4_file *file = (struct ext4_file *)v->f->f_extfile;
//   printf("file->fsize = %ld\n", file->fsize);
//   for(a = va; a < va + nbytes; a += PGSIZE){
//     if((pte = walk(pagetable, a, 0)) == 0) continue;
//     if(PTE_FLAGS(*pte) == PTE_V) panic("sys_munmap: not a leaf");
//     if(*pte & PTE_V){
// #ifdef RISCV
//         uint64 pa = PTE2PA(*pte);
// #elif defined(LOONGARCH)
//         uint64 pa = PTE2PA(*pte) | DMWIN_MASK;
// #endif
//       if((*pte & PTE_D) && (v->flags & MAP_SHARED) && v->f != NULL) { // dirty, need to write
//       back to disk
//         uint64 aoff = a - v->addr; // offset relative to the start of memory range
//         if(aoff < 0) { // if the first page is not a full 4k page
//           printf("here1\n");
//           get_fops()->writeat(v->f, pa + (-aoff), PGSIZE + aoff, v->offset);
//         } else if(aoff + PGSIZE > file->fsize){  // if the last page is not a full 4k page
//           printf("here2\n");
//           get_fops()->writeat(v->f, pa, file->fsize - aoff, v->offset + aoff);
//         } else { // full 4k pages
//           printf("here3\n");
//           get_fops()->writeat(v->f, pa, PGSIZE, v->offset + aoff);
//         }
//       }
//       kfree((void*)pa);
//       *pte = 0;
//     }
//   }
// }

/* a66: maintain the faulted-page hull of a VMA.  Every path that installs a
 * present PTE into a VMA range notes the pages here (single fault, anonymous
 * batch, file/zero fault-around window, shmat, remote process_vm touch), so
 * vmaunmap() never has to scan untouched megabytes of a lazy thread stack. */
void vma_note_mapped(struct vma *v, uint64 va, uint64 len) {
    if (!v || len == 0) return;
    if (va + len < va) return;
    uint64 lo = PGROUNDDOWN(va);
    uint64 hi = PGROUNDUP(va + len);
    if (hi <= lo) return;
    if (!v->mapped || v->mapped_lo >= v->mapped_hi) {
        v->mapped = 1;
        v->mapped_lo = lo;
        v->mapped_hi = hi;
        return;
    }
    if (lo < v->mapped_lo) v->mapped_lo = lo;
    if (hi > v->mapped_hi) v->mapped_hi = hi;
}

/* Read-only MAP_SHARED ramfs mapping: map the file's linear data pages
 * directly instead of allocating a private frame and copying.  Only full
 * pages inside the file are eligible; partial last pages use the copy path. */
int ramfs_try_map_file(struct proc *p, struct vma *v, uint64 va_aligned, int perm) {
    if (p == 0 || v == 0 || v->f == 0 || v->f->f_type != FD_RAMFS) return 0;
    if (!(v->flags & MAP_SHARED)) return 0;
    if (v->prot & (PROT_WRITE | PROT_EXEC)) return 0;
    if (!(v->prot & PROT_READ)) return 0;
    uint64 w0 = va_aligned & ~((uint64)16 * PGSIZE - 1);
    uint64 w1 = w0 + (uint64)16 * PGSIZE;
    uint64 vs = v->addr, ve = v->addr + v->length;
    if (w0 < vs) w0 = vs;
    if (w1 > ve) w1 = ve;
    int mapped = 0;
    for (uint64 a = w0; a < w1; a += PGSIZE) {
        pte_t *tp = walk(p->pagetable, a, 1);
        if (tp == 0) break;
        if (*tp & PTE_V) {
            if (a == va_aligned) mapped = 1;
            continue;
        }
        uint64 pa = 0;
        if (!ramfs_file_direct_pa(v->f, v->offset + (a - v->addr), &pa)) {
            if (a == va_aligned) break;
            break;
        }
        *tp = PA2PTE(pa) | perm | PTE_V;
        page_ref_pin_file(pa);
        mapped = 1;
    }
    if (mapped) vma_note_mapped(v, w0, w1 - w0);
    return mapped;
}


/* Re-clip the faulted hull after a VMA is trimmed or split. */
void vma_mapped_clamp(struct vma *v) {
    if (!v || !v->mapped) return;
    if (v->mapped_lo >= v->mapped_hi) {
        v->mapped = 0;
        v->mapped_lo = 0;
        v->mapped_hi = 0;
        return;
    }
    uint64 vs = v->addr, ve = vs + v->length;
    if (v->mapped_lo < vs) v->mapped_lo = vs;
    if (v->mapped_hi > ve) v->mapped_hi = ve;
    if (v->mapped_lo >= v->mapped_hi) {
        v->mapped = 0;
        v->mapped_lo = 0;
        v->mapped_hi = 0;
    }
}

/* Drop [u0,u1) from the faulted hull after unmapping it.  A hole punched in
 * the middle keeps the conservative hull (scanning a few empty slots is
 * cheaper and safer than splitting the hull). */
static void vma_mapped_trim(struct vma *v, uint64 u0, uint64 u1) {
    if (!v || !v->mapped || u1 <= u0) return;
    if (u1 <= v->mapped_lo || u0 >= v->mapped_hi) return;
    if (u0 <= v->mapped_lo && u1 >= v->mapped_hi) {
        v->mapped = 0;
        v->mapped_lo = 0;
        v->mapped_hi = 0;
        return;
    }
    if (u0 <= v->mapped_lo) v->mapped_lo = u1;
    else if (u1 >= v->mapped_hi) v->mapped_hi = u0;
    if (v->mapped_lo >= v->mapped_hi) {
        v->mapped = 0;
        v->mapped_lo = 0;
        v->mapped_hi = 0;
    }
}

/* a66: small 3-way direct-mapped VMA address cache in struct proc padding.
 * It is strictly an accelerator: every candidate is re-validated (valid and
 * exact start address) before use, so stale entries can only cause a miss. */
static inline uint32 vma_cache_bucket(uint64 addr) {
    uint64 x = (addr >> PGSHIFT) * 0x9E3779B97F4A7C15ULL;
    return (uint32)(x >> 56);
}

void vma_cache_put(struct proc *vo, int slot) {
    if (!vo || slot < 0 || slot >= vo->vma_n) return;
    struct vma *v = &vo->vmas[slot];
    if (!v->valid) return;
    uint32 b = vma_cache_bucket(v->addr);
    int16_t *c = &vo->vma_cache[b * 3];
    if (c[0] == (int16_t)slot || c[1] == (int16_t)slot ||
        c[2] == (int16_t)slot) return;
    c[2] = c[1];
    c[1] = c[0];
    c[0] = (int16_t)slot;
}

int vma_cache_find(struct proc *vo, uint64 addr) {
    if (!vo) return -1;
    uint32 b = vma_cache_bucket(addr);
    int16_t *c = &vo->vma_cache[b * 3];
    for (int k = 0; k < 3; k++) {
        int s = (int)c[k];
        if (s >= 0 && s < vo->vma_n) {
            struct vma *v = &vo->vmas[s];
            if (v->valid && v->addr == addr) return s;
        }
    }
    return -1;
}

/* Unmap one leaf PTE; returns 1 when a present mapping was removed. */
static int vmaunmap_pte(uint64 a, pte_t *pte, struct vma *v, int inv) {
    if (PTE_FLAGS(*pte) == PTE_V) panic("sys_munmap: not a leaf");
    if (!(*pte & PTE_V)) return 0;
#ifdef RISCV
    uint64 pa = PTE2PA(*pte);
#elif defined(LOONGARCH)
    uint64 pa = PTE2PA(*pte) | DMWIN_MASK;
#endif

    if ((*pte & PTE_D) && (v->flags & MAP_SHARED) && v->f != NULL) {
        uint64 aoff = a - v->addr;  // offset relative to the start of memory range
        if (aoff < 0) {             // if the first page is not a full 4k page
            get_fops()->writeat(v->f, pa + (-aoff), PGSIZE + aoff, v->offset);
        } else if (aoff + PGSIZE > v->length) {  // if the last page is not a full 4k page
            get_fops()->writeat(v->f, pa, v->length - aoff, v->offset + aoff);
        } else {  // full 4k pages
            get_fops()->writeat(v->f, pa, PGSIZE, v->offset + aoff);
        }
    }
    /* B92: vmatrylazytouch() allocates a private page for every
     * file-backed MAP_SHARED fault, so after the write-back above
     * the page must be freed as well.  Only shmat() VMAs (v->shm)
     * map pages owned by the shared-memory segment; those are
     * released by the segment, never here. */
    if (!(v->flags & MAP_SHARED) || v->shm == 0) {
        uint64 phy = PTE2PA(*pte);
        if (page_ref_dec(phy) == 0)
            kfree((void *)pa);
    }
    *pte = 0;
    if (inv) {
#ifdef RISCV
        sfence_vma_va(a);
#else
        invtlb_va(a);
#endif
    } else {
        (void)inv;
    }
    return 1;
}

/* Returns the number of present PTEs that were removed.  Callers that share
 * the page table with a live process (munmap) must flush the TLB only when
 * this is non-zero; unmapping a lazily mapped pthread stack usually removes
 * nothing. */
int vmaunmap(pagetable_t pagetable, uint64 va, uint64 nbytes, struct vma *v) {
    if (v != 0 && !v->mapped) return 0;
    uint64 orig_va = va, orig_end = va + nbytes;
    uint64 end = orig_end;
    uint64 a = va;
    /* a66: scan only the VMA's faulted hull when it is known. */
    if (v != 0 && v->mapped_lo < v->mapped_hi) {
        if (a < v->mapped_lo) a = v->mapped_lo;
        if (end > v->mapped_hi) end = v->mapped_hi;
        if (a >= end) {
            vma_mapped_trim(v, orig_va, orig_end);
            return 0;
        }
    }
    int removed = 0;
#if defined(LOONGARCH) || defined(RISCV)
    int cur = (myproc() != 0 && pagetable == myproc()->pagetable);
#else
    int cur = 0;
#endif
    /* v2280: QEMU implements sfence.vma as a full TLB flush, so per-page
     * invalidation multiplies flushes on RV.  LA invtlb_va is targeted. */
    int inv = 0;
    /* Non-shmat mappings free their (private) physical pages here; clean
     * MAP_SHARED file pages need no writeback either, so batch those too and
     * only take the per-page vmaunmap_pte path for dirty shared pages.
     * Collect leaves and drop the page references / free them in batches
     * (one page_ref_lock and one buddy_lock per 32 pages instead of per page). */
    int batch_ok = (v != 0 && v->shm == 0);
    uint64 fb[32];
    int nfb = 0;

    while (a < end) {
        /* Locate the 2MB leaf table for the chunk containing a.  munmap of
         * a pthread stack is routinely misaligned (8MB minus a guard page),
         * so the chunk base is computed by masking, not by waiting for a to
         * reach a 2MB boundary; otherwise the entire head chunk falls back
         * to a full four-level walk per 4KB page. */
        uint64 base = a & ~(uint64)UVM_CHUNK_MASK;
        uint64 lim = base + (1UL << 21);
        if (lim > end || lim < base) lim = end;
        pte_t *pt = uvm_2m_pt_cached(pagetable, base);
        if (pt == 0) {
            uint64 he = uvm_hole_end(pagetable, base);
            if (he > a) {
                a = he < end ? he : end;
                continue;
            }
            /* 2MB leaf (never produced for user space) or an odd level:
             * let walk() decide page by page for this chunk. */
            for (; a < lim; a += PGSIZE) {
                pte_t *pte = walk(pagetable, a, 0);
                if (pte) removed += vmaunmap_pte(a, pte, v, inv);
            }
            continue;
        }
        uint64 idx = (a - base) >> PGSHIFT;
        uint64 iend = idx + ((lim - a) >> PGSHIFT);
        while (idx < iend) {
            /* Most entries of a lazy pthread-stack leaf table are empty:
             * fold 8 PTEs into one union check before testing them
             * individually (same trick as freewalk). */
            if ((idx & 7) == 0 && idx + 8 <= iend) {
                pte_t *q = &pt[idx];
                pte_t any = q[0] | q[1] | q[2] | q[3] |
                            q[4] | q[5] | q[6] | q[7];
                if ((any & PTE_V) == 0) {
                    idx += 8;
                    continue;
                }
                for (int j = 0; j < 8; j++) {
                    pte_t *pte = &q[j];
                    if ((*pte & PTE_V) == 0) continue;
                    if (PTE_FLAGS(*pte) == PTE_V) panic("sys_munmap: not a leaf");
                    if (batch_ok &&
                        !((*pte & PTE_D) && (v->flags & MAP_SHARED) && v->f != NULL)) {
                        fb[nfb++] = PTE2PA(*pte);
                        *pte = 0;
                        removed++;
                        if (nfb == 32) {
                            kfree_phys_many(fb, nfb);
                            nfb = 0;
                        }
                        continue;
                    }
                    removed += vmaunmap_pte(base + (idx + (uint64)j) * PGSIZE, pte, v, inv);
                }
                idx += 8;
                continue;
            }
            pte_t *pte = &pt[idx];
            if (*pte & PTE_V) {
                if (PTE_FLAGS(*pte) == PTE_V) panic("sys_munmap: not a leaf");
                if (batch_ok &&
                    !((*pte & PTE_D) && (v->flags & MAP_SHARED) && v->f != NULL)) {
                    fb[nfb++] = PTE2PA(*pte);
                    *pte = 0;
                    removed++;
                    if (nfb == 32) {
                        kfree_phys_many(fb, nfb);
                        nfb = 0;
                    }
                } else {
                    removed += vmaunmap_pte(base + idx * PGSIZE, pte, v, inv);
                }
            }
            idx++;
        }
        a = lim;
    }
    if (nfb) kfree_phys_many(fb, nfb);
    if (v != 0) vma_mapped_trim(v, orig_va, orig_end);
#if defined(LOONGARCH) || defined(RISCV)
    if (cur && removed > 0 && !inv) {
#ifdef RISCV
        sfence_vma();
#else
        asm volatile("invtlb 0x0,$zero,$zero");
#endif
    }
#endif
    return removed;
}
