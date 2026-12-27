extern int proc_active_next(int *cur);
#include <dev/pci/pci.h>

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "lock/fastlock.h"
#include "proc/proc.h"
#include "defs.h"
#include "syscall/syscall.h"
extern uint64 (*syscalls[])(void);
#include "fs/vfs/file.h"
#include "fs/ramfs.h"
#include "apic.h"
#include "extioi.h"
#include "dev/virtio.h"
#include "mem.h"

struct spinlock interrupt;
struct spinlock tickslock;
uint ticks;
extern struct proc proc[NPROC];

// in kernelvec.S, calls kerneltrap().
void kernelvec();
void uservec();
void handle_tlbr();
void handle_merr();
void userret(uint64);
void sig_userret(uint64, uint64);

extern int devintr();

extern int rt_throttle_active;
int need_resched;
extern char sig_trampoline[];

/*
 * a10: bounded CFS reservation on LA.
 *
 * The old rule (`rt_throttle_active = ticks % 20 == 0`) handed SCHED_OTHER
 * the *entire* 10 ms tick every 200 ms.  A runnable RT task then waited for
 * the next tick, which is exactly the ~10 ms Max cyclictest reports for the
 * STRESS_P1/P8 cells.  Keep the periodic tick as the hard backstop but let
 * CFS own only a short slice at the start of the throttled tick: as soon as
 * the slice elapses the scheduler's RT branch wins again, so the worst-case
 * additional latency is the slice, not a whole tick.
 *
 * No timer is reprogrammed: the decision is re-evaluated at every
 * scheduling point, so a lost wakeup can never extend it past the next
 * 10 ms tick (which is unchanged).
 */
#define LA_RT_CFS_SLICE 3000ULL    /* 30 us @100 MHz */
volatile uint64 la_rt_slice_begin;
int la_rt_window = 1;
static int la_tick20;
static int la_tick10;

int rt_throttle_compute(void) {
    return la_rt_window && (r_time() - la_rt_slice_begin) < LA_RT_CFS_SLICE;
}

/* v21.67: no one-shot timer on this tree; nothing to watch. */
void timer_check(void) {}

void trap_kernelvec_arm(void) {
    w_csr_eentry((uint64)kernelvec);
}

void trapinit(void) {
    initlock(&tickslock, "time");
    /* Lazy FP: keep EUEN.FPE off until a user process actually executes
     * an FP instruction (FPD trap 0xF). */
    w_csr_euen(r_csr_euen() & ~CSR_EUEN_FPE);
    uint32 ecfg = (0U << CSR_ECFG_VS_SHIFT) | HWI_VEC | TI_VEC;
    uint64 tcfg = TIMER_TICK_CYCLES | CSR_TCFG_EN | CSR_TCFG_PER;
    w_csr_ecfg(ecfg);
    w_csr_tcfg(tcfg);
    w_csr_eentry((uint64)kernelvec);
    w_csr_tlbrentry((uint64)handle_tlbr);
    w_csr_merrentry((uint64)handle_merr);
    intr_on();

#ifdef LA2K1000
    // 2K1000: 不修改 CRMD 寄存器的分页/齐位相关位，避免误置导致的 PPI/PG 切换问题
#endif
}

struct vma *findvma(struct proc *p, uint64 va) {
    struct proc *me = myproc();
    p = proc_vma_owner(p);
    int mine = (me != 0 && proc_vma_owner(me) == p);
    if (p->vma_min && (va < p->vma_min || (p->vma_max && va >= p->vma_max)))
        return 0;
    /* v2204: try the recently created/updated VMA slots first.  A fault or
     * copyout usually touches the newest mapping (a fresh thread stack or
     * mmap), and with thousands of live VMAs the linear scan below was
     * O(n) per page.  The fallback scan is unchanged, so a stale hint can
     * only cost one extra comparison. */
    /* a66: per-thread last-hit slot; concurrent threads on different stacks
     * do not fight over the shared leader-level hints. */
    int hi = mine ? me->vma_my_hint : -1;
    if (hi >= 0 && hi < p->vma_n) {
        struct vma *h = &p->vmas[hi];
        if (h->valid == 1 && va >= h->addr && va < h->addr + h->length)
            return h;
    }
    hi = p->vma_hint;
    if (hi >= 0 && hi < p->vma_n) {
        struct vma *h = &p->vmas[hi];
        if (h->valid == 1 && va >= h->addr && va < h->addr + h->length) {
            if (mine) me->vma_my_hint = hi;
            return h;
        }
    }
    hi = p->vma_hint2;
    if (hi >= 0 && hi < p->vma_n) {
        struct vma *h = &p->vmas[hi];
        if (h->valid == 1 && va >= h->addr && va < h->addr + h->length) {
            if (mine) me->vma_my_hint = hi;
            return h;
        }
    }
    int vn = p->vma_n;
    int start = 0;
    int seed = mine ? me->vma_my_hint : p->vma_hint;
    if ((uint)seed < (uint)vn) {
        start = seed + 1;
        if (start >= vn) start = 0;
    }
    for (int i = start; i < vn; i++) {
        struct vma *vv = &p->vmas[i];
        if (vv->valid == 1 && va >= vv->addr && va < vv->addr + vv->length) {
            if (mine) me->vma_my_hint = i;
            return vv;
        }
    }
    for (int i = 0; i < start; i++) {
        struct vma *vv = &p->vmas[i];
        if (vv->valid == 1 && va >= vv->addr && va < vv->addr + vv->length) {
            if (mine) me->vma_my_hint = i;
            return vv;
        }
    }
    return 0;
}

