extern int proc_active_next(int *cur);
#include <dev/pci/pci.h>

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "fs/vfs/file.h"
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

extern int devintr();

extern int rt_throttle_active;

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
#define LA_RT_CFS_SLICE 10000ULL   /* 400 us @100 MHz */
volatile uint64 la_rt_slice_begin;

int rt_throttle_compute(void) {
    return (ticks % 20) == 0 && (r_time() - la_rt_slice_begin) < LA_RT_CFS_SLICE;
}

/* v21.67: no one-shot timer on this tree; nothing to watch. */
void timer_check(void) {}

int trap_vec_kernel = 1;
void trap_kernelvec_arm(void) {
    if (!trap_vec_kernel) {
        w_csr_eentry((uint64)kernelvec);
        trap_vec_kernel = 1;
    }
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
    trap_vec_kernel = 1;
    w_csr_tlbrentry((uint64)handle_tlbr);
    w_csr_merrentry((uint64)handle_merr);
    intr_on();

#ifdef LA2K1000
    // 2K1000: 不修改 CRMD 寄存器的分页/齐位相关位，避免误置导致的 PPI/PG 切换问题
#endif
}

struct vma *findvma(struct proc *p, uint64 va) {
    p = proc_vma_owner(p);
    if (p->vma_min && (va < p->vma_min || (p->vma_max && va >= p->vma_max)))
        return 0;
    /* v2204: try the recently created/updated VMA slots first.  A fault or
     * copyout usually touches the newest mapping (a fresh thread stack or
     * mmap), and with thousands of live VMAs the linear scan below was
     * O(n) per page.  The fallback scan is unchanged, so a stale hint can
     * only cost one extra comparison. */
    int hi = p->vma_hint;
    if (hi >= 0 && hi < p->vma_n) {
        struct vma *h = &p->vmas[hi];
        if (h->valid == 1 && va >= h->addr && va < h->addr + h->length)
            return h;
    }
    hi = p->vma_hint2;
    if (hi >= 0 && hi < p->vma_n) {
        struct vma *h = &p->vmas[hi];
        if (h->valid == 1 && va >= h->addr && va < h->addr + h->length)
            return h;
    }
    for (int i = 0; i < p->vma_n; i++) {
        struct vma *vv = &p->vmas[i];
        if (vv->valid == 1 && va >= vv->addr && va < vv->addr + vv->length) {
            return vv;
        }
    }
    return 0;
}

