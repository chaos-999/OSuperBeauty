#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "platform.h"
#include "defs.h"
#include <fs/vfs/fs.h>
#include <mem.h>
#ifdef LOONGARCH
#include <dev/pci/pci.h>
#endif

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[];  // trampoline.S


#ifdef LOONGARCH
/* LA huge-TLB metadata shared with kernel/trap/la/tlbrefill.S. */
volatile uint64 la_h_code_va;
volatile uint64 la_h_code_span;
volatile uint64 la_h_code_limit;
volatile uint64 la_h_code_n;
volatile uint64 la_h_code_end[4];
volatile uint64 la_h_code_elo0[4];
volatile uint64 la_h_code_elo1[4];
volatile uint64 la_h_code_ps[4];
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
    for (int i = 0; i < LA_MAX_CODE_WIN; i++) {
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
        struct la_dblock *db = la_dblock_alloc(old->dblock->va);
        if (!db) { la_mm_put(m); return 0; }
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
    if (im && im->code_ok && im->code_n > 0) {
        la_h_code_va = im->code_va;
        la_h_code_span = im->code_span;
        la_h_code_limit = im->code_va + im->code_span;
        la_h_code_n = (uint64)im->code_n;
        uint64 end = im->code_va;
        for (int i = 0; i < LA_MAX_CODE_WIN; i++) {
            if (i < im->code_n) end += im->code_size[i];
            la_h_code_end[i] = end;
            la_h_code_elo0[i] = im->code_elo0[i];
            la_h_code_elo1[i] = im->code_elo1[i];
            la_h_code_ps[i] = im->code_ps[i];
        }
    } else {
        la_h_code_va = 0;
        la_h_code_span = 0;
        la_h_code_limit = 0;
        la_h_code_n = 0;
    }
    if (m && m->dblock && !m->dheap_disabled &&
        p->sz >= m->dblock->va + LA_DBLOCK_SIZE) {
        la_h_data_va = m->dblock->va;
        la_h_data_limit = m->dblock->va + LA_DBLOCK_SIZE;
        la_h_data_elo = PA2PTE(m->dblock->mem) | PTE_V | PTE_PLV | PTE_MAT | PTE_D;
    } else {
        la_h_data_va = 0;
        la_h_data_limit = 0;
        la_h_data_elo = 0;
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
    if (!db) return;
    for (uint64 a = db->va; a < db->va + LA_DBLOCK_SIZE; a += PGSIZE) {
        pte_t *pte = walk(p->pagetable, a, 1);
        if (!pte) continue;
        if (*pte & PTE_V) continue;
        uint64 off = a - db->va;
        *pte = PA2PTE(db->mem + off) | la_vm_perm_wr() | PTE_V;
    }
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
    /* Remap child window pages to its private copy (writable). */
    for (uint64 a = cdb->va; a < cdb->va + LA_DBLOCK_SIZE; a += PGSIZE) {
        pte_t *cpte = walk(np->pagetable, a, 0);
        if (!cpte || (*cpte & PTE_V) == 0) continue;
        if (PTE_FLAGS(*cpte) == PTE_V) continue;
        uint64 flags = PTE_FLAGS(*cpte);
        if (flags & PTE_COW) {
            flags = (flags & ~PTE_COW) | PTE_W | PTE_D;
        }
        uint64 off = a - cdb->va;
        *cpte = PA2PTE(cdb->mem + off) | flags;
    }
    /* Parent no longer shares: restore its window PTEs to writable. */
    struct la_dblock *pdb = (p && p->lamm) ? p->lamm->dblock : 0;
    if (pdb && pdb->va == cdb->va) {
        for (uint64 a = pdb->va; a < pdb->va + LA_DBLOCK_SIZE; a += PGSIZE) {
            pte_t *ppte = walk(p->pagetable, a, 0);
            if (!ppte || (*ppte & PTE_V) == 0) continue;
            if (PTE_FLAGS(*ppte) == PTE_V) continue;
            uint64 flags = PTE_FLAGS(*ppte);
            if (flags & PTE_COW) {
                flags = (flags & ~PTE_COW) | PTE_W | PTE_D;
                *ppte = (*ppte & PAMASK) | flags;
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
    pte_t *pte;
    uint64 pa;

    if (va >= MAXVA) return 0;
    /* v21.14: never resolve user pointers through the shared kernel windows. */
    if (uva_shadowed(va, 1)) return 0;

    pte = walk(pagetable, va, 0);
    if (pte == 0) return 0;
    if ((*pte & PTE_V) == 0) return 0;
    if ((*pte & PTE_U) == 0) return 0;
#ifdef RISCV
    pa = PTE2PA(*pte);
#elif defined(LOONGARCH)
    pa = PTE2PA(*pte) | DMWIN_MASK;
#endif
    return pa;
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
pte_t *uvm_2m_pt(pagetable_t pagetable, uint64 va) {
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
    for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
        if ((a & UVM_CHUNK_MASK) == 0) {
            uint64 he = uvm_hole_end(pagetable, a);
            if (he > a) {
                a = he - PGSIZE;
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
#endif
    oldsz = PGROUNDUP(oldsz);
    for (a = oldsz; a < newsz; a += PGSIZE) {
        mem = kalloc_nz();
        if (mem == 0) {
            uvmdealloc(pagetable, a, oldsz);
            return 0;
        }
#ifdef RISCV
        if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R | PTE_U | xperm) != 0) {
#elif defined(LA2K1000)
        if (mappages(pagetable, a, PGSIZE, (uint64)mem,
                     PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D | PTE_U) != 0) {
#else
        if (mappages(pagetable, a, PGSIZE, (uint64)mem,
                     PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D) != 0) {
#endif
            kfree(mem);
            uvmdealloc(pagetable, a, oldsz);
            return 0;
        }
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

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void freewalk(pagetable_t pagetable) {
    // there are 2^9 = 512 PTEs in a page table.
    for (int i = 0; i < 512; i++) {
        pte_t pte = pagetable[i];
        if ((pte & PTE_V) && (PTE_FLAGS(pte) == PTE_V)) {
            // this PTE points to a lower-level page table.
#ifdef RISCV
            uint64 child = PTE2PA(pte);
#elif defined(LOONGARCH)
            uint64 child = (PTE2PA(pte) | DMWIN_MASK);
#endif
            freewalk((pagetable_t)child);
            pagetable[i] = 0;
        } else if (pte & PTE_V) {
            /*
             * Leaf page still mapped (interpreter / VMA pages that were not
             * covered by uvmfree's [0,sz) and USTACK ranges).  The page may
             * be COW-shared with another process, so free it only when this
             * was the last reference; otherwise just drop our reference.
             */
#ifdef RISCV
            uint64 pa = PTE2PA(pte);
            uint64 pv = pa;
#elif defined(LOONGARCH)
            uint64 pa = PTE2PA(pte);
            uint64 pv = (pa | DMWIN_MASK);
#endif
            if (page_ref_dec(pa) == 0)
                kfree((void *)pv);
            pagetable[i] = 0;
        }
    }

    kfree((void *)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void uvmfree(pagetable_t pagetable, uint64 sz) {
    if (sz > 0) uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
    uvmunmap(pagetable, USTACK, USTACK_PAGE, 1);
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

/* v2292: copy a whole 2MB leaf table at a time instead of walking the
 * old and new page tables three times per resident page.  fork() of a
 * process with a few thousand resident pages used to dominate lmbench's
 * fork+exit/fork+execve cells under TCG. */
static int cow_map_range(pagetable_t old, pagetable_t new, uint64 start, uint64 end,
                         int shared, int *defer) {
    uint64 a = PGROUNDDOWN(start);
    uint64 e = PGROUNDUP(end);
    if (e <= a) return 0;
    uint64 incbuf[32];
    int incn = 0;
    while (a < e) {
        uint64 chunk = a & ~((uint64)UVM_CHUNK_MASK);
        uint64 chunk_end = chunk + (1UL << 21);
        uint64 seg_end = e < chunk_end ? e : chunk_end;
        pte_t *oldpt = uvm_2m_pt(old, chunk);
        if (oldpt == 0) {
            a = seg_end;
            continue;
        }
        pte_t *newpt = uvm_2m_pt(new, chunk);
        int i0 = (int)((a - chunk) / PGSIZE);
        int i1 = (int)((seg_end - chunk) / PGSIZE);
        for (int i = i0; i < i1; i++) {
            pte_t p = oldpt[i];
            if ((p & PTE_V) == 0) continue;
            if (newpt == 0) {
                pte_t *leaf = walk(new, chunk, 1);
                if (leaf == 0) {
                    if (incn) page_ref_inc_many(incbuf, incn);
                    return -1;
                }
                newpt = leaf;
            }
            if (newpt[i] & PTE_V) continue;
            uint64 pa = PTE2PA(p);
            uint64 flags = PTE_FLAGS(p);
            if (shared) {
                newpt[i] = PA2PTE(pa) | (flags | PTE_V);
                incbuf[incn++] = pa;
                if (incn == 32) { page_ref_inc_many(incbuf, incn); incn = 0; }
                continue;
            }
            if (flags & (COW_WRITE_BITS | PTE_COW)) {
                if (flags & COW_WRITE_BITS) {
                    oldpt[i] = (p & ~COW_WRITE_BITS) | PTE_COW;
                    *defer = 1;
                }
                flags = (flags & ~COW_WRITE_BITS) | PTE_COW;
            }
            newpt[i] = PA2PTE(pa) | (flags | PTE_V);
            incbuf[incn++] = pa;
            if (incn == 32) { page_ref_inc_many(incbuf, incn); incn = 0; }
        }
        a = seg_end;
    }
    if (incn) page_ref_inc_many(incbuf, incn);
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
            if (cow_map_range(old, new, v->addr, v->addr + v->length,
                              (v->flags & MAP_SHARED) != 0, &cow_defer) != 0)
                goto err;
        }
    }

    {
        struct proc *pp = myproc();
        if (pp->interp_end > pp->interp_start &&
            cow_map_range(old, new, pp->interp_start, pp->interp_end, 0, &cow_defer) != 0)
            goto err;
    }

    if (myproc()->pid != 1 &&
        cow_map_range(old, new, USTACK, USTACK_TOP, 0, &cow_defer) != 0)
        goto err;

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
        uint64 base = va & ~((1UL << 21) - 1);
        if (end <= base + (1UL << 21)) {
            pte_t *pt = uvm_2m_pt(pagetable, base);
            if (pt) {
                int all = 1;
                for (uint64 a = PGROUNDDOWN(va); a < end; a += PGSIZE) {
                    pte_t pte = pt[(a - base) / PGSIZE];
                    if (!(pte & PTE_V) || !(pte & PTE_U)) { all = 0; break; }
                }
                if (all) return 0;
            }
        }
    }
    for (uint64 a = PGROUNDDOWN(va); a < end; a += PGSIZE) {
        if (walkaddr(pagetable, a) == 0) {
            if (!vmatrylazytouch(a)) return -1;
        }
    }
    return 0;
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
            pt = uvm_2m_pt(pagetable, base);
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

    char *mem = kalloc();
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
/* v2256: single-walk user copy for resident buffers (pipe fast path).
 * Returns 0 on success, -1 if the range is not wholly resident / not
 * writable / spans 2MB windows; the caller then takes the prefault fallback.
 * Copying through the direct-map alias avoids the per-copy SUM CSR toggles on
 * RV and the duplicate leaf-table walk on LA. */
int copyin_resident(pagetable_t pagetable, char *dst, uint64 srcva, uint len) {
    if (len == 0) return 0;
    uint64 end = srcva + len;
    if (srcva >= MAXVA || end > MAXVA || end < srcva || uva_shadowed(srcva, len))
        return -1;
    uint64 base = srcva & ~((1UL << 21) - 1);
    if (end > base + (1UL << 21)) return -1;
    pte_t *pt = uvm_2m_pt(pagetable, base);
    if (!pt) return -1;
    for (uint64 a = PGROUNDDOWN(srcva); a < end; a += PGSIZE) {
        pte_t pte = pt[(a - base) / PGSIZE];
        if (!(pte & PTE_V) || !(pte & PTE_U)) return -1;
    }
    if (len <= 32 && ((srcva & (PGSIZE - 1)) + len <= PGSIZE)) {
        uint64 va0 = PGROUNDDOWN(srcva);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        const char *sp = (const char *)(pa + (srcva - va0));
        uint i = 0;
        if ((srcva & 7) == 0 && ((uint64)dst & 7) == 0) {
            for (; i + 8 <= len; i += 8)
                *(uint64 *)(dst + i) = *(const uint64 *)(sp + i);
            for (; i < len; i++) dst[i] = sp[i];
            return 0;
        }
        if (len <= 8) {
            for (; i < len; i++) dst[i] = sp[i];
            return 0;
        }
    }
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(srcva);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        uint64 n = PGSIZE - (srcva - va0);
        if (n > len) n = len;
        memmove(dst, (void *)(pa + (srcva - va0)), n);
        len -= n; dst += n; srcva = va0 + PGSIZE;
    }
    return 0;
}

int copyout_resident(pagetable_t pagetable, uint64 dstva, const char *src, uint len) {
    if (len == 0) return 0;
    uint64 end = dstva + len;
    if (dstva >= MAXVA || end > MAXVA || end < dstva || uva_shadowed(dstva, len))
        return -1;
    uint64 base = dstva & ~((1UL << 21) - 1);
    if (end > base + (1UL << 21)) return -1;
    pte_t *pt = uvm_2m_pt(pagetable, base);
    if (!pt) return -1;
    for (uint64 a = PGROUNDDOWN(dstva); a < end; a += PGSIZE) {
        pte_t pte = pt[(a - base) / PGSIZE];
        if (!(pte & PTE_V) || !(pte & PTE_U) || !(pte & PTE_W) ||
            (pte & PTE_COW) || is_zero_page(PTE2PA(pte)))
            return -1;
    }
    if (len <= 32 && ((dstva & (PGSIZE - 1)) + len <= PGSIZE)) {
        uint64 va0 = PGROUNDDOWN(dstva);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        char *dp = (char *)(pa + (dstva - va0));
        uint i = 0;
        if ((dstva & 7) == 0 && ((uint64)src & 7) == 0) {
            for (; i + 8 <= len; i += 8)
                *(uint64 *)(dp + i) = *(const uint64 *)(src + i);
            for (; i < len; i++) dp[i] = src[i];
            return 0;
        }
        if (len <= 8) {
            for (; i < len; i++) dp[i] = src[i];
            return 0;
        }
    }
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(dstva);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        uint64 n = PGSIZE - (dstva - va0);
        if (n > len) n = len;
        memmove((void *)(pa + (dstva - va0)), src, n);
        len -= n; src += n; dstva = va0 + PGSIZE;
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
    pte_t *pt = uvm_2m_pt(pagetable, base);
    if (!pt) return -1;
    for (uint64 a = PGROUNDDOWN(addr); a < end; a += PGSIZE) {
        pte_t pte = pt[(a - base) / PGSIZE];
        if (!(pte & PTE_V) || !(pte & PTE_U)) return -1;
    }
    uint64 cur = addr;
    int left = n;
    while (left > 0) {
        uint64 va0 = PGROUNDDOWN(cur);
        pte_t pte = pt[(va0 - base) / PGSIZE];
        uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
        pa |= DMWIN_MASK;
#endif
        uint64 off = cur - va0;
        uint64 chunk = PGSIZE - off;
        if (chunk > (uint64)left) chunk = (uint64)left;
        const uint8 *p = (const uint8 *)(pa + off);
        uint64 i = 0;
        for (; i + 64 <= chunk; i += 64) {
            uint64 a, b, c, d, e, f, g, h;
            __builtin_memcpy(&a, p + i, 8);
            __builtin_memcpy(&b, p + i + 8, 8);
            __builtin_memcpy(&c, p + i + 16, 8);
            __builtin_memcpy(&d, p + i + 24, 8);
            __builtin_memcpy(&e, p + i + 32, 8);
            __builtin_memcpy(&f, p + i + 40, 8);
            __builtin_memcpy(&g, p + i + 48, 8);
            __builtin_memcpy(&h, p + i + 56, 8);
            if ((a | b | c | d | e | f | g | h) != 0) return 0;
        }
        for (; i + 8 <= chunk; i += 8) {
            uint64 v;
            __builtin_memcpy(&v, p + i, 8);
            if (v != 0) return 0;
        }
        for (; i < chunk; i++) if (p[i]) return 0;
        cur += chunk;
        left -= (int)chunk;
    }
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
    /* Caller prefaulted.  Resolve each page once and copy through the
     * LoongArch direct-map (DMW) alias; a kernel-mode access through the
     * user VA itself can hit a stale invalid TLB entry and kerneltrap. */
    {
        uint64 end0 = srcva + len;
        if (srcva < MAXVA && end0 <= MAXVA && end0 >= srcva &&
            !uva_shadowed(srcva, len)) {
            uint64 base = srcva & ~((1UL << 21) - 1);
            if (end0 <= base + (1UL << 21)) {
                pte_t *pt = uvm_2m_pt(pagetable, base);
                if (pt) {
                    int ok = 1;
                    for (uint64 a = PGROUNDDOWN(srcva); a < end0; a += PGSIZE) {
                        pte_t pte = pt[(a - base) / PGSIZE];
                        if (!(pte & PTE_V) || !(pte & PTE_U)) { ok = 0; break; }
                    }
                    if (ok) {
                        if (len <= 32 && ((srcva & (PGSIZE - 1)) + len <= PGSIZE)) {
                            uint64 va0 = PGROUNDDOWN(srcva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            const char *sp = (const char *)((PTE2PA(pte) | DMWIN_MASK) + (srcva - va0));
                            uint i = 0;
                            if ((srcva & 7) == 0 && ((uint64)dst & 7) == 0) {
                                for (; i + 8 <= len; i += 8)
                                    *(uint64 *)(dst + i) = *(const uint64 *)(sp + i);
                                for (; i < len; i++) dst[i] = sp[i];
                                return 0;
                            }
                            if (len <= 8) {
                                for (; i < len; i++) dst[i] = sp[i];
                                return 0;
                            }
                        }
                        while (len > 0) {
                            uint64 va0 = PGROUNDDOWN(srcva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            uint64 pa = PTE2PA(pte) | DMWIN_MASK;
                            uint64 n = PGSIZE - (srcva - va0);
                            if (n > len) n = len;
                            memmove(dst, (void *)(pa + (srcva - va0)), n);
                            len -= n; dst += n; srcva = va0 + PGSIZE;
                        }
                        return 0;
                    }
                }
            }
        }
    }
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
                pte_t *pt = uvm_2m_pt(pagetable, base);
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
    /* One walk per page: validate/break COW and reuse the same PTE for the
     * direct-map (DMW) copy.  The old fallback to copyout() walked the page
     * table twice per page (COW check + walkaddr).  A kernel-mode store
     * through the user VA is avoided: stale invalid TLB entries turn it into
     * a kerneltrap (LTP read02). */
    /* v2220: fast path when the whole range sits in one 2MB leaf table and
     * has no COW pages: fetch the leaf table once, validate direct entries,
     * then copy via DMW. */
    {
        uint64 end0 = dstva + len;
        if (dstva < MAXVA && end0 <= MAXVA && end0 >= dstva &&
            !uva_shadowed(dstva, len)) {
            uint64 base = dstva & ~((1UL << 21) - 1);
            if (end0 <= base + (1UL << 21)) {
                pte_t *pt = uvm_2m_pt(pagetable, base);
                if (pt) {
                    int ok = 1;
                    for (uint64 a = PGROUNDDOWN(dstva); a < end0; a += PGSIZE) {
                        pte_t pte = pt[(a - base) / PGSIZE];
                        if (!(pte & PTE_V) || !(pte & PTE_P) ||
                            (pte & PTE_COW) || !(pte & PTE_W) ||
                            is_zero_page(PTE2PA(pte))) { ok = 0; break; }
                    }
                    if (ok) {
                        if (len <= 32 && ((dstva & (PGSIZE - 1)) + len <= PGSIZE)) {
                            uint64 va0 = PGROUNDDOWN(dstva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            char *dp = (char *)((PTE2PA(pte) | DMWIN_MASK) + (dstva - va0));
                            uint i = 0;
                            if ((dstva & 7) == 0 && ((uint64)src & 7) == 0) {
                                for (; i + 8 <= len; i += 8)
                                    *(uint64 *)(dp + i) = *(const uint64 *)(src + i);
                                for (; i < len; i++) dp[i] = src[i];
                                return 0;
                            }
                            if (len <= 8) {
                                for (; i < len; i++) dp[i] = src[i];
                                return 0;
                            }
                        }
                        while (len > 0) {
                            uint64 va0 = PGROUNDDOWN(dstva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            uint64 pa = PTE2PA(pte) | DMWIN_MASK;
                            uint64 n = PGSIZE - (dstva - va0);
                            if (n > len) n = len;
                            memmove((void *)(pa + (dstva - va0)), src, n);
                            len -= n; src += n; dstva = va0 + PGSIZE;
                        }
                        return 0;
                    }
                }
            }
        }
    }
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
    /* v2222: common writable, non-COW buffer in one 2MB leaf table. */
    {
        uint64 end0 = dstva + len;
        if (dstva < MAXVA && end0 <= MAXVA && end0 >= dstva &&
            !uva_shadowed(dstva, len)) {
            uint64 base = dstva & ~((1UL << 21) - 1);
            if (end0 <= base + (1UL << 21)) {
                pte_t *pt = uvm_2m_pt(pagetable, base);
                if (pt) {
                    int ok = 1;
                    for (uint64 a = PGROUNDDOWN(dstva); a < end0; a += PGSIZE) {
                        pte_t pte = pt[(a - base) / PGSIZE];
                        if (!(pte & PTE_V) || !(pte & PTE_P) ||
                            (pte & PTE_COW) || !(pte & PTE_W) ||
                            is_zero_page(PTE2PA(pte))) { ok = 0; break; }
                    }
                    if (ok) {
                        if (len <= 32 && ((dstva & (PGSIZE - 1)) + len <= PGSIZE)) {
                            uint64 va0 = PGROUNDDOWN(dstva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            char *dp = (char *)((PTE2PA(pte) | DMWIN_MASK) + (dstva - va0));
                            uint i = 0;
                            if ((dstva & 7) == 0 && ((uint64)src & 7) == 0) {
                                for (; i + 8 <= len; i += 8)
                                    *(uint64 *)(dp + i) = *(const uint64 *)(src + i);
                                for (; i < len; i++) dp[i] = src[i];
                                return 0;
                            }
                            if (len <= 8) {
                                for (; i < len; i++) dp[i] = src[i];
                                return 0;
                            }
                        }
                        while (len > 0) {
                            uint64 va0 = PGROUNDDOWN(dstva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            uint64 pa = PTE2PA(pte) | DMWIN_MASK;
                            uint64 n = PGSIZE - (dstva - va0);
                            if (n > len) n = len;
                            memmove((void *)(pa + (dstva - va0)), src, n);
                            len -= n; src += n; dstva = va0 + PGSIZE;
                        }
                        return 0;
                    }
                }
            }
        }
    }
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
    {
        uint64 end0 = srcva + len;
        if (srcva < MAXVA && end0 <= MAXVA && end0 >= srcva &&
            !uva_shadowed(srcva, len)) {
            uint64 base = srcva & ~((1UL << 21) - 1);
            if (end0 <= base + (1UL << 21)) {
                pte_t *pt = uvm_2m_pt(pagetable, base);
                if (pt) {
                    int ok = 1;
                    for (uint64 a = PGROUNDDOWN(srcva); a < end0; a += PGSIZE) {
                        pte_t pte = pt[(a - base) / PGSIZE];
                        if (!(pte & PTE_V) || !(pte & PTE_U)) { ok = 0; break; }
                    }
                    if (ok) {
                        if (len <= 32 && ((srcva & (PGSIZE - 1)) + len <= PGSIZE)) {
                            uint64 va0 = PGROUNDDOWN(srcva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            const char *sp = (const char *)((PTE2PA(pte) | DMWIN_MASK) + (srcva - va0));
                            uint i = 0;
                            if ((srcva & 7) == 0 && ((uint64)dst & 7) == 0) {
                                for (; i + 8 <= len; i += 8)
                                    *(uint64 *)(dst + i) = *(const uint64 *)(sp + i);
                                for (; i < len; i++) dst[i] = sp[i];
                                return 0;
                            }
                            if (len <= 8) {
                                for (; i < len; i++) dst[i] = sp[i];
                                return 0;
                            }
                        }
                        while (len > 0) {
                            uint64 va0 = PGROUNDDOWN(srcva);
                            pte_t pte = pt[(va0 - base) / PGSIZE];
                            uint64 pa = PTE2PA(pte) | DMWIN_MASK;
                            uint64 n = PGSIZE - (srcva - va0);
                            if (n > len) n = len;
                            memmove(dst, (void *)(pa + (srcva - va0)), n);
                            len -= n; dst += n; srcva = va0 + PGSIZE;
                        }
                        return 0;
                    }
                }
            }
        }
    }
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
    while (len > 0) {
        uint64 va0 = PGROUNDDOWN(dstva);
        uint64 pa0 = 0;
        if (dstva < MAXVA && !uva_shadowed(dstva, 1)) {
            uint64 base = va0 & ~((1UL << 21) - 1);
            if (base != cur_base) {
                cur_base = base;
                cur_pt = uvm_2m_pt(pagetable, base);
            }
            if (cur_pt) {
                pte_t pte = cur_pt[(va0 - base) / PGSIZE];
                if ((pte & PTE_V) && (pte & PTE_U)) {
                    uint64 zpa = PTE2PA(pte);
                    if (is_zero_page(zpa)) {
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
        if (pa0 == 0) return -1;
        uint64 n = PGSIZE - (dstva - va0);
        if (n > len) n = len;
        memset((void *)(pa0 + (dstva - va0)), 0, (uint)n);
        dstva += n;
        len -= n;
    }
    return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max) {
    uint64 n, va0, pa0;
    int got_null = 0;
    uint64 str_base = (uint64)-1;
    pte_t *str_pt = 0;

    while (got_null == 0 && max > 0) {
        va0 = PGROUNDDOWN(srcva);
        uint64 b2 = va0 & ~UVM_CHUNK_MASK;
        if (b2 != str_base) {
            str_base = b2;
            str_pt = (srcva < MAXVA) ? uvm_2m_pt(pagetable, b2) : 0;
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
            uint64 w;
            __builtin_memcpy(&w, p + k, 8);
            if (((w - 0x0101010101010101ULL) & ~w & 0x8080808080808080ULL) != 0)
                break;
            k += 8;
        }
        while (k < n && p[k] != '\0') k++;
        if (k > 0) {
            memmove(dst, p, k);
            dst += k;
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
        return 0;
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
    uint64 end = va + nbytes;
    uint64 a = va;
    int removed = 0;
#if defined(LOONGARCH) || defined(RISCV)
    int cur = (myproc() != 0 && pagetable == myproc()->pagetable);
#else
    int cur = 0;
#endif
    /* v2280: QEMU implements sfence.vma as a full TLB flush, so per-page
     * invalidation multiplies flushes on RV.  LA invtlb_va is targeted. */
    int inv = 0;

    while (a < end) {
        /* Whole 2MB chunk: skip empty subtrees and scan a present PTE page
         * directly instead of calling walk() once per 4KB page.  munmap of
         * an untouched 8MB pthread stack used to do 2048 walks (~200us). */
        if ((a & UVM_CHUNK_MASK) == 0 && end - a >= (1UL << 21)) {
            uint64 he = uvm_hole_end(pagetable, a);
            if (he > a) {
                a = he;
                continue;
            }
            pte_t *pt = uvm_2m_pt(pagetable, a);
            if (pt) {
                for (uint64 i = 0; i < (1UL << 21) / PGSIZE; i++)
                    removed += vmaunmap_pte(a + i * PGSIZE, &pt[i], v, inv);
                a += (1UL << 21);
                continue;
            }
            /* 2MB leaf (never produced for user space) or a level that the
             * walk below must resolve: fall through one page at a time. */
        }
        pte_t *pte = walk(pagetable, a, 0);
        if (pte) removed += vmaunmap_pte(a, pte, v, inv);
        a += PGSIZE;
    }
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
