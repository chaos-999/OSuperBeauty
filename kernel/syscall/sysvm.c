/*
 * process_vm_readv(2) / process_vm_writev(2) -- asm-generic 270/271.
 *
 * Both calls copy between the caller's address space and another task's
 * address space.  The kernel is single-hart in the contest configuration and
 * the copy never sleeps, so the target task cannot run (and therefore cannot
 * exit) while its page table is in use; for extra safety a non-self target's
 * p->lock is held across the copy.
 *
 * Semantics implemented (matching Linux closely enough for
 * process_vm_readv01/02/03 and process_vm_writev01/02):
 *   - flags must be 0, otherwise EINVAL
 *   - iovcnt > UIO_MAXIOV(1024) or a total length overflow/EINVAL
 *   - len == 0 returns 0 without touching the arrays
 *   - -ESRCH for a pid with no live task, -EPERM when the uid/gid sets do
 *     not match and the caller is not root
 *   - partial copies: bytes copied so far are returned when a later page
 *     faults, otherwise -EFAULT
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "mem.h"
#include "errno.h"

#define PVM_IOV_MAX 1024
#define PVM_MAX_RW_COUNT 0x7ffff000ULL

struct pvm_iovec {
    uint64 iov_base;
    uint64 iov_len;
};

/* Return the target task, with p->lock held when it is not the caller. */
static struct proc *pvm_find_task(int pid, int *err) {
    extern struct proc proc[NPROC];
    struct proc *cur = myproc();

    if (pid <= 0) {
        *err = -ESRCH;
        return 0;
    }
    if (pid == cur->pid || pid == cur->tgid) {
        *err = 0;
        return cur;
    }
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
        acquire(&p->lock);
        if (p->state != UNUSED && (p->pid == pid || p->tgid == pid)) {
            if (p->pagetable == 0) {
                release(&p->lock);
                *err = -ESRCH;
                return 0;
            }
            *err = 0;
            return p;
        }
        release(&p->lock);
    }
    *err = -ESRCH;
    return 0;
}

/* Approximate Linux ptrace_may_access() with the credentials we model. */
static int pvm_may_access(struct proc *cur, struct proc *target) {
    if (cur == target || cur->euid == 0) return 0;
    if (cur->uid == target->uid && cur->euid == target->euid &&
        cur->suid == target->suid && cur->gid == target->gid &&
        cur->egid == target->egid && cur->sgid == target->sgid)
        return 0;
    return -EPERM;
}

static int pvm_import_iov(uint64 uaddr, uint64 cnt, struct pvm_iovec **out) {
    struct pvm_iovec *v;
    uint64 bytes, total = 0;
    int i;

    *out = 0;
    if (cnt == 0) return 0;
    if (cnt > PVM_IOV_MAX) return -EINVAL;
    bytes = cnt * (uint64)sizeof(struct pvm_iovec);
    v = (struct pvm_iovec *)kmalloc(bytes);
    if (!v) return -ENOMEM;
    if (copyin(myproc()->pagetable, (char *)v, uaddr, bytes) < 0) {
        kfree(v);
        return -EFAULT;
    }
    for (i = 0; i < (int)cnt; i++) {
        if (v[i].iov_len > PVM_MAX_RW_COUNT) {
            kfree(v);
            return -EINVAL;
        }
        /* Bad user ranges are EFAULT (Linux access_ok), while only an
         * over-large total iovec length is EINVAL. */
        if (v[i].iov_len &&
            (v[i].iov_base + v[i].iov_len < v[i].iov_base ||
             v[i].iov_base >= MAXVA ||
             v[i].iov_base + v[i].iov_len > MAXVA)) {
            kfree(v);
            return -EFAULT;
        }
        total += v[i].iov_len;
        if (total < v[i].iov_len || total > PVM_MAX_RW_COUNT) {
            kfree(v);
            return -EINVAL;
        }
    }
    *out = v;
    return 0;
}