int vmatrylazytouch(uint64 va) {
    struct proc *p = myproc();
    struct vma *v = findvma(p, va);
    if (v && (v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0)
        return 0;   /* PROT_NONE: genuine fault, never map it */
    if (v) v->mapped = 1;
    // printf("before judge vma\n");
    if (v == 0) {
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
        {
            pte_t *zpt = walk(p->pagetable, PGROUNDDOWN(va), 0);
            if (zpt && (*zpt & PTE_V) && is_zero_page(PTE2PA(*zpt))) {
                if (zero_page_break_writable(p->pagetable, PGROUNDDOWN(va)) != 0)
                    return 0;
                return 1;
            }
        }
#ifdef LOONGARCH
        {
            int hr = la_dblock_ensure(owner, PGROUNDDOWN(va));
            if (hr > 0) { la_mm_sync(p); return 1; }
            if (hr < 0) return 0;
        }
#endif
    #if defined(LOONGARCH) && defined(LA2K1000)
        int perm = PTE_P | PTE_PLV | PTE_W | PTE_MAT | PTE_D;
#else
        int perm = PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
#endif
        uint64 hv = PGROUNDDOWN(va);
        int hb = 1;
        if (hv == p->last_fault_va + PGSIZE &&
            hv + (uint64)16 * PGSIZE <= owner->sz)
            hb = 16;
        p->last_fault_va = hv + (uint64)(hb - 1) * PGSIZE;
        void *pa = kalloc();
        if (pa == NULL) return 0;
        int hmr = mappages_try(p->pagetable, hv, PGSIZE, (uint64)pa, perm);
        if (hmr != 0) {
            kfree(pa);
            return hmr == -2 ? 1 : 0;
        }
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
    /* v2291: single page-table walk per lazy fault (reuse leaf pointer). */
    uint64 va_aligned = PGROUNDDOWN(va);
    pte_t *pte = walk(p->pagetable, va_aligned, 1);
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
        for (uint64 za = w0; za < w1; za += PGSIZE) {
            pte_t *zt = walk(p->pagetable, za, 0);
            if (zt && (*zt & PTE_V)) continue;
            mappages_try(p->pagetable, za, PGSIZE, zero_page_pa(), zperm);
        }
        invtlb_va(va_aligned);
        return 1;
    }

    void *pa = kalloc();
    if (pa == NULL) return 0;

    // For file-backed mappings, read one page on demand
    if (v->f != NULL) {
        int read_bytes =
            get_fops()->readat(v->f, (uint64)pa, PGSIZE, v->offset + PGROUNDDOWN(va - v->addr));
        if (read_bytes < 0) {
            kfree(pa);
            return 0;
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

    /* v21.52: batch an anonymous sequential run (see the RV path). */
    if (v->f == NULL && (v->prot & PROT_WRITE)) {
        uint64 lim = v->addr + v->length;
        int batch = 1;
        if (va_aligned == p->last_fault_va + PGSIZE &&
            va_aligned + (uint64)16 * PGSIZE <= lim)
            batch = 16;
        if (va_aligned + (uint64)batch * PGSIZE > lim) batch = 1;
        p->last_fault_va = va_aligned + (uint64)(batch - 1) * PGSIZE;
        if (batch > 1) {
            if (*pte & PTE_V) {
                kfree(pa);
                return 1;
            }
            *pte = PA2PTE((uint64)pa) | perm | PTE_V;
            map_anon_batch(p->pagetable, va_aligned + PGSIZE, batch - 1, perm);
            return 1;
        }
    } else {
        p->last_fault_va = va_aligned;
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
                int got = get_fops()->readat(v->f, (uint64)np, PGSIZE,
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
                void *np = kalloc();
                if (np == NULL) break;
                int rel = (int)(a - w0);
                int n = got - rel;
                if (n < 0) n = 0;
                if (n > (int)PGSIZE) n = (int)PGSIZE;
                if (n > 0) memmove(np, scratch + rel, n);
                if (mappages_try(p->pagetable, a, PGSIZE, (uint64)np, perm) != 0)
                    kfree(np);
            }
            kfree(scratch);
        }
    }
    /* New PTE: no stale translation can exist; no invtlb needed. */
    return 1;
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

    // save user program counter.
    uint64 old_era = p->trapframe->era;
    p->trapframe->era = era_val;

#ifdef LA2K1000
    if (ecode_val == 0xb) {
#else
    if (ecode_val == 0xb) {
#endif
        // system call

        if (p->killed) exit(-1);

        // sepc points to the ecall instruction,
        // but we want to return to the next instruction.
        p->trapframe->era += 4;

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
        {
            uint64 ecode = ecode_val;
#ifdef LOONGARCH
            if (p->lamm && p->lamm->img && p->lamm->img->code_ok &&
                va >= p->lamm->img->code_va &&
                va < p->lamm->img->code_va + p->lamm->img->code_span) {
                la_code_disable(p);
                goto page_fault_done;
            }
#endif
            pte_t *cpte = walk(p->pagetable, PGROUNDDOWN(va), 0);
            la_was_present = (cpte && (*cpte & PTE_V));
            /*
             * A store into a mapping without PROT_WRITE is a real SIGSEGV
             * (Linux: mprotect02's child writes to a PROT_READ MAP_SHARED
             * file page).  The RISC-V handler has the same check for
             * scause 15; without it the write page fault was answered by
             * mapping the page read-only again and the child looped.
             */
            if (ecode == 0x2 || ecode == 0x4) {
                struct vma *pv = findvma(p, va);
                if (pv && !(pv->prot & PROT_WRITE)) {
                    p->sig_pending |= (1ULL << (SIGSEGV - 1));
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
        if (!vmatrylazytouch(va)) {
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
            goto page_fault_done;
        }
        /*
         * For a fresh PTE install the pair via TLBSRCH/TLBWR; QEMU's
         * invtlb helper otherwise flushes its entire host TLB.  Permission
         * updates/COW keep invtlb_va because QEMU's odd-page targeted flush
         * has a bug (& pagesize instead of | pagesize). */
        if (!la_was_present)
            la_tlb_reload_va(p->pagetable, va);
        else
            invtlb_va(va);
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
        }
    }

page_fault_done:
    if (p->killed) exit(-1);

    // give up the CPU if this is a timer interrupt.
    if (which_dev == 2) yield();

    if (p->sig_pending || p->sig_suspend_restore) sig_deliver(p);

    usertrapret(p);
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
volatile int prmd_dirty = 1;

//
// return to user space
//
void usertrapret(struct proc *p) {

    // we're about to switch the destination of traps from
    // kerneltrap() to usertrap(), so turn off interrupts until
    // we're back in user space, where usertrap() is correct.
    intr_off();

    // send syscalls, interrupts, and exceptions to uservec.S
    if (trap_vec_kernel) {
        w_csr_eentry((uint64)uservec);
        trap_vec_kernel = 0;
    }

    /* v2224: uservec/userret operate on p->trapframe via SAVE0. */

    // set up trapframe values that uservec will need when
    // the process next re-enters the kernel.  kernel_pgdl is unused since
    // v21.15 (uservec keeps the user table installed; DMW maps the kernel).
    /* v2217: kernel_sp/kernel_trap/kernel_hartid set at proc setup and dispatch. */

    // set up the registers that uservec.S's ertn will use
    // to get to user space.

    // v2290: after a trap from user mode the hardware already set PRMD to
    // PPLV=3/PIE=1; only a kernel trap (or the very first return) needs the
    // constant rewrite.
    if (prmd_dirty) {
        w_csr_prmd(PRMD_PPLV | PRMD_PIE);
        prmd_dirty = 0;
    }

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
    prmd_dirty = 1;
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
    acquire(&tickslock);
    ticks++;
    la_rt_slice_begin = r_time();
    rt_throttle_active = rt_throttle_compute();
    /* Per-process CPU accounting for times(2).  On this target PRMD_PPLV
     * is 3 when the interrupt came from user mode, 0 from the kernel. */
    struct proc *cp = mycpu()->proc;
    if (cp && cp->state == RUNNING) {
        if (tick_from_kernel || !(r_csr_prmd() & PRMD_PPLV)) cp->stime++;
        else cp->utime++;
    }
    if ((ticks % 10) == 0) {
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
    release(&tickslock);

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
            counter(CLOCK_IRQ);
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
