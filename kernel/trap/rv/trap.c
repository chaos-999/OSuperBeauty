#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include <lock/lock.h>
#include "lock/fastlock.h"
#include <proc/proc.h>
#include "defs.h"
#include "syscall/syscall.h"
extern uint64 (*syscalls[])(void);

static volatile int tick_from_kernel;
#include "fs/vfs/file.h"
#include "fs/ramfs.h"
#include <lib/sbi.h>
#include <mem.h>

struct spinlock interrupt;
struct spinlock tickslock;
uint ticks;
int need_resched;

extern char trampoline[], uservec[], userret[], sig_userret[];
extern char sig_trampoline[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

static uint64 timer_armed; /* last deadline written to the SBI timer */
static void sleepq_init(void);

/* v21.56: RV reprograms the SBI timer on demand; no one-shot watchdog. */
void timer_check(void) {}

void trapinit(void) {
    w_sstatus(r_sstatus() & ~(3ULL << 13)); /* start with FS=Off */
    sleepq_init();
    initlock(&tickslock, "time");
    initlock(&interrupt, "interrupt");
    // 设置初始的时钟中断
    extern uint64 timer_next_tick;
    timer_next_tick = r_time() + 100000;
    w_stimecmp(timer_next_tick);
    timer_armed = timer_next_tick;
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

static int vmatrylazytouch_ctx(uint64 va, struct vma *pre_v, int have_v,
                               pte_t *pre_pte) {
    struct proc *p = myproc();
    struct vma *v = have_v ? pre_v : findvma(p, va);
    if (v && (v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0)
        return 0;   /* PROT_NONE: genuine fault, never map it */
    if (v) vma_note_mapped_fast(v, va, PGSIZE);
    // printf("here1\n");
    if (v == 0) {
        if (__builtin_expect(PGROUNDDOWN(va) == SIG_TRAMPOLINE, 0)) {
            pte_t *tp = walk(p->pagetable, SIG_TRAMPOLINE, 1);
            if (!tp) return 0;
            if (!(*tp & PTE_V))
                *tp = PA2PTE((uint64)sig_trampoline) | PTE_U | PTE_R | PTE_X | PTE_V;
            return 1;
        }
        /* v2321: lazy ELF image page (file-backed PT_LOAD range). */
        int er = exec_img_touch(p, va);
        if (er > 0) return 1;
        if (er < 0) return 0;
        /* v21.43: the exec stack is no longer mapped eagerly.  A fault
         * anywhere inside [USTACK, USTACK_TOP) maps one zero page. */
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
            int shr = mappages_try(p->pagetable, PGROUNDDOWN(va), PGSIZE,
                                   (uint64)spa, PTE_U | PTE_R | PTE_W);
            if (shr != 0) { kfree(spa); return shr == -2 ? 1 : 0; }
            return 1;
        }
        /*
         * Defensive demand-zero path for a hole in the brk heap: any
         * unmapped page between heap_start and sz may be faulted in as a
         * zero page instead of killing the process.
         */
        struct proc *owner = proc_vma_owner(p);
        if (owner->heap_start == 0 || va < owner->heap_start || va >= owner->sz) return 0;
        /* v21.48: batch a sequential brk run (see the VMA path below).
         * One leaf walk serves both the zero-page check and the install. */
        {
            uint64 hv = PGROUNDDOWN(va);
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
            uint64 seq = (hv == p->last_fault_va + PGSIZE) ? p->anon_batch + 1 : 1;
            p->anon_batch = seq;
            if (seq >= 4 && hv == p->last_fault_va + PGSIZE && owner->sz > hv) {
                uint64 rem = (owner->sz - hv) >> PGSHIFT;
                if (rem > 64) rem = 64;
                if (rem > 1) hb = (int)rem;
            }
            p->last_fault_va = hv + (uint64)(hb - 1) * PGSIZE;
            void *hpa = kalloc();
            if (hpa == NULL) return 0;
            *hpt = PA2PTE((uint64)hpa) | PTE_U | PTE_R | PTE_W | PTE_V;
            if (hb > 1)
                map_anon_batch(p->pagetable, hv + PGSIZE, hb - 1, PTE_U | PTE_R | PTE_W);
            return 1;
        }
        /* v21.14: no satp write on trap return any more.  A PTE that was
         * not present cannot have a cached translation, so no flush is
         * needed; QEMU implements sfence.vma as a full TLB flush, which
         * made every lazy page fault evict the whole user TLB. */
        return 1;
    }
    // printf("here2\n");

    /*
     * If the page is already present but the access still faulted, the
     * permission bits are stale (a fixed/overlapping mapping or a partial
     * mprotect).  Upgrade the PTE from the current VMA instead of remapping.
     */
    /* v2291: walk once with allocation and reuse the leaf PTE pointer for
     * the install below; the old code walked twice on every lazy fault. */
    uint64 va_aligned = PGROUNDDOWN(va);
    pte_t *pte = pre_pte ? pre_pte : walk(p->pagetable, va_aligned, 1);
    if (pte == 0) return 0;
    if (*pte & PTE_V) {
        if ((v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0)
            return 0;  /* PROT_NONE: genuine fault, do not loop */
        if ((v->prot & PROT_WRITE) && is_zero_page(PTE2PA(*pte))) {
            /* The shared zero page is read-only everywhere: give this
             * mapping a private page before granting write access. */
            if (zero_page_unshare(p->pagetable, va_aligned) != 0)
                return 0;
            pte = walk(p->pagetable, va_aligned, 0);
            if (pte == 0 || (*pte & PTE_V) == 0) return 0;
        }
        if (v->prot & PROT_READ) *pte |= PTE_R;
        if (v->prot & PROT_WRITE) *pte |= PTE_W;
        if (v->prot & PROT_EXEC) *pte |= PTE_X | PTE_R;
        *pte |= PTE_U;
        sfence_vma_va(va_aligned);
        return 1;
    }

    /*
     * v21.47: a read-only mapping of an all-zero ramfs file is backed by the
     * one shared zero page (Linux does the same for tmpfs holes).  A large
     * one -- lat_pagefault maps a 645 MiB zero file -- otherwise allocates a
     * page per page and dies of OOM in the 1 GiB guest.
     */
    if (v->f != NULL && vma_zero_backed(v)) {
        int zperm = PTE_U | PTE_R;
        if (!(v->prot & PROT_EXEC)) zperm |= 0;
        if (*pte & PTE_V)
            return 1;
        *pte = PA2PTE(zero_page_pa()) | zperm | PTE_V;
        uint64 w0 = va_aligned & ~((uint64)16 * PGSIZE - 1);
        uint64 w1 = w0 + (uint64)16 * PGSIZE;
        if (w0 < v->addr) w0 = v->addr;
        if (w1 > v->addr + v->length) w1 = v->addr + v->length;
        map_zero_window(p->pagetable, w0, w1, zperm);
        vma_note_mapped_fast(v, w0, w1 - w0);
        sfence_vma_va(va_aligned);
        return 1;
    }

    /* File-backed pages are overwritten by the read; only partially read
     * pages need their tail zeroed.  Anonymous pages still need a zeroed
     * page (kalloc). */
    void *pa = (v->f != NULL) ? kalloc_nz() : kalloc();
    if (pa == NULL) return 0;

    // For file-backed mappings, read from file
    if (v->f != NULL) {
        int file_off = v->offset + PGROUNDDOWN(va - v->addr);
        int read_bytes = (v->f->f_type == FD_RAMFS)
            ? ramfs_read_kernel_page(v->f, (uint64)pa, PGSIZE, (uint64)file_off)
            : get_fops()->readat(v->f, (uint64)pa, PGSIZE, file_off);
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

    int perm = PTE_U;
    if (v->prot & PROT_READ) perm |= PTE_R;
    /*
     * RISC-V reserves W=1,R=0; Linux also makes writable mappings readable.
     * LTP memfd_create01 maps a memfd PROT_WRITE with MAP_SHARED and writes
     * one byte without ever asking for PROT_READ.
     */
    if (v->prot & PROT_WRITE) perm |= PTE_W | PTE_R;
    /*
     * RISC-V PTEs can encode execute-only pages, but LTP's mmap03 maps a
     * file with PROT_EXEC and then reads it with memcmp(); Linux userland
     * (and our LoongArch build) makes such a mapping readable.  Without
     * PTE_R the read faults forever because the VMA still says PROT_EXEC.
     */
    if (v->prot & PROT_EXEC) perm |= PTE_X | PTE_R;

    if (v->f != NULL && !(*pte & PTE_V)) {
        int dp = PTE_U | PTE_R;
        if (ramfs_try_map_file(p, v, va_aligned, dp)) {
            if (pa != 0) kfree(pa);
            return 1;
        }
    }

    /*
     * v21.48: an anonymous sequential run is mapped 16 pages at a time.
     * Under TCG one fault costs ~8 us (trap 2.4, kalloc 2.6, mappages+) and
     * a sequential toucher -- brk heap, malloc arena, mmap arena -- pays it
     * once per 4 KiB page.  Batching only when the faulting page is exactly
     * the page after the previous one keeps a sparse/random toucher at one
     * page per fault (no memory blow-up).
     */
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
            /* keep the freshly filled page, batch the rest */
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
        /* Another thread installed the page while we were filling it. */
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
    /* New PTE: no stale translation can exist; no flush needed. */

    return 1;
}

// set up to take exceptions and traps while in the kernel.
int vmatrylazytouch(uint64 va) {
    return vmatrylazytouch_ctx(va, 0, 0, 0);
}

__attribute__((used)) uint64 rv_uservec;
static uint64 rv_userret, rv_sig_userret;
void trap_kernelvec_arm(void) {
    w_stvec((uint64)kernelvec);
}
void trap_uservec_arm(void) {
    w_stvec(rv_uservec);
}
void trapinithart(void) {
    w_stvec((uint64)kernelvec);
    /* a45: cache the fixed trampoline entry/return virtual addresses instead
     * of recomputing TRAMPOLINE + (uservec - trampoline) on every trap. */
    rv_uservec = (uint64)uservec;
    rv_userret = (uint64)userret;
    rv_sig_userret = (uint64)sig_userret;
}

#if TRAP_PROF2
/*
 * B84: fine-grained C-side segmentation.  Each gap is accumulated separately;
 * an empty rdtime pair is measured each trap so the result can be corrected.
 */
struct b84_prof {
    uint64 n, ovh, roundtrip;
    uint64 g_entry_stvec, g_stvec_myproc, g_myproc_epc, g_epc_killed1;
    uint64 g_killed1_syscall, g_syscall_killed2, g_killed2_resched, g_resched_sig;
    uint64 g_sig_retentry, g_ret_stvec, g_ret_tg, g_ret_tf, g_ret_sr, g_ret_call;
    uint64 g_ret_enter, g_ret_myproc;
    uint64 max_ret_stvec, max_syscall, cnt_ret_big, timer_irq, kern_trap, sig_nz;
};
static struct b84_prof b84p;
static int b84p_done;
static uint64 b84p_prev;
static uint64 b84_t; /* last stamp, shared with usertrapret() */
#define B84_STAMP(field)                    \
    do {                                    \
        uint64 _nt = r_time();              \
        b84p.field += _nt - b84_t;          \
        b84_t = _nt;                        \
    } while (0)

static void b84_prof_dump(void) {
    uint64 n = b84p.n;
    uint64 tot = b84p.g_entry_stvec + b84p.g_stvec_myproc + b84p.g_myproc_epc +
                 b84p.g_epc_killed1 + b84p.g_killed1_syscall + b84p.g_syscall_killed2 +
                 b84p.g_killed2_resched + b84p.g_resched_sig + b84p.g_sig_retentry +
                 b84p.g_ret_stvec + b84p.g_ret_tg + b84p.g_ret_tf + b84p.g_ret_sr +
                 b84p.g_ret_call;
    printf("\n===== B84 C-SIDE PROFILE n=%lx (ticks/trap, 10MHz, 1tick=0.1us) =====\n", n);
    printf("entry->stvec   =%lx  stvec->myproc =%lx  myproc->epc  =%lx\n",
           b84p.g_entry_stvec / n, b84p.g_stvec_myproc / n, b84p.g_myproc_epc / n);
    printf("epc->killed    =%lx  killed->syscall=%lx syscall      =%lx\n",
           b84p.g_epc_killed1 / n, b84p.g_killed1_syscall / n, b84p.g_syscall_killed2 / n);
    printf("syscallret->k2 =%lx  k2->resched   =%lx  resched->sig =%lx\n",
           b84p.g_syscall_killed2 / n, b84p.g_killed2_resched / n, b84p.g_resched_sig / n);
    printf("sig->retentry  =%lx\n", b84p.g_sig_retentry / n);
    printf("ret: intr+w_stvec=%lx tg_shared=%lx trapframe=%lx sstatus/sepc=%lx call=%lx\n",
           b84p.g_ret_stvec / n, b84p.g_ret_tg / n, b84p.g_ret_tf / n, b84p.g_ret_sr / n,
           b84p.g_ret_call / n);
    printf("ret: enter->myproc=%lx myproc->intr=%lx\n",
           b84p.g_ret_enter / n, b84p.g_ret_myproc / n);
    printf("C-side total   =%lx  rdtime_pair_ovh=%lx  roundtrip(entry2entry)=%lx\n",
           tot / n, b84p.ovh / n, b84p.roundtrip / n);
    printf("max_ret_stvec=%lx max_syscall=%lx cnt_ret>1000=%lx timer_irq=%lx kern_trap=%lx sig_nz=%lx\n",
           b84p.max_ret_stvec, b84p.max_syscall, b84p.cnt_ret_big, b84p.timer_irq,
           b84p.kern_trap, b84p.sig_nz);
    printf("===== B84 C-SIDE END =====\n");
}
#endif

//
// handle an interrupt, exception, or system call from user space.
// called from trampoline.S
//
// Slow trap path: exceptions and device interrupts.  Kept out of line so that
// the syscall path in usertrap() below stays small enough for the current
// process pointer to live in a register instead of being spilled around the
// page-fault body.
void usertrap_other(struct proc *p, uint64 scause, uint64 sepc) {
    int which_dev = 0;

    /* v2262: stvec stays at uservec while the kernel runs with SIE=0;
     * the scheduler arms kernelvec only before enabling idle interrupts. */
#if TRAP_PROF2
    B84_STAMP(g_entry_stvec);
#endif

    if (scause == 2) {
        if (((r_sstatus() >> 13) & 3) == 0) {
            /* Lazy FP: FS=Off traps the first FP instruction.  Load the
             * saved state and retry; a truly illegal instruction traps a
             * second time with FS=Dirty and is killed then. */
            fp_enable_lazy(p);
        } else {
            setkilled(p);
        }
    } else if (scause == 12 || scause == 13 || scause == 15) {
        // Page fault: Instruction (12), Load (13) or Store/AMO (15)
        // scause 12 matters for mmap(PROT_EXEC): glibc's loader maps libc
        // lazily and the first instruction fetch must populate the page.
        uint64 va = r_stval();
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
        pte_t *cpte = walk(p->pagetable, PGROUNDDOWN(va), 0);
        if (scause == 15) {
            if (pv && !(pv->prot & PROT_WRITE)) {
                p->sig_pending |= (1ULL << (SIGSEGV - 1));
                proc_fast_sync(p);
                goto page_fault_done;
            }
            if (cpte && (*cpte & PTE_V) && (*cpte & PTE_COW)) {
                if (cow_break(p->pagetable, va) == 0)
                    goto page_fault_done;
                p->sig_pending |= (1ULL << (SIGSEGV - 1));
                proc_fast_sync(p);
                goto page_fault_done;
            }
        }
        /*
         * Watchdog against unresolvable demand-paging loops.  The common
         * successful fault needs only the PTE permission check (and a
         * single store resetting fault_cnt), not the repeat-fault state
         * update; that bookkeeping is deferred to the unresolvable path.
         */
        /*
         * Hot anonymous VMA store/load fault: handle directly without the
         * generic vmatrylazytouch call, duplicate protection checks and
         * post-check walk.  Only the not-present leaf case is taken here;
         * COW, zero-page and permission-upgrade faults keep the slow path.
         */
        if (pv && pv->f == NULL && (pv->prot & PROT_WRITE) &&
            (scause == 15 || scause == 13)) {
            uint64 va_al = PGROUNDDOWN(va);
            pte_t *fpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
            if (fpt && !(*fpt & PTE_V)) {
                int perm = PTE_U;
                if (pv->prot & PROT_READ) perm |= PTE_R;
                if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_R;
                if (pv->prot & PROT_EXEC) perm |= PTE_X | PTE_R;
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
                    goto page_fault_done;
                }
            }
        }
        if (!pv && scause != 12 && vo->heap_start != 0 &&
            va >= vo->heap_start && va < vo->sz) {
            uint64 hv = PGROUNDDOWN(va);
            pte_t *hpt = cpte ? cpte : walk(p->pagetable, hv, 1);
            if (hpt && !(*hpt & PTE_V)) {
                int hb = 1;
                uint64 seq = (hv == p->last_fault_va + PGSIZE)
                                 ? p->anon_batch + 1 : 1;
                p->anon_batch = seq;
                if (seq >= 4 && hv == p->last_fault_va + PGSIZE &&
                    vo->sz > hv) {
                    uint64 rem = (vo->sz - hv) >> PGSHIFT;
                    if (rem > 64) rem = 64;
                    if (rem > 1) hb = (int)rem;
                }
                p->last_fault_va = hv + (uint64)(hb - 1) * PGSIZE;
                void *hpa = kalloc();
                if (hpa != NULL) {
                    *hpt = PA2PTE((uint64)hpa) | PTE_U | PTE_R | PTE_W | PTE_V;
                    if (hb > 1)
                        map_anon_batch(p->pagetable, hv + PGSIZE, hb - 1,
                                       PTE_U | PTE_R | PTE_W);
                    p->fault_cnt = 0;
                    goto page_fault_done;
                }
            }
        }
        if (!vmatrylazytouch_ctx(va, pv, 1, cpte)) {
            if (va == p->fault_va && sepc == p->fault_sepc) {
                p->fault_cnt++;
            } else {
                p->fault_va = va;
                p->fault_sepc = sepc;
                p->fault_cnt = 1;
            }
            if (p->fault_cnt > 8) {
                p->fault_cnt = 0;
                if (p->fault_reports < 3) {
                    printf("PF loop pid=%d va=%lx pc=%lx -> SIGSEGV\n",
                           p->pid, va, sepc);
                    p->fault_reports++;
                }
            }
            p->sig_pending |= (1ULL << (SIGSEGV - 1));
            proc_fast_sync(p);
        } else {
            pte_t *npte = cpte ? cpte : walk(p->pagetable, PGROUNDDOWN(va), 0);
            int ok = npte && (*npte & PTE_V) && (*npte & PTE_U);
            if (ok) {
                if (scause == 12) ok = (*npte & PTE_X) != 0;
                else if (scause == 13) ok = (*npte & PTE_R) != 0;
                else if (scause == 15) ok = (*npte & PTE_W) != 0;
            }
            if (ok) {
                p->fault_cnt = 0;
            } else {
                if (va == p->fault_va && sepc == p->fault_sepc) {
                    p->fault_cnt++;
                } else {
                    p->fault_va = va;
                    p->fault_sepc = sepc;
                    p->fault_cnt = 1;
                }
                if (p->fault_cnt > 8) {
                    p->fault_cnt = 0;
                    if (p->fault_reports < 3) {
                        printf("PF loop pid=%d va=%lx pc=%lx -> SIGSEGV\n",
                               p->pid, va, sepc);
                        p->fault_reports++;
                    }
                    p->sig_pending |= (1ULL << (SIGSEGV - 1));
                    proc_fast_sync(p);
                }
            }
        }
    } else if ((which_dev = devintr()) != 0) {
        // ok
    } else {
        printf("usertrap(): unexpected scause 0x%lx pid=%d\n", scause, p->pid);
        printf("            sepc=0x%lx stval=0x%lx\n", sepc, r_stval());
        setkilled(p);
    }

page_fault_done:
    // give up the CPU if this is a timer interrupt.
    if (which_dev == 2) {
#if TRAP_PROF2
        b84p.timer_irq++;
#endif
        need_resched = 0;
        if (sched_other_runnable()) yield();
    }
}

//
// handle a system call from user space.  Called from trampoline.S with the
// user page table installed and interrupts disabled.
//
// Almost every user trap is a system call, a syscall from user mode can never
// arrive with a device interrupt already asserted, and it needs none of the
// exception machinery above, so the slow path is out of line: this function
// only reads the cause, saves the user pc, arms stvec and dispatches.
//
void usertrap(void) {
#if TRAP_PROF2
    b84_t = r_time();
    {
        uint64 o0 = r_time(), o1 = r_time();
        b84p.ovh += o1 - o0;
    }
    if (b84p_prev) b84p.roundtrip += b84_t - b84p_prev;
    b84p_prev = b84_t;
#endif
    struct proc *p = myproc();
    uint64 scause = r_scause();
    kernel_ie = 0;   /* hardware cleared SIE on trap entry */

    if (scause == 8) {
        /*
         * Keep the entry check: a task killed while it was running user code
         * must not block in the syscall it just issued (its SIGKILL would not
         * be processed until that syscall returned).  A relaxed load.
         */
        /* v2262: kernelvec is armed lazily before idle interrupts. */
        if (killed_fast(p)) exit(-1);
        // sepc points at the ecall: return to the instruction after it.
        p->trapframe->epc = r_sepc() + 4;
        /* v2259: keep SIE=0 while in the syscall (locks then cost no CSR);
         * scheduler enables interrupts when it idles or sleeps. */
#if TRAP_PROF2
        B84_STAMP(g_killed1_syscall);
#endif
        syscall(p);
#if TRAP_PROF2
        {
            uint64 _nt = r_time();
            uint64 _d = _nt - b84_t;
            b84p.g_syscall_killed2 += _d;
            if (_d > b84p.max_syscall) b84p.max_syscall = _d;
            b84_t = _nt;
        }
#endif
    } else {
        // save user program counter; the exception paths use it as-is.
        uint64 old_epc = p->trapframe->epc;
        uint64 sepc = r_sepc();
        p->trapframe->epc = sepc;
        if ((scause & (1ULL << 63)) && sepc == old_epc)
            tick_from_kernel = 1;   /* timer IRQ was pending across a syscall */
#if TRAP_PROF2
        B84_STAMP(g_myproc_epc);
#endif
        usertrap_other(p, scause, sepc);
        tick_from_kernel = 0;
#if TRAP_PROF2
        B84_STAMP(g_resched_sig);
#endif
    }

    if (killed_fast(p)) {
        exit(-1);
    }
    if (need_resched) {
        need_resched = 0;
        if (p->state == RUNNING)
            yield();
    }
#if TRAP_PROF2
    if (p->sig_pending) b84p.sig_nz++;
#endif
    if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);
#if TRAP_PROF2
    B84_STAMP(g_sig_retentry);
#endif

    usertrapret(p);
}

//
// return to user space
//
void usertrapret(struct proc *p) {
#if TRAP_PROF2
    B84_STAMP(g_ret_enter);
#endif
#if TRAP_PROF2
    {
        uint64 _nt = r_time();
        uint64 _d = _nt - b84_t;
        b84p.g_ret_stvec += _d;
        b84p.g_ret_myproc += _d;
        if (_d > b84p.max_ret_stvec) b84p.max_ret_stvec = _d;
        if (_d > 1000) b84p.cnt_ret_big++;
        b84_t = _nt;
    }
#endif

    // we're about to switch the destination of traps from
    // kerneltrap() to usertrap(), so turn off interrupts until
    // we're back in user space, where usertrap() is correct.
    //
    /* v2260: on a trap from user mode hardware already left SPP=0,
     * SPIE=1, SIE=0; with kernel traps disabled while in the trap
     * (kernel_ie=0) and every tmp w_sstatus (SUM) restoring its snapshot,
     * sstatus is already in the exact shape sret needs.  Saves 2 CSRs. */

    // send syscalls, interrupts, and exceptions to uservec in trampoline.S
    w_stvec(rv_uservec);
#if TRAP_PROF2
    B84_STAMP(g_ret_tg);
#endif

    /* v2224: uservec/userret take the trapframe address from sscratch. */

#if TRAP_PROF2
    B84_STAMP(g_ret_tf);
#endif

    // set up trapframe values that uservec will need when
    // the process next traps into the kernel.  kernel_satp is unused since
    // v21.14 (uservec keeps the user table installed; it maps the kernel).
    // kernel_hartid is written by the scheduler: a process only changes hart
    // there, and uservec() loads tp (cpuid()) from it on every trap.
    /* v2217: kernel_sp/kernel_trap are fixed at proc setup/creation. */
#if TRAP_PROF2
    B84_STAMP(g_ret_sr);
#endif

    // set up the registers that trampoline.S's sret will use
    // to get to user space.

    // x already has SPP=0 and SPIE=1 from the single write above.
    // set S Exception Program Counter to the saved user pc.
    w_sepc(p->trapframe->epc);

    // jump to userret in trampoline.S at the top of memory.  Since v21.14
    // the user page table is already installed (non-KPTI), so userret only
    // restores the user registers and returns with sret.
    asm volatile("csrw sscratch, %0" : : "r"((uint64)p->trapframe));
#if TRAP_PROF2
    B84_STAMP(g_ret_call);
    b84p.n++;
    if (b84p.n >= 200000 && !b84p_done) {
        b84p_done = 1;
        b84_prof_dump();
    }
#endif
    ((void (*)(uint64))rv_userret)((uint64)p->trapframe);
}

/*
 * A60 fast syscall entry/exit (see trampoline.S).
 *
 * Entered from uservec with the trapframe holding only ra, sp, the
 * caller-saved registers and the syscall arguments; s0-s11 are still live in
 * the CPU because this C function preserves them by the RISC-V ABI, and
 * gp/tp are preserved by swtch().  It returns (tf, next) in a0/a1:
 *   next == 0                  -> userret_fast restores the saved subset
 *   next == usertrap_fast_finish -> signal pending; asm materializes
 *                                  s0-s11/gp/tp and jumps here to deliver
 *   next == usertrap           -> clone/fork/execve/rt_sigreturn/ptraced or
 *                                  rare syscall: asm materializes the full
 *                                  trapframe and jumps to the normal path
 */
static inline void fast_return_setup(struct trapframe *tf) {
    w_sepc(tf->epc);
    asm volatile("csrw sscratch, %0" : : "r"(tf));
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
        /* rt_sigreturn: when the saved frame is a resident single page and no
         * second signal/reschedule is pending, restore all user registers
         * straight from the user mcontext and sret, avoiding the trapframe
         * write+read round trip of apply_mcontext+userret.  The rare cases
         * materialize the trapframe and take the normal path. */
        if (p->killed) exit(-1);
        uint64 mctx = sig_restore_context_direct(p);
        if (p->killed) exit(-1);
        if (need_resched) {
            need_resched = 0;
            if (p->state == RUNNING) yield();
        }
        if (mctx && !p->sig_pending && !p->sig_suspend_restore) {
            /* N40 entry expects stvec=uservec, sscratch=trapframe,
             * sepc=user pc; install them as usertrapret() would. */
            w_sepc(*(uint64 *)mctx);
            w_stvec(rv_uservec);
            asm volatile("csrw sscratch, %0" : : "r"((uint64)p->trapframe));
            ((void (*)(uint64))rv_sig_userret)(mctx);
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
    tf->epc = r_sepc() + 4;
    {
        uint64 (*fn)(void) = syscalls[n];
        if (fn) tf->a0 = fn();
        else syscall(p);
    }
    if (p->killed) exit(-1);
    if (need_resched) {
        need_resched = 0;
        if (p->state == RUNNING) yield();
    }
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

/* Slow tail for a fast syscall that has a pending signal to deliver.
 * Return next == 0 so trampoline jumps userret_fast: the C ABI guarantees
 * the hardware callee-saved registers still hold the user values that
 * sig_handler_entry() leaves untouched in the trapframe. */
/*
 * Lean anonymous page-fault handler for the trampoline fast path (page
 * faults only).  The trampoline saves the same caller-saved register set as
 * a fast syscall (C preserves s0-s11/gp/tp), so we avoid the full 31-register
 * trapframe round trip here.  Returns 0 when the fault was resolved and the
 * instruction can be retried; returns 1 when the normal slow trap is needed.
 */
__attribute__((noinline)) uint64 rv_user_pf_fast(struct trapframe *tf) {
    struct proc *p = (struct proc *)tf->cached_proc;
    if (p->fast_flags || need_resched) return 1;
    uint64 scause = r_scause();
    uint64 va = r_stval();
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
    if (pv) {
        if (pv->f != NULL || !(pv->prot & PROT_WRITE)) return 1;
        if (scause == 15 && cpte && (*cpte & PTE_V) && (*cpte & PTE_COW)) {
            if (cow_break(p->pagetable, va) == 0) return 0;
            return 1;
        }
        int perm;
        if (__builtin_expect(pv->prot == (PROT_READ | PROT_WRITE), 1))
            perm = PTE_U | PTE_R | PTE_W;
        else {
            perm = PTE_U;
            if (pv->prot & PROT_READ) perm |= PTE_R;
            if (pv->prot & PROT_WRITE) perm |= PTE_W | PTE_R;
            if (pv->prot & PROT_EXEC) perm |= PTE_X | PTE_R;
        }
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
        if (batch > 1) {
            if (map_anon_batch_alloc(p->pagetable, va_al, batch, perm) != 0)
                return 1;
        } else {
            pte_t *fpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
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
        return 0;
    }
    if (!(scause != 12 && vo->heap_start != 0 &&
          va >= vo->heap_start && va < vo->sz))
        return 1;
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
    if (hb > 1) {
        if (map_anon_batch_alloc(p->pagetable, va_al, hb,
                                 PTE_U | PTE_R | PTE_W) != 0)
            return 1;
    } else {
        pte_t *hpt = cpte ? cpte : walk(p->pagetable, va_al, 1);
        if (!hpt || (*hpt & PTE_V)) return 1;
        void *hpa = kalloc_fault();
        if (!hpa) return 1;
        *hpt = PA2PTE((uint64)hpa) | PTE_U | PTE_R | PTE_W | PTE_V;
    }
    p->fault_cnt = 0;
    return 0;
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

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void kerneltrap() {
    int which_dev = 0;
    kernel_ie = 0;   /* hardware cleared SIE on trap entry */
#if TRAP_PROF2
    if (!b84p_done) b84p.kern_trap++;
#endif
    uint64 sepc = r_sepc();
    uint64 sstatus = r_sstatus();
    uint64 scause = r_scause();

    if ((sstatus & SSTATUS_SPP) == 0) panic("kerneltrap: not from supervisor mode");
    if (intr_get() != 0) panic("kerneltrap: interrupts enabled");

    if ((which_dev = devintr()) == 0) {
        // interrupt or trap from an unknown source
        printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
        panic("kerneltrap");
    }

    // give up the CPU if this is a timer interrupt.
    if (which_dev == 2 && myproc() != 0 && myproc()->state == RUNNING) yield();

    // the yield() may have caused some traps to occur,
    // so restore trap registers for use by kernelvec.S's sepc instruction.
    w_sepc(sepc);
    w_sstatus(sstatus);
    /* sret restores SIE from SPIE (the pre-trap SIE captured at entry). */
    kernel_ie = (sstatus & SSTATUS_SPIE) != 0;
}

uint64 timer_next_tick;
extern struct proc proc[NPROC];
extern int rt_throttle_active;
extern int rt_busy_ticks;

// Program the timer for an earlier deadline if needed.  Caller holds tickslock.
void timer_arm(uint64 deadline) {
    if (timer_armed == 0 || deadline < timer_armed) {
        w_stimecmp(deadline);
        timer_armed = deadline;
    }
}

int sleep_deadline_count;

/* B60: dense queue of sub-tick sleepers.  clockintr() used to scan all
 * NPROC=512 proc slots on every expired deadline (measured 155-404 us of
 * guest time per wakeup); the queue is O(sleepers) and typically holds the
 * 8 cyclictest threads.  sleep_pos[] == -1 means "not queued". */
int sleep_q[NPROC];
int sleep_qn;
int sleep_pos[NPROC];

static void sleepq_init(void) {
    for (int i = 0; i < NPROC; i++) sleep_pos[i] = -1;
}

void sleepq_add(struct proc *p) {
    int i = p->pslot;
    if (sleep_pos[i] >= 0) return;
    sleep_pos[i] = sleep_qn;
    sleep_q[sleep_qn++] = i;
}

static void sleepq_del_i(int k) {
    int i = sleep_q[k];
    sleep_pos[i] = -1;
    int last = sleep_q[--sleep_qn];
    if (k < sleep_qn) {
        sleep_q[k] = last;
        sleep_pos[last] = k;
    }
}

void sleepq_del(struct proc *p) {
    int i = p->pslot;
    if (sleep_pos[i] < 0) return;
    sleepq_del_i(sleep_pos[i]);
}

void clockintr() {
    uint64 now = r_time();
    int ticked = 0;
    int _tl = fastspin_enter(&tickslock);
    if (timer_next_tick == 0 || now >= timer_next_tick) {
        ticks++;
        timer_next_tick = now + 100000;
        struct proc *cur = myproc();
        if (cur && cur->state == RUNNING && cur->sched_policy != 0) {
            if (rt_busy_ticks < 1000) rt_busy_ticks++;
        } else {
            rt_busy_ticks = 0;
        }
        if (rt_busy_ticks >= 100) {
            rt_throttle_active = 1;
            rt_busy_ticks = 90; /* re-arm after 10 more RT ticks (100 ms) */
        } else {
            rt_throttle_active = 0;
        }
        ticked = 1;
        /* Per-process CPU accounting for times(2): the interrupted
         * privilege level selects user vs system time. */
        struct proc *cp = mycpu()->proc;
        if (cp && cp->state == RUNNING) {
            if (tick_from_kernel || (r_sstatus() & SSTATUS_SPP)) cp->stime++;
            else cp->utime++;
        }
    }
    uint64 next = timer_next_tick;
    for (int k = sleep_qn - 1; k >= 0; k--) {
        struct proc *pp = &proc[sleep_q[k]];
        if (pp->sleep_deadline == 0) { /* defensive */ sleepq_del_i(k); continue; }
        if (pp->sleep_deadline <= now) {
            /* Wake only the owner of the expired deadline (the old code did
             * wakeup(&ticks), rousing every clock_nanosleep caller). */
            wakeup_direct(pp, &pp->sleep_deadline);
            sleepq_del_i(k);
        } else if (pp->sleep_deadline < next) {
            next = pp->sleep_deadline;
        }
    }
    /* Program the next deadline before wakeup()/check_alarms()/proc locks:
     * those can take ~1 ms in TCG and used to postpone an earlier deadline. */
    w_stimecmp(next);
    timer_armed = next;
    if (ticked)
        wakeup(&ticks);
    if (ticked)
        poll_notify();
    fastspin_exit(&tickslock, _tl);

    if (ticked)
        check_alarms();
}

// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.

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
        case VIRTIO0_IRQ:  // 1
            virtio_counter++;
            break;
        case UART0_IRQ:  // 10
            uart_counter++;
            break;
    }
    release(&interrupt);
    return;
}

int devintr() {
    uint64 scause = r_scause();

    if (scause == 0x8000000000000009L) {
        // this is a supervisor external interrupt, via PLIC.

        // irq indicates which device interrupted.
        int irq = plic_claim();

        if (irq == UART0_IRQ) {
            counter(irq);
            // Optional: minimal debug once
            static int dbg_uart_irq_once = 0;
            if (!dbg_uart_irq_once) {
                printf("[IRQ] UART0_IRQ received\n");
                dbg_uart_irq_once = 1;
            }
            uartintr();
        } else if (irq == VIRTIO0_IRQ) {
            counter(irq);
            virtio_disk_intr();
        } else if (irq) {
            printf("unexpected interrupt irq=%d\n", irq);
        }

        // the PLIC allows each device to raise at most one
        // interrupt at a time; tell the PLIC the device is
        // now allowed to interrupt again.
        if (irq) plic_complete(irq);

#ifdef VF2
        // Extra debug: on no-irq case, peek pending bits to help locate source
        if (!irq) {
            uint32 pend_lo = *(uint32 *)(PLIC + 0x1000);
            uint32 pend_hi = *(uint32 *)(PLIC + 0x1004);
            printf("[PLIC] pending lo=0x%x hi=0x%x\n", pend_lo, pend_hi);
        }
#endif

        return 1;
    } else if (scause == 0x8000000000000005L) {
        // timer interrupt.
        clock_counter++;
        clockintr();
        need_resched = 1;
        return 2;
#ifdef VF2
    } else if (scause == 0x8000000000000001L) {
        // VF2: software interrupt (SSIP) — 在部分平台上用于投递定时事件
        // 将其等同处理为“时钟中断”，以驱动 ticks/sleep
        // 清除 SSIP pending 位
        w_sip(r_sip() & ~2UL);
        counter(CLOCK_IRQ);
        clockintr();
        return 2;
#endif
    } else {
        return 0;
    }
}