/*
 * Demand-fault a page for an arbitrary task.  vmatrylazytouch() only works
 * for the current process; process_vm_readv's destination (and
 * process_vm_writev's source) are normally the caller, but the other side
 * can also be a lazily populated anonymous mapping (LA musl's mmap'ed
 * malloc chunks are a real example), and Linux faults those pages in.
 */
static int pvm_lazy_touch(struct proc *p, uint64 va) {
    struct proc *owner;
    struct vma *v = 0;
    uint64 a = PGROUNDDOWN(va);
    int perm, mr;
    void *pa;

    if (p == myproc()) return vmatrylazytouch(va);

    owner = proc_vma_owner(p);
    if (!owner) return 0;
    for (int i = 0; i < owner->vma_n; i++) {
        struct vma *vv = &owner->vmas[i];
        if (vv->valid && a >= vv->addr && a < vv->addr + vv->length) {
            v = vv;
            break;
        }
    }

    if (v) {
        if ((v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0) return 0;
        if (v->f != 0) return 0; /* file-backed remote pages are not needed */
#ifdef RISCV
        perm = PTE_U;
        if (v->prot & PROT_READ) perm |= PTE_R;
        if (v->prot & PROT_WRITE) perm |= PTE_W | PTE_R;
        if (v->prot & PROT_EXEC) perm |= PTE_X | PTE_R;
#else
        perm = PTE_U | PTE_MAT | PTE_P | PTE_D;
        if (!(v->prot & PROT_READ)) perm |= PTE_NR;
        if (v->prot & PROT_WRITE) perm |= PTE_W;
        if (!(v->prot & PROT_EXEC)) perm |= PTE_NX;
#endif
    } else {
        /* Defensive demand-zero page for a hole in the brk heap. */
        if (owner->heap_start == 0 || a < owner->heap_start || a >= owner->sz) return 0;
#ifdef RISCV
        perm = PTE_U | PTE_R | PTE_W;
#else
        perm = PTE_U | PTE_MAT | PTE_P | PTE_D | PTE_W;
#endif
    }

    pa = kalloc();
    if (!pa) return 0;
    mr = mappages_try(p->pagetable, a, PGSIZE, (uint64)pa, perm);
    if (mr != 0) {
        kfree(pa);
        if (mr == -2) {
            if (v) vma_note_mapped(v, a, PGSIZE);
            return 1;
        }
        return 0;
    }
    if (v) vma_note_mapped(v, a, PGSIZE);
    return 1;
}

/*
 * Copy len bytes from sp/sva to dp/dva.  The destination must be user
 * writable (COW pages are broken first); the source only needs to be mapped.
 * Returns 0, or -1 on the first faulting page.
 */
static int pvm_copy_to(struct proc *dp, uint64 dva, struct proc *sp, uint64 sva, uint64 len) {
    while (len > 0) {
        uint64 d0 = PGROUNDDOWN(dva);
        uint64 s0 = PGROUNDDOWN(sva);
        uint64 n = PGSIZE - (dva - d0);
        uint64 dpa, spa;
        pte_t *dpte;

        if (n > PGSIZE - (sva - s0)) n = PGSIZE - (sva - s0);
        if (n > len) n = len;

        dpte = walk(dp->pagetable, d0, 0);
        if (!dpte || (*dpte & PTE_V) == 0 || (*dpte & PTE_U) == 0) {
            if (pvm_lazy_touch(dp, d0))
                dpte = walk(dp->pagetable, d0, 0);
        }
        if (!dpte || (*dpte & PTE_V) == 0 || (*dpte & PTE_U) == 0) return -1;
        if (*dpte & PTE_COW) {
            if (cow_break(dp->pagetable, d0) < 0) return -1;
            dpte = walk(dp->pagetable, d0, 0);
            if (!dpte) return -1;
        }
        if ((*dpte & PTE_V) == 0 || (*dpte & PTE_U) == 0 || (*dpte & PTE_W) == 0)
            return -1;

        dpa = walkaddr(dp->pagetable, d0);
        if (dpa == 0 && pvm_lazy_touch(dp, d0)) dpa = walkaddr(dp->pagetable, d0);
        spa = walkaddr(sp->pagetable, s0);
        if (spa == 0 && pvm_lazy_touch(sp, s0)) spa = walkaddr(sp->pagetable, s0);
        if (dpa == 0 || spa == 0) return -1;

        memmove((char *)(dpa + (dva - d0)), (char *)(spa + (sva - s0)), n);
        len -= n;
        dva += n;
        sva += n;
    }
    return 0;
}

static uint64 pvm_process(int pid, uint64 lvec, uint64 liovcnt, uint64 rvec, uint64 riovcnt,
                          uint64 flags, int is_write) {
    struct proc *cur = myproc();
    struct proc *target;
    struct pvm_iovec *local = 0, *remote = 0;
    uint64 lrem = 0, rrem = 0, done = 0;
    int err, li = 0, ri = 0;

    if (flags != 0) return -EINVAL;

    target = pvm_find_task(pid, &err);
    if (!target) return err;
    if (target != cur) {
        err = pvm_may_access(cur, target);
        if (err < 0) {
            release(&target->lock);
            return err;
        }
    }

    err = pvm_import_iov(lvec, liovcnt, &local);
    if (err < 0) goto out;
    err = pvm_import_iov(rvec, riovcnt, &remote);
    if (err < 0) goto out;

    if (liovcnt == 0 || riovcnt == 0) {
        err = 0;
        goto out;
    }
    lrem = local[0].iov_len;
    rrem = remote[0].iov_len;

    for (;;) {
        uint64 sva, dva, n;
        int rc;

        while (li < (int)liovcnt && lrem == 0) {
            li++;
            if (li < (int)liovcnt) lrem = local[li].iov_len;
        }
        while (ri < (int)riovcnt && rrem == 0) {
            ri++;
            if (ri < (int)riovcnt) rrem = remote[ri].iov_len;
        }
        if (li >= (int)liovcnt || ri >= (int)riovcnt) break;

        n = lrem < rrem ? lrem : rrem;
        if (n == 0) break;

        if (is_write) {
            dva = remote[ri].iov_base + (remote[ri].iov_len - rrem);
            sva = local[li].iov_base + (local[li].iov_len - lrem);
            rc = pvm_copy_to(target, dva, cur, sva, n);
        } else {
            sva = remote[ri].iov_base + (remote[ri].iov_len - rrem);
            dva = local[li].iov_base + (local[li].iov_len - lrem);
            rc = pvm_copy_to(cur, dva, target, sva, n);
        }
        if (rc < 0) {
            err = done ? (int)done : -EFAULT;
            goto out;
        }
        done += n;
        lrem -= n;
        rrem -= n;
    }
    err = (int)done;

out:
    if (local) kfree(local);
    if (remote) kfree(remote);
    if (target && target != cur) release(&target->lock);
    return err;
}

uint64 sys_process_vm_readv(void) {
    int pid;
    uint64 lvec, liovcnt, rvec, riovcnt, flags;

    argint(0, &pid);
    argaddr(1, &lvec);
    argaddr(2, &liovcnt);
    argaddr(3, &rvec);
    argaddr(4, &riovcnt);
    argaddr(5, &flags);
    return pvm_process(pid, lvec, liovcnt, rvec, riovcnt, flags, 0);
}

uint64 sys_process_vm_writev(void) {
    int pid;
    uint64 lvec, liovcnt, rvec, riovcnt, flags;

    argint(0, &pid);
    argaddr(1, &lvec);
    argaddr(2, &liovcnt);
    argaddr(3, &rvec);
    argaddr(4, &riovcnt);
    argaddr(5, &flags);
    return pvm_process(pid, lvec, liovcnt, rvec, riovcnt, flags, 1);
}