static int vmatrylazytouch_inner(uint64 va, struct vma *pre_v, int have_v,
                                 pte_t *pre_pte) {
    struct proc *p = myproc();
    struct vma *v = have_v ? pre_v : findvma(p, va);
    if (v && (v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0)
        return 0;   /* PROT_NONE: genuine fault, never map it */
    if (v) vma_note_mapped_fast(v, va, PGSIZE);
    // printf("before judge vma\n");
    if (v == 0) {
        if (__builtin_expect(PGROUNDDOWN(va) == SIG_TRAMPOLINE, 0)) {
            pte_t *tp = walk(p->pagetable, SIG_TRAMPOLINE, 1);
            if (!tp) return 0;
            if (!(*tp & PTE_V))
                *tp = PA2PTE((uint64)sig_trampoline) | PTE_P | PTE_MAT | PTE_D | PTE_U | PTE_V;
            return 1;
        }
        /* v2321: lazy ELF image page (file-backed PT_LOAD range). */
        int er = exec_img_touch(p, va);
        if (er > 0) return 1;
        if (er < 0) return 0;
        /* v21.43: lazy exec stack (see the RISC-V path). */
        if (va >= USTACK && va < USTACK_TOP) {
            {
                pte_t *zpt = walk(p->pagetable, PGROUNDDOWN(va), 0);
                if (zpt && (*zpt & PTE_V) && is_zero_page(PTE2PA(*zpt))) {
                    if (zero_page_break_writable(p->pagetable, PGROUNDDOWN(va)) != 0)
                        return 0;
                    return 1;
                }
            }
            void *spa = kalloc();
            if (spa == NULL) return 0;
            int shr = mappages_try(p->pagetable, PGROUNDDOWN(va), PGSIZE, (uint64)spa,
                                   PTE_P | PTE_PLV | PTE_MAT | PTE_D | PTE_W);
            if (shr != 0) { kfree(spa); return shr == -2 ? 1 : 0; }
            return 1;
        }
        /* Defensive demand-zero page for a hole in the brk heap. */
        struct proc *owner = proc_vma_owner(p);
        if (owner->heap_start == 0 || va < owner->heap_start || va >= owner->sz) return 0;
#ifdef LOONGARCH
        {
            int hr = la_dblock_ensure(owner, PGROUNDDOWN(va));
            /* la_dblock_ensure() already calls la_mm_sync() when it maps. */
            if (hr > 0) return 1;
            if (hr < 0) return 0;
        }
#endif
        uint64 hv = PGROUNDDOWN(va);
    #if defined(LOONGARCH) && defined(LA2K1000)
        int perm = PTE_P | PTE_PLV | PTE_W | PTE_MAT | PTE_D;
#else
        int perm = PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
#endif
        /*
         * Single leaf walk for the faulting page: walk(1) both detects an
         * existing zero/COW page (the old walk(0) check) and gives the PTE
         * slot to install, replacing the second full walk in mappages_try().
         * A sequential run still batches the following pages.
         */
        /* The trap pre-check already walked this VA; reuse the leaf slot
         * when the leaf table existed instead of walking again. */
        pte_t *hpt = pre_pte ? pre_pte : walk(p->pagetable, hv, 1);
        if (hpt == 0) return 0;
        if (*hpt & PTE_V) {
            if (is_zero_page(PTE2PA(*hpt))) {
                if (zero_page_break_writable(p->pagetable, hv) != 0)
                    return 0;
            }
            return 1;
        }
        int hb = 1;
        /* a117: require a sustained sequential run (4 consecutive faults)
         * before prefaulting the rest of the heap/VMA.  malloc metadata
         * small objects fault only 1-2 pages per chunk; batching them on
         * the second fault over-zeroed whole chunks (big1/big2). */
        uint64 seq = (hv == p->last_fault_va + PGSIZE) ? p->anon_batch + 1 : 1;
        p->anon_batch = seq;
        if (seq >= 4 && hv == p->last_fault_va + PGSIZE && owner->sz > hv) {
            uint64 rem = (owner->sz - hv) >> PGSHIFT;
            if (rem > 64) rem = 64;
            if (rem > 1) hb = (int)rem;
        }
        p->last_fault_va = hv + (uint64)(hb - 1) * PGSIZE;
        void *pa = kalloc();
        if (pa == NULL) return 0;
        *hpt = PA2PTE((uint64)pa) | perm | PTE_V;
        if (hb > 1)
            map_anon_batch(p->pagetable, hv + PGSIZE, hb - 1, perm);
        /* New PTE: no stale translation can exist; no invtlb needed. */
        return 1;
    }
    // printf("after judge vma\n");

    /*
     * Same fast path as the RISC-V build: if the page is already present,
     * a fault means the PTE permissions are stale (partial mprotect, RELRO,
     * or a PROT_NONE VMA).  Update the PTE from the VMA instead of calling
     * mappages(), which panics on an existing mapping.  This is what glibc's
     * loader hits when it mprotects relocated text to RX and then fetches it.
     */
    /* v2291: single page-table walk per lazy fault (reuse leaf pointer).
     * a97: the trap pre-check's leaf pointer (when its leaf table already
     * existed) is passed in, so a fresh fault needs no second full walk. */
    uint64 va_aligned = PGROUNDDOWN(va);
    pte_t *pte = pre_pte ? pre_pte : walk(p->pagetable, va_aligned, 1);
    if (pte == 0) return 0;
    if (*pte & PTE_V) {
        if ((v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0)
            return 0;  /* PROT_NONE: genuine fault */
        if (*pte & PTE_COW) {
            if (cow_break(p->pagetable, va) < 0)
                return 0;
            pte = walk(p->pagetable, va_aligned, 0);
            if (pte == 0 || (*pte & PTE_V) == 0)
                return 0;
        }
        if ((v->prot & PROT_WRITE) && is_zero_page(PTE2PA(*pte))) {
            /* Never hand out the shared zero page as writable. */
            if (zero_page_unshare(p->pagetable, va_aligned) != 0)
                return 0;
            pte = walk(p->pagetable, va_aligned, 0);
            if (pte == 0 || (*pte & PTE_V) == 0) return 0;
        }
        if (v->prot & PROT_READ) *pte &= ~PTE_NR; else *pte |= PTE_NR;
#ifdef LOONGARCH
        if (v->prot & PROT_WRITE) *pte |= (PTE_W | PTE_D);
        else *pte &= ~(PTE_W | PTE_D);
#else
        if (v->prot & PROT_WRITE) *pte |= PTE_W; else *pte &= ~PTE_W;
#endif
        if (v->prot & PROT_EXEC) *pte &= ~PTE_NX; else *pte |= PTE_NX;
        *pte |= PTE_U;
        invtlb_va(va_aligned);
        return 1;
    }

    /*
     * v21.47: a read-only mapping of an all-zero ramfs file is backed by the
     * shared zero page (see zero_page_init()).  This is what makes
     * lat_pagefault's 645 MiB read-only zero file work in a 1 GiB guest.
     */
    if (v->f != NULL && vma_zero_backed(v)) {
        int zperm = PTE_P | PTE_PLV | PTE_MAT;
        if (!(v->prot & PROT_EXEC)) zperm |= PTE_NX;
        if (*pte & PTE_V)
            return 1;
        *pte = PA2PTE(zero_page_pa()) | zperm | PTE_V;
        uint64 w0 = va_aligned & ~((uint64)16 * PGSIZE - 1);
        uint64 w1 = w0 + (uint64)16 * PGSIZE;
        if (w0 < v->addr) w0 = v->addr;
        if (w1 > v->addr + v->length) w1 = v->addr + v->length;
        map_zero_window(p->pagetable, w0, w1, zperm);
        vma_note_mapped_fast(v, w0, w1 - w0);
        invtlb_va(va_aligned);
        return 1;
    }

    /* File-backed pages are overwritten by the read; only partially read
     * pages need their tail zeroed.  Anonymous pages still need a zeroed
     * page (kalloc). */
    void *pa = (v->f != NULL) ? kalloc_nz() : kalloc();
    if (pa == NULL) return 0;

    // For file-backed mappings, read one page on demand
    if (v->f != NULL) {
        uint64 foff = v->offset + PGROUNDDOWN(va - v->addr);
        int read_bytes = (v->f->f_type == FD_RAMFS)
            ? ramfs_read_kernel_page(v->f, (uint64)pa, PGSIZE, foff)
            : get_fops()->readat(v->f, (uint64)pa, PGSIZE, v->offset + PGROUNDDOWN(va - v->addr));
        if (read_bytes < 0) {
            kfree(pa);
            return 0;
        }
        if (read_bytes < PGSIZE) {
            int tail = read_bytes > 0 ? read_bytes : 0;
            memset((char *)pa + tail, 0, PGSIZE - tail);
        }
    }
    // For anonymous mappings, memory is already zeroed

    /*
     * PTE_D drives the MAP_SHARED write-back in vmaunmap_pte(): every dirty
     * page is copied back to the file on munmap().  A page of a read-only
     * mapping can never be modified *through the mapping*, so marking it
     * dirty at map time only forces that 4 KiB memcpy + VFS call for
     * nothing (measured ~2 us per page: `lat_pagefault`/`bw_mmap_rd` on
     * /var/tmp, LMbench mmap cells).  Map read-only pages clean instead.
     * If the VMA is later mprotect()ed writable, the first store raises
     * PME (ecode 4, D=0) and the handler above sets D before the retry, so
     * pages that really were written are still written back.
     */
    int perm;
#if defined(LOONGARCH) && defined(LA2K1000)
    // 2K1000：使用 LoongArch 用户位语义（PTE_PLV 而不是 PTE_U）
    perm = PTE_P | PTE_PLV | PTE_MAT;
    if (!(v->prot & PROT_READ)) perm |= PTE_NR;
    if (v->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
    if (!(v->prot & PROT_EXEC)) perm |= PTE_NX;
#else
    perm = PTE_U | PTE_MAT | PTE_P;
    if (!(v->prot & PROT_READ)) perm |= PTE_NR;
    if (v->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
    if (!(v->prot & PROT_EXEC)) perm |= PTE_NX;
#endif

#ifndef LA2K1000
    if (v->f != NULL && !(*pte & PTE_V) &&
        ramfs_try_map_file(p, v, va_aligned, perm)) {
        kfree(pa);
        return 1;
    }
#endif
    /* v21.52: batch an anonymous sequential run (see the RV path). */
    if (v->f == NULL && (v->prot & PROT_WRITE)) {
        uint64 lim = v->addr + v->length;
        int batch = 1;
        uint64 seq = (va_aligned == p->last_fault_va + PGSIZE) ? p->anon_batch + 1 : 1;
        p->anon_batch = seq;
        if (seq >= 4 && va_aligned == p->last_fault_va + PGSIZE && lim > va_aligned) {
            uint64 rem = (lim - va_aligned) >> PGSHIFT;
            if (rem > 64) rem = 64;
            if (rem > 1) batch = (int)rem;
        }
        p->last_fault_va = va_aligned + (uint64)(batch - 1) * PGSIZE;
        if (batch > 1) {
            if (*pte & PTE_V) {
                kfree(pa);
                return 1;
            }
            *pte = PA2PTE((uint64)pa) | perm | PTE_V;
            map_anon_batch(p->pagetable, va_aligned + PGSIZE, batch - 1, perm);
            vma_note_mapped_fast(v, va_aligned, (uint64)batch * PGSIZE);
            return 1;
        }
    } else {
        p->last_fault_va = va_aligned;
        p->anon_batch = 1;
    }

    if (*pte & PTE_V) {
        kfree(pa);
        /* Another thread installed the page first (same address space). */
        return 1;
    }
    *pte = PA2PTE((uint64)pa) | perm | PTE_V;

    /* fault-around: a sequential reader will touch the rest of this
     * 16-page (64 KiB) window immediately.  Map it in one go, and read the
     * whole window with a single readat(): the VFS/ext4 path costs ~6us
     * per call while the page-cache copy is only ~0.3us per 4 KiB, so 16
     * separate calls dominated the mmap fault and every exec (the dynamic
     * loader faults in ~2 MiB of libc through this path).
     * Best effort: the faulting page above is already mapped. */
    if (v->f != NULL) {
        uint64 w0 = va_aligned & ~((uint64)16 * PGSIZE - 1);
        uint64 w1 = w0 + (uint64)16 * PGSIZE;
        uint64 vs = v->addr, ve = v->addr + v->length;
        if (w0 < vs) w0 = vs;
        if (w1 > ve) w1 = ve;
        vma_note_mapped_fast(v, w0, w1 - w0);
        /*
         * v21.46: a ramfs file is a linear in-memory buffer, so reading each
         * page straight into the page that will map it is a single copy.
         * The 64 KiB batch pays a second copy through the scratch buffer and
         * only wins when the per-call VFS cost is high (ext4).
         */
        if (v->f->f_type == FD_RAMFS) {
            for (uint64 a = w0; a < w1; a += PGSIZE) {
                if (a == va_aligned) continue;
                pte_t *tp = walk(p->pagetable, a, 0);
                if (tp && (*tp & PTE_V)) continue;
                void *np = kalloc_nz();
                if (np == NULL) break;
                int got = ramfs_read_kernel_page(v->f, (uint64)np, PGSIZE,
                                                 v->offset + (a - v->addr));
                if (got < 0) { kfree(np); break; }
                if (got < (int)PGSIZE) {
                    int tail = got > 0 ? got : 0;
                    memset((char *)np + tail, 0, PGSIZE - tail);
                }
                if (mappages_try(p->pagetable, a, PGSIZE, (uint64)np, perm) != 0) {
                    kfree(np);
                    break;
                }
            }
            return 1;
        }
        int wlen = (int)(w1 - w0);
        char *scratch = kmalloc(wlen);
        if (scratch != NULL) {
            int got = get_fops()->readat(v->f, (uint64)scratch, wlen,
                                         v->offset + (w0 - v->addr));
            if (got > wlen) got = wlen;
            if (got < 0) got = 0;
            for (uint64 a = w0; a < w1; a += PGSIZE) {
                if (a == va_aligned) continue;
                pte_t *tp = walk(p->pagetable, a, 0);
                if (tp && (*tp & PTE_V)) continue;
                void *np = kalloc_nz();
                if (np == NULL) break;
                int rel = (int)(a - w0);
                int n = got - rel;
                if (n < 0) n = 0;
                if (n > (int)PGSIZE) n = (int)PGSIZE;
                if (n > 0) memmove(np, scratch + rel, n);
                if (n < (int)PGSIZE) memset((char *)np + n, 0, PGSIZE - n);
                if (mappages_try(p->pagetable, a, PGSIZE, (uint64)np, perm) != 0)
                    kfree(np);
            }
            kfree(scratch);
        }
    }
    /* New PTE: no stale translation can exist; no invtlb needed. */
    return 1;
}

/* Public wrapper: unchanged lookup semantics for copyin/copyout/prefault
 * callers (they have no pre-walked leaf pointer). */
int vmatrylazytouch(uint64 va) {
    return vmatrylazytouch_inner(va, 0, 0, 0);
}

//
// handle an interrupt, exception, or system call from user space.
// called from uservec.S
//
static volatile int tick_from_kernel;
void usertrap(void) {
    kernel_ie = 0;   /* hardware cleared CRMD.IE on trap entry */
    int which_dev = 0;

    /* v2262: eentry stays at uservec while CRMD.IE=0; the scheduler arms
     * kernelvec only before enabling idle interrupts. */
    struct proc *p = myproc();

    // v2261: cache era/estat once per trap instead of 3-6 CSR re-reads.
    uint64 era_val = r_csr_era();
    uint32 estat_val = r_csr_estat();
    uint32 ecode_val = (estat_val & CSR_ESTAT_ECODE) >>
                       16;  // 0x1 PIL, 0x2 PIS, 0x3 PIF, 0x8 ADEF/ADEM, 0xB SYS
    uint32 esubcode_val = (estat_val >> 22) & 0x1F;  // 当 ecode==0x8 时，0=ADEF, 1=ADEM

    // save user program counter.  a21: for a syscall store era+4 once
    // instead of writing era_val then doing a read-modify-write of +4.
    // a45: defer the old-era load to the non-syscall path (syscalls are 99%).
    uint64 old_era = 0;
    if (ecode_val != 0xb) old_era = p->trapframe->era;
    p->trapframe->era = (ecode_val == 0xb) ? era_val + 4 : era_val;

#ifdef LA2K1000
    if (ecode_val == 0xb) {
#else
    if (ecode_val == 0xb) {
#endif
        // system call

        if (p->killed) exit(-1);

        // sepc points at the ecall instruction; era+4 was stored above.

        // v2259: keep CRMD.IE=0 through the syscall (locks cost no CSR);
        // scheduler enables interrupts when idling or blocking.
        syscall(p);

    } else if (ecode_val == 0xF) {
        /* FPD: first FP instruction after lazy restore. */
        fp_enable_lazy(p);
    }
#ifdef LA2K1000
    else if (ecode_val == 0x1 || ecode_val == 0x2 || ecode_val == 0x3 ||
             ecode_val == 0x4 || (ecode_val == 0x8 && esubcode_val == 1)) {
        // PIL/PIS/PIF 或 ADEM：按缺页懒分配处理
        uint64 va = r_csr_badv();
        if (ecode_val == 0x2 || ecode_val == 0x4) {
            pte_t *cpte = walk(p->pagetable, PGROUNDDOWN(va), 0);
            if (cpte && (*cpte & PTE_V) && (*cpte & PTE_COW)) {
                if (cow_break(p->pagetable, va) == 0)
                    goto page_fault_done;
                goto unexpected_scause;
            }
            if (ecode_val == 0x4 && cpte && (*cpte & PTE_V) && (*cpte & PTE_W)) {
                *cpte |= PTE_D;
                invtlb_va(va);
                goto page_fault_done;
            }
        }
        if (!vmatrylazytouch(va)) {
            printf("vma lazy touch failed (ecode=%x esub=%x)\n", ecode_val, esubcode_val);
            goto unexpected_scause;
        }
    } else if (ecode_val == 0x9) {
        // ALE：地址非对齐。最小软件模拟常见的 load/store，避免进程被误杀
        uint32 bad_instr = 0;
        uint64 era_u = era_val;
        // 优先用 copyin 获取指令；失败则直接通过 walkaddr 获取内核可访问地址读取
        if (copyin(p->pagetable, (char *)&bad_instr, era_u, sizeof(uint32)) < 0) {
            uint64 pa_instr = walkaddr(p->pagetable, era_u);
            if (pa_instr) {
                bad_instr = *(volatile uint32 *)(pa_instr);
            } else {
                // 无法取指，退化处理：跳过本条指令
                p->trapframe->era += 4;
                goto ale_done;
            }
        }

        uint32 main_opcode = (bad_instr >> 26) & 0x3F;
        uint32 sub_opcode = 0;
        uint64 badv = r_csr_badv();

        // 寄存器索引
        uint32 rd_idx = (bad_instr >> 0) & 0x1F;   // load 目的寄存器 / store 形式仍占位
        uint32 rj_idx = (bad_instr >> 5) & 0x1F;   // 基址寄存器（本次未用到）
        uint32 rk_idx = (bad_instr >> 10) & 0x1F;  // store 源寄存器

        // 取 trapframe 中的寄存器指针表
        uint64 *trapregs[32] = {0};
        trapregs[1] = &p->trapframe->ra;
        trapregs[2] = &p->trapframe->tp;
        trapregs[3] = &p->trapframe->sp;
        trapregs[4] = &p->trapframe->a0;
        trapregs[5] = &p->trapframe->a1;
        trapregs[6] = &p->trapframe->a2;
        trapregs[7] = &p->trapframe->a3;
        trapregs[8] = &p->trapframe->a4;
        trapregs[9] = &p->trapframe->a5;
        trapregs[10] = &p->trapframe->a6;
        trapregs[11] = &p->trapframe->a7;
        trapregs[12] = &p->trapframe->t0;
        trapregs[13] = &p->trapframe->t1;
        trapregs[14] = &p->trapframe->t2;
        trapregs[15] = &p->trapframe->t3;
        trapregs[16] = &p->trapframe->t4;
        trapregs[17] = &p->trapframe->t5;
        trapregs[18] = &p->trapframe->t6;
        trapregs[19] = &p->trapframe->t7;
        trapregs[20] = &p->trapframe->t8;
        trapregs[21] = &p->trapframe->r21;
        trapregs[22] = &p->trapframe->fp;
        trapregs[23] = &p->trapframe->s0;
        trapregs[24] = &p->trapframe->s1;
        trapregs[25] = &p->trapframe->s2;
        trapregs[26] = &p->trapframe->s3;
        trapregs[27] = &p->trapframe->s4;
        trapregs[28] = &p->trapframe->s5;
        trapregs[29] = &p->trapframe->s6;
        trapregs[30] = &p->trapframe->s7;
        trapregs[31] = &p->trapframe->s8;

        int handled = 0;
        // 0b001001：按 2k1000la 的注释，支持 4/8 字节 load/store（LL/SC 空间除外）
        if (main_opcode == 0b001001) {
            sub_opcode = (bad_instr >> 24) & 0x3;
            int is_store = (sub_opcode & 0b01) ? 1 : 0;
            int byte_cnt = (sub_opcode & 0b10) ? 8 : 4;
            if ((!is_store && rd_idx < 32 && trapregs[rd_idx]) ||
                (is_store && rk_idx < 32 && trapregs[rk_idx])) {
                if (is_store) {
                    uint64 val = *trapregs[rk_idx];
                    if (copyout(p->pagetable, badv, (char *)&val, byte_cnt) == 0) handled = 1;
                } else {
                    uint64 val = 0;
                    if (copyin(p->pagetable, (char *)&val, badv, byte_cnt) == 0) {
                        *trapregs[rd_idx] = val;
                        handled = 1;
                    }
                }
            }
        }
        // 0b001010：基本 load/store，支持 1/2/4/8，含有符号扩展位
        else if (main_opcode == 0b001010) {
            sub_opcode = (bad_instr >> 22) & 0xF;
            int byte_sel = (sub_opcode & 0x3);
            int byte_cnt = (byte_sel == 0) ? 1 : (byte_sel == 1 ? 2 : (byte_sel == 2 ? 4 : 8));
            int is_store = (sub_opcode & (1 << 2)) ? 1 : 0;
            int is_unsigned = (sub_opcode & (1 << 3)) ? 1 : 0;
            if ((!is_store && rd_idx < 32 && trapregs[rd_idx]) ||
                (is_store && rk_idx < 32 && trapregs[rk_idx])) {
                if (is_store) {
                    uint64 val = *trapregs[rk_idx];
                    if (copyout(p->pagetable, badv, (char *)&val, byte_cnt) == 0) handled = 1;
                } else {
                    uint64 val = 0;
                    if (copyin(p->pagetable, (char *)&val, badv, byte_cnt) == 0) {
                        if (!is_unsigned) {
                            if (byte_cnt == 1 && (val & (1ULL << 7))) val |= 0xFFFFFFFFFFFFFF00ULL;
                            if (byte_cnt == 2 && (val & (1ULL << 15))) val |= 0xFFFFFFFFFFFF0000ULL;
                            if (byte_cnt == 4 && (val & (1ULL << 31))) val |= 0xFFFFFFFF00000000ULL;
                        }
                        *trapregs[rd_idx] = val;
                        handled = 1;
                    }
                }
            }
        }

        if (handled) {
            p->trapframe->era += 4;  // 前进到下一条指令
        } else {
            // 未覆盖的编码：降级策略，跳过该指令，避免误杀进程（记录一次日志）
            printf("ALE emulate failed: instr=%08x\n", bad_instr);
            p->trapframe->era += 4;
        }
    ale_done:;
    }
#else
    else if (ecode_val == 0x1 || ecode_val == 0x2 || ecode_val == 0x3 ||
             ecode_val == 0x4) {
        // Page fault: PIL/PIS/PIF (0x1/0x2/0x3) -> lazy alloc.
        // PIF (instruction fetch) is required for mmap(PROT_EXEC): glibc's
        // loader maps libc lazily and the first fetch must populate the page.
        uint64 va = r_csr_badv();
        int la_was_present = 0;
        /* a97: look the VMA up once and reuse the pre-check leaf pointer
         * for vmatrylazytouch() and the TLB pair reload. */
        struct proc *vo = proc_vma_owner(p);
        struct vma *pv = 0;
        {
            int vh = p->vma_my_hint;
            if ((uint)vh < (uint)vo->vma_n) {
                struct vma *h = &vo->vmas[vh];
                if (h->valid == 1 && va >= h->addr && va < h->addr + h->length)
                    pv = h;
            }
        }
        if (!pv) pv = findvma(p, va);
        pte_t *cpte = 0;
        {
            uint64 ecode = ecode_val;
            cpte = walk(p->pagetable, PGROUNDDOWN(va), 0);
            la_was_present = (cpte && (*cpte & PTE_V));
#ifdef LOONGARCH
            if (la_was_present && p->lamm && p->lamm->img &&
                p->lamm->img->code_ok &&
                va >= p->lamm->img->code_va &&
                va < p->lamm->img->code_va + p->lamm->img->code_span) {
                la_code_disable(p);
                goto page_fault_done;
            }
#endif
            /*
             * A store into a mapping without PROT_WRITE is a real SIGSEGV
             * (Linux: mprotect02's child writes to a PROT_READ MAP_SHARED
             * file page).  The RISC-V handler has the same check for
             * scause 15; without it the write page fault was answered by
             * mapping the page read-only again and the child looped.
             */
            if (ecode == 0x2 || ecode == 0x4) {
                if (pv && !(pv->prot & PROT_WRITE)) {
                    p->sig_pending |= (1ULL << (SIGSEGV - 1));
                    proc_fast_sync(p);
                    goto page_fault_done;
                }
            }
            if ((ecode == 0x2 || ecode == 0x4) && cpte && (*cpte & PTE_V) &&
                (*cpte & PTE_COW)) {
                if (cow_break(p->pagetable, va) == 0)
                    goto page_fault_done;
                goto unexpected_scause;
            }
            if (ecode == 0x4 && cpte && (*cpte & PTE_V) && (*cpte & PTE_W)) {
                /* Hardware dirty-tracking fault: mark dirty and retry. */
                *cpte |= PTE_D;
                invtlb_va(va);
                goto page_fault_done;
            }
        }
        int la_fast_ok = 0;
        if (!la_was_present && !pv && p->heap_start != 0 &&
            va >= p->heap_start && va < p->sz) {
            uint64 hv = PGROUNDDOWN(va);
#ifdef LOONGARCH
            int in_dblk = 0;
            if (p->lamm && !p->lamm->dheap_disabled && p->lamm->dheap_va &&
                hv >= p->lamm->dheap_va &&
                hv < p->lamm->dheap_va + LA_DBLOCK_SIZE)
                in_dblk = 1;
            if (!in_dblk)
#endif
            {
                pte_t *hpt = cpte ? cpte : walk(p->pagetable, hv, 1);
                if (hpt && !(*hpt & PTE_V)) {
                    cpte = hpt;
#if defined(LOONGARCH) && defined(LA2K1000)
                    int perm = PTE_P | PTE_PLV | PTE_W | PTE_MAT | PTE_D;
#else
                    int perm = PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
#endif
                    int hb = 1;
                    uint64 seq = (hv == p->last_fault_va + PGSIZE)
                                     ? p->anon_batch + 1 : 1;
                    p->anon_batch = seq;
                    if (seq >= 4 && hv == p->last_fault_va + PGSIZE &&
                        p->sz > hv) {
                        uint64 rem = (p->sz - hv) >> PGSHIFT;
                        if (rem > 64) rem = 64;
                        if (rem > 1) hb = (int)rem;
                    }
                    p->last_fault_va = hv + (uint64)(hb - 1) * PGSIZE;
                    void *hpa = kalloc();
                    if (hpa != NULL) {
                        *hpt = PA2PTE((uint64)hpa) | perm | PTE_V;
                        if (hb > 1)
                            map_anon_batch(p->pagetable, hv + PGSIZE, hb - 1,
                                           perm);
                        p->fault_cnt = 0;
                        la_fast_ok = 1;
                    }
                }
            }
        }
        if (!la_fast_ok && !la_was_present && pv && pv->f == NULL && (pv->prot & PROT_WRITE)) {
            uint64 va_al = PGROUNDDOWN(va);
            pte_t *fpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
            if (fpt && !(*fpt & PTE_V)) {
                cpte = fpt;
                int perm;
#if defined(LOONGARCH) && defined(LA2K1000)
                perm = PTE_P | PTE_PLV | PTE_MAT;
                if (!(pv->prot & PROT_READ)) perm |= PTE_NR;
                if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
                if (!(pv->prot & PROT_EXEC)) perm |= PTE_NX;
#else
                perm = PTE_U | PTE_MAT | PTE_P;
                if (!(pv->prot & PROT_READ)) perm |= PTE_NR;
                if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
                if (!(pv->prot & PROT_EXEC)) perm |= PTE_NX;
#endif
                int batch = 1;
                uint64 lim = pv->addr + pv->length;
                uint64 seq = (va_al == p->last_fault_va + PGSIZE)
                                 ? p->anon_batch + 1 : 1;
                p->anon_batch = seq;
                if (seq >= 4 && va_al == p->last_fault_va + PGSIZE &&
                    lim > va_al) {
                    uint64 rem = (lim - va_al) >> PGSHIFT;
                    if (rem > 64) rem = 64;
                    if (rem > 1) batch = (int)rem;
                }
                p->last_fault_va = va_al + (uint64)(batch - 1) * PGSIZE;
                void *pa = kalloc();
                if (pa != NULL) {
                    *fpt = PA2PTE((uint64)pa) | perm | PTE_V;
                    if (batch > 1)
                        map_anon_batch(p->pagetable, va_al + PGSIZE,
                                       batch - 1, perm);
                    vma_note_mapped_fast(pv, va_al,
                                         (uint64)batch * PGSIZE);
                    p->fault_cnt = 0;
                    la_fast_ok = 1;
                }
            }
        }
        if (!la_fast_ok && !vmatrylazytouch_inner(va, pv, 1, cpte)) {
            /* Linux delivers SIGSEGV for an unresolvable user fault.  The
             * old path set p->killed, so the child exited with status 255
             * and LTP (e.g. fstat03) saw the wrong event.  Match RV:
             * queue SIGSEGV and let sig_deliver() apply the default action
             * or run a user handler. */
            if (p->fault_reports < 3) {
                printf("vma lazy touch failed: badv=%lx era=%lx pid=%d tid=%d\n",
                       va, era_val, p->pid, p->tid);
                p->fault_reports++;
            }
            p->sig_pending |= (1ULL << (SIGSEGV - 1));
            proc_fast_sync(p);
            goto page_fault_done;
        }
        /*
         * For a fresh PTE install the pair via TLBSRCH/TLBWR; QEMU's
         * invtlb helper otherwise flushes its entire host TLB.  Permission
         * updates/COW keep invtlb_va because QEMU's odd-page targeted flush
         * has a bug (& pagesize instead of | pagesize). */
        if (!la_was_present) {
            if (cpte) {
                /* Reuse the pre-walked leaf table base instead of walking
                 * all four levels again for the pair TLB reload. */
                uint64 va_al = PGROUNDDOWN(va);
                uint64 pair = va & ~0x1fffull;
                pte_t *tb = cpte - PX(0, va_al);
                la_tlb_update_pair(pair, tb[PX(0, pair)], tb[PX(0, pair) + 1]);
            } else {
                la_tlb_reload_va(p->pagetable, va);
            }
        } else {
            invtlb_va(va);
        }
    }
#endif
    else {
        if (era_val == old_era) tick_from_kernel = 1;
        if ((which_dev = devintr()) != 0) {
            tick_from_kernel = 0;
            // ok
        } else {
            tick_from_kernel = 0;
    unexpected_scause:
#ifdef LA2K1000
        printf("usertrap(): unexpected trapcause %x pid=%d\n", estat_val, p->pid);
        printf("            ecode=%x esub=%x era=%lx badv=%lx badi=%x\n", ecode_val, esubcode_val,
               r_csr_era(), r_csr_badv(), r_csr_badi());
#else
        printf("usertrap(): unexpected trapcause %x pid=%d\n", estat_val, p->pid);
        printf("            era=%ld badi=%x\n", era_val, r_csr_badi());
#endif
        p->killed = 1;
        proc_fast_sync(p);
        }
    }

page_fault_done:
    if (p->killed) exit(-1);

    // give up the CPU if this is a timer interrupt.
    if (which_dev == 2 && sched_other_runnable()) yield();

    if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);

    usertrapret(p);
}

/*
 * A60 fast syscall entry/exit (see uservec.S).  Same contract as the
 * RISC-V usertrap_fast(): trapframe has only ra/sp/a0-a7/t0-t8 saved;
 * fp/s0-s8 are preserved by the C ABI and tp/r21 by swtch().
 */
static inline void fast_return_setup(struct trapframe *tf) {
    w_csr_eentry((uint64)uservec);
    w_csr_prmd(PRMD_PPLV | PRMD_PIE);
    w_csr_era(tf->era);
}

__attribute__((used)) struct trapfast_ret usertrap_fast_post_slow(struct trapframe *tf) {
    struct proc *p = (struct proc *)tf->cached_proc;
    struct trapfast_ret r;
    if (p->killed) exit(-1);
    if (need_resched) {
        need_resched = 0;
        if (p->state == RUNNING) yield();
    }
    if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);
    fast_return_setup(tf);
    r.tf = (uint64)tf;
    r.next = 0;
    return r;
}

struct trapfast_ret usertrap_fast(struct trapframe *tf) {
    struct proc *p = (struct proc *)tf->cached_proc;
    struct trapfast_ret r;
    kernel_ie = 0;

    uint64 n = tf->a7;
    if (p->ptraced || (uint32)(n - 220) < 2 || n >= 400) {
        r.tf = (uint64)tf;
        r.next = (uint64)usertrap;
        return r;
    }
    if (n == 139) {
        /* rt_sigreturn: restore registers straight from the resident user
         * mcontext when no further signal is pending, skipping the trapframe
         * write+read round trip; fall back to the normal path otherwise. */
        if (p->killed) exit(-1);
        uint64 mctx = sig_restore_context_direct(p);
        if (p->killed) exit(-1);
        if (mctx && !p->sig_pending && !p->sig_suspend_restore) {
            /* N40 entry expects eentry=uservec, PRMD=PPLV|PIE, era=user pc;
             * install them as usertrapret() would, and leave tf in SAVE0. */
            w_csr_eentry((uint64)uservec);
            w_csr_prmd(PRMD_PPLV | PRMD_PIE);
            w_csr_era(*(uint64 *)mctx);
            sig_userret(mctx, (uint64)tf);
        }
        if (mctx)
            sig_apply_mcontext(p, mctx);
        if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);
        usertrapret(p);
        r.tf = (uint64)tf;
        r.next = 0;
        return r;   /* unreachable at runtime */
    }
    if (p->killed) exit(-1);
    tf->era = r_csr_era() + 4;
    {
        uint64 (*fn)(void) = syscalls[n];
        if (fn) tf->a0 = fn();
        else syscall(p);
    }
    if (p->killed) exit(-1);
    if (p->sig_pending || p->sig_suspend_restore) {
        r.tf = (uint64)tf;
        r.next = (uint64)usertrap_fast_finish;
        return r;
    }
    fast_return_setup(tf);
    r.tf = (uint64)tf;
    r.next = 0;
    return r;
}

struct trapfast_ret usertrap_fast_finish(struct trapframe *tf) {
    struct proc *p = myproc();
    struct trapfast_ret r;
    if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);
    fast_return_setup(tf);
    r.tf = (uint64)tf;
    r.next = 0;
    return r;
}

void trapframedump(void) {
    struct proc *p = myproc();
    printf("trapframe dump: ra=%ld\n", p->trapframe->ra);
    printf("trapframe dump: tp=%ld\n", p->trapframe->tp);
    printf("trapframe dump: sp=%ld\n", p->trapframe->sp);
    printf("trapframe dump: a0=%ld\n", p->trapframe->a0);
    printf("trapframe dump: a1=%ld\n", p->trapframe->a1);
    printf("trapframe dump: a2=%ld\n", p->trapframe->a2);
    printf("trapframe dump: a3=%ld\n", p->trapframe->a3);
    printf("trapframe dump: a4=%ld\n", p->trapframe->a4);
    printf("trapframe dump: a5=%ld\n", p->trapframe->a5);
    printf("trapframe dump: a6=%ld\n", p->trapframe->a6);
    printf("trapframe dump: a7=%ld\n", p->trapframe->a7);
    printf("trapframe dump: t0=%ld\n", p->trapframe->t0);
    printf("trapframe dump: t1=%ld\n", p->trapframe->t1);
    printf("trapframe dump: t2=%ld\n", p->trapframe->t2);
    printf("trapframe dump: t3=%ld\n", p->trapframe->t3);
    printf("trapframe dump: t4=%ld\n", p->trapframe->t4);
    printf("trapframe dump: t5=%ld\n", p->trapframe->t5);
    printf("trapframe dump: t6=%ld\n", p->trapframe->t6);
    printf("trapframe dump: t7=%ld\n", p->trapframe->t7);
    printf("trapframe dump: t8=%ld\n", p->trapframe->t8);
    printf("trapframe dump: r21=%ld\n", p->trapframe->r21);
    printf("trapframe dump: fp=%ld\n", p->trapframe->fp);
    printf("trapframe dump: s0=%ld\n", p->trapframe->s0);
    printf("trapframe dump: s1=%ld\n", p->trapframe->s1);
    printf("trapframe dump: s2=%ld\n", p->trapframe->s2);
    printf("trapframe dump: s3=%ld\n", p->trapframe->s3);
    printf("trapframe dump: s4=%ld\n", p->trapframe->s4);
    printf("trapframe dump: s5=%ld\n", p->trapframe->s5);
    printf("trapframe dump: s6=%ld\n", p->trapframe->s6);
    printf("trapframe dump: s7=%ld\n", p->trapframe->s7);
    printf("trapframe dump: s8=%ld\n", p->trapframe->s8);
    printf("trapframe dump: kernel_sp=%ld\n", p->trapframe->kernel_sp);
    printf("trapframe dump: kernel_trap=%ld\n", p->trapframe->kernel_trap);
    printf("trapframe dump: era=%ld\n", p->trapframe->era);
    printf("trapframe dump: kernel_hartid=%ld\n", p->trapframe->kernel_hartid);
    printf("trapframe dump: kernel_pgdl=%ld\n", p->trapframe->kernel_pgdl);
    return;
}
//
// return to user space
//
/*
 * Lean LoongArch anonymous page-fault handler for the trampoline fast path.
 * Mirrors rv_user_pf_fast(): returns 0 when handled (instruction retried),
 * 1 to fall back to the full trap path.
 */
__attribute__((noinline)) uint64 la_user_pf_fast(struct trapframe *tf) {
    struct proc *p = (struct proc *)tf->cached_proc;
    if (p->fast_flags || need_resched) return 1;
    uint32 ecode = (r_csr_estat() & CSR_ESTAT_ECODE) >> 16;
    if (ecode != 0x1 && ecode != 0x2 && ecode != 0x4) return 1;
    uint64 va = r_csr_badv();
    if (va >= MAXVA) return 1;
    uint64 va_al = PGROUNDDOWN(va);
    struct proc *vo = proc_vma_owner(p);
    struct vma *pv = 0;
    {
        int vn = vo->vma_n;
        if (vn > 0) {
            int vh = p->vma_my_hint;
            if ((uint)vh < (uint)vn) {
                struct vma *h = &vo->vmas[vh];
                if (h->valid == 1 && va >= h->addr && va < h->addr + h->length)
                    pv = h;
            }
            if (!pv) {
                vh = vo->vma_hint;
                if ((uint)vh < (uint)vn) {
                    struct vma *h = &vo->vmas[vh];
                    if (h->valid == 1 && va >= h->addr && va < h->addr + h->length) {
                        pv = h;
                        p->vma_my_hint = vh;
                    }
                }
            }
            if (!pv) {
                vh = vo->vma_hint2;
                if ((uint)vh < (uint)vn) {
                    struct vma *h = &vo->vmas[vh];
                    if (h->valid == 1 && va >= h->addr && va < h->addr + h->length) {
                        pv = h;
                        p->vma_my_hint = vh;
                    }
                }
            }
            if (!pv && (vo->vma_min == 0 ||
                        (va >= vo->vma_min && (vo->vma_max == 0 || va < vo->vma_max))))
                pv = findvma(p, va);
        }
    }
    pte_t *cpte = 0;
    {
        uint64 _b = va_al & ~(uint64)UVM_CHUNK_MASK;
        pte_t *_l = uvm_2m_pt_cached(p->pagetable, _b);
        if (_l) cpte = &_l[PX(0, va_al)];
    }
    if (ecode == 0x2 || ecode == 0x4) {
        if (pv && !(pv->prot & PROT_WRITE)) return 1;
        if (cpte && (*cpte & PTE_V) && (*cpte & PTE_COW)) {
            if (cow_break(p->pagetable, va) == 0) return 0;
            return 1;
        }
        if (ecode == 0x4 && cpte && (*cpte & PTE_V) && (*cpte & PTE_W))
            return 1;
    }
    int perm;
    int in_dblk = 0;
#ifdef LOONGARCH
    if (!pv && p->lamm && !p->lamm->dheap_disabled && p->lamm->dheap_va &&
        va_al >= p->lamm->dheap_va &&
        va_al < p->lamm->dheap_va + LA_DBLOCK_SIZE)
        in_dblk = 1;
#endif
    if (pv) {
        if (pv->f != NULL || !(pv->prot & PROT_WRITE)) return 1;
#if defined(LOONGARCH) && defined(LA2K1000)
        if (__builtin_expect(pv->prot == (PROT_READ | PROT_WRITE), 1))
            perm = PTE_P | PTE_PLV | PTE_MAT | PTE_W | PTE_D;
        else {
            perm = PTE_P | PTE_PLV | PTE_MAT;
            if (!(pv->prot & PROT_READ)) perm |= PTE_NR;
            if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
            if (!(pv->prot & PROT_EXEC)) perm |= PTE_NX;
        }
#else
        if (__builtin_expect(pv->prot == (PROT_READ | PROT_WRITE), 1))
            perm = PTE_U | PTE_MAT | PTE_P | PTE_W | PTE_D;
        else {
            perm = PTE_U | PTE_MAT | PTE_P;
            if (!(pv->prot & PROT_READ)) perm |= PTE_NR;
            if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_D;
            if (!(pv->prot & PROT_EXEC)) perm |= PTE_NX;
        }
#endif
        int batch = 1;
        if (__builtin_expect(va_al == p->last_fault_va + PGSIZE, 0)) {
            uint64 seq = p->anon_batch + 1;
            p->anon_batch = seq;
            uint64 lim = pv->addr + pv->length;
            if (seq >= 4 && lim > va_al) {
                uint64 rem = (lim - va_al) >> PGSHIFT;
                if (rem > 64) rem = 64;
                if (rem > 1) batch = (int)rem;
            }
        } else {
            p->anon_batch = 1;
        }
        p->last_fault_va = va_al + (uint64)(batch - 1) * PGSIZE;
        pte_t *fpt;
        if (batch > 1) {
            if (map_anon_batch_alloc(p->pagetable, va_al, batch, perm) != 0)
                return 1;
            fpt = cpte ? cpte : walk(p->pagetable, va_al, 0);
            if (!fpt) return 1;
        } else {
            fpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
            if (!fpt || (*fpt & PTE_V)) return 1;
            void *pa = kalloc_fault();
            if (!pa) return 1;
            *fpt = PA2PTE((uint64)pa) | perm | PTE_V;
        }
        {
            uint64 _hi = va_al + (uint64)batch * PGSIZE;
            if (!pv->mapped) {
                pv->mapped = 1;
                pv->mapped_lo = va_al;
                pv->mapped_hi = _hi;
            } else {
                if (va_al < pv->mapped_lo) pv->mapped_lo = va_al;
                if (_hi > pv->mapped_hi) pv->mapped_hi = _hi;
            }
        }
        p->fault_cnt = 0;
        uint64 pair = va & ~0x1fffull;
        pte_t *tb = fpt - PX(0, va_al);
        la_tlb_update_pair(pair, tb[PX(0, pair)], tb[PX(0, pair) + 1]);
        return 0;
    }
    if (in_dblk || !(ecode != 0x3 && vo->heap_start != 0 &&
          va >= vo->heap_start && va < vo->sz))
        return 1;
#if defined(LOONGARCH) && defined(LA2K1000)
    perm = PTE_P | PTE_PLV | PTE_W | PTE_MAT | PTE_D;
#else
    perm = PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
#endif
    int hb = 1;
    if (__builtin_expect(va_al == p->last_fault_va + PGSIZE, 0)) {
        uint64 seq = p->anon_batch + 1;
        p->anon_batch = seq;
        if (seq >= 4 && vo->sz > va_al) {
            uint64 rem = (vo->sz - va_al) >> PGSHIFT;
            if (rem > 64) rem = 64;
            if (rem > 1) hb = (int)rem;
        }
    } else {
        p->anon_batch = 1;
    }
    p->last_fault_va = va_al + (uint64)(hb - 1) * PGSIZE;
    pte_t *hpt;
    if (hb > 1) {
        if (map_anon_batch_alloc(p->pagetable, va_al, hb, perm) != 0)
            return 1;
        hpt = cpte ? cpte : walk(p->pagetable, va_al, 0);
        if (!hpt) return 1;
    } else {
        hpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
        if (!hpt || (*hpt & PTE_V)) return 1;
        void *hpa = kalloc_fault();
        if (!hpa) return 1;
        *hpt = PA2PTE((uint64)hpa) | perm | PTE_V;
    }
    p->fault_cnt = 0;
    uint64 pair = va & ~0x1fffull;
    pte_t *tb = hpt - PX(0, va_al);
    la_tlb_update_pair(pair, tb[PX(0, pair)], tb[PX(0, pair) + 1]);
    return 0;
}

void usertrapret(struct proc *p) {

    /* a45: CRMD.IE is already 0 here (usertrap clears the mirror, forkret
     * runs from the scheduler with interrupts off), and eentry/PRMD are
     * written unconditionally (1 CSR each) instead of loading flags. */
    // send syscalls, interrupts, and exceptions to uservec.S
    w_csr_eentry((uint64)uservec);

    /* v2224: uservec/userret operate on p->trapframe via SAVE0. */

    // set up trapframe values that uservec will need when
    // the process next re-enters the kernel.  kernel_pgdl is unused since
    // v21.15 (uservec keeps the user table installed; DMW maps the kernel).
    /* v2217: kernel_sp/kernel_trap/kernel_hartid set at proc setup and dispatch. */

    // set up the registers that uservec.S's ertn will use
    // to get to user space.

    // PRMD must be PPLV=3/PIE=1 for ertn to user mode; a constant write is
    // cheaper than loading/testing a dirty flag on every trap return.
    w_csr_prmd(PRMD_PPLV | PRMD_PIE);

#ifdef LA2K1000
    // 2K1000: 保持 CRMD 不变，避免引入页表模式切换等副作用
#endif

    // set Exception Return Address to the saved user pc.
    // 若 era 为 0（未初始化），以 0 作为无效值会立即触发异常
#ifdef LA2K1000
    if (p->trapframe->era == 0) {
        // init 进程：入口设为 0（uvmfirst 在 0..2*PGSIZE ），紧接着的格式化进程会设置 sp
        p->trapframe->era = 0;
    }
#endif
    w_csr_era(p->trapframe->era);

    // jump to uservec.S (a kernel DMW address).  Since v21.15 the user page
    // table is already installed (non-KPTI), so userret only restores the
    // user registers and returns with ertn.
    userret((uint64)p->trapframe);
}

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void kerneltrap() {
    int which_dev = 0;
    kernel_ie = 0;   /* hardware cleared CRMD.IE on trap entry */
    uint64 era = r_csr_era();
    uint64 prmd = r_csr_prmd();

    if ((prmd & PRMD_PPLV) != 0) panic("kerneltrap: not from privilege0");
    if (intr_get() != 0) panic("kerneltrap: interrupts enabled");

    if ((which_dev = devintr()) == 0) {
#ifdef LA2K1000
        printf("estat %x\n", r_csr_estat());
        printf("era=%lx eentry=%lx badv=%lx badi=%x crmd=%x prmd=%x pgdl=%lx pgdh=%lx\n",
               r_csr_era(), r_csr_eentry(), r_csr_badv(), r_csr_badi(), r_csr_crmd(), r_csr_prmd(),
               r_csr_pgdl(), 0UL /* no r_csr_pgdh helper */);
        backtrace();
#else
        printf("estat %x\n", r_csr_estat());
        printf("era=%lx eentry=%lx\n", r_csr_era(), r_csr_eentry());
#endif
        panic("kerneltrap");
    }

    // give up the CPU if this is a timer interrupt.
    if (which_dev == 2 && myproc() != 0 && myproc()->state == RUNNING) yield();

    // the yield() may have caused some traps to occur,
    // so restore trap registers for use by kernelvec.S's instruction.
    w_csr_era(era);
    w_csr_prmd(prmd);
    /* ertn restores IE from PRMD.PIE (the pre-trap IE captured at entry). */
    kernel_ie = (prmd & PRMD_PIE) != 0;
}

void machine_trap() { panic("machine error"); }

void clockintr() {
    int _tl = fastspin_enter(&tickslock);
    ticks++;
    if (++la_tick20 >= 20) la_tick20 = 0;
    struct proc *cp = mycpu()->proc;
    la_rt_window = (la_tick20 == 0) &&
        !(cp && cp->sched_policy != 0 && cp->sleep_deadline == 0);
    if (++la_tick10 >= 10) la_tick10 = 0;
    la_rt_slice_begin = r_time();
    rt_throttle_active = rt_throttle_compute();
    /* Per-process CPU accounting for times(2).  On this target PRMD_PPLV
     * is 3 when the interrupt came from user mode, 0 from the kernel. */
    if (cp && cp->state == RUNNING) {
        if (tick_from_kernel || !(r_csr_prmd() & PRMD_PPLV)) cp->stime++;
        else cp->utime++;
    }
    if (la_tick10 == 0) {
        int _cur = 0, _sl;
        while ((_sl = proc_active_next(&_cur)) >= 0) {
            struct proc *pp = &proc[_sl];
            /* v2254: is_shell is classified once at exec; checking it before
             * the state and avoiding four strcmp()s per runnable task keeps
             * this lock-held tick walk short under cyclictest stress loads. */
            if (!pp->is_shell || pp->state != RUNNABLE) continue;
            proc_fresh_set(pp, 1);
            pp->fresh_ticks = 2;
        }
    }
    wakeup(&ticks);
    poll_notify();
    fastspin_exit(&tickslock, _tl);

    check_alarms();
}

volatile uint64 clock_counter = 0;
volatile uint64 virtio_counter = 0;
volatile uint64 uart_counter = 0;

inline uint64 get_clock() {
    // printf("clock_counter = %lu\n", clock_counter);
    return clock_counter;
}

inline uint64 get_virtio() { return virtio_counter; }

inline uint64 get_uart() { return uart_counter; }

void counter(int irq) {
    acquire(&interrupt);
    switch (irq) {
        case CLOCK_IRQ:  // 5
            clock_counter++;
            break;
        case PCIE_IRQ:  // 32
            virtio_counter++;
            break;
        case UART0_IRQ:  // 2
            uart_counter++;
            break;
    }
    release(&interrupt);
    return;
}

// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.
int devintr() {
    uint32 estat = r_csr_estat();
    uint32 ecfg = r_csr_ecfg();

    if (estat & ecfg & HWI_VEC) {
        // this is a hardware interrupt, via IOCR.

        // irq indicates which device interrupted.
        uint64 irq = extioi_claim();
        if (irq & (1UL << UART0_IRQ)) {
            counter(UART0_IRQ);
            uartintr();

            // tell the apic the device is
            // now allowed to interrupt again.

            extioi_complete(1UL << UART0_IRQ);
        } else if (irq & (1UL << PCIE_IRQ)) {
            counter(PCIE_IRQ);
            virtio_disk_intr();
        } else if (irq) {
            printf("unexpected interrupt irq=%ld\n", irq);

            apic_complete(irq);
            extioi_complete(irq);
        }

        return 1;
    } else if (estat & ecfg & TI_VEC) {
        // timer interrupt,

        if (cpuid() == 0) {
            clock_counter++;
            clockintr();
        }

        // acknowledge the timer interrupt by clearing
        // the TI bit in TICLR.
        w_csr_ticlr(r_csr_ticlr() | CSR_TICLR_CLR);

        return 2;
    } else {
        return 0;
    }
}
