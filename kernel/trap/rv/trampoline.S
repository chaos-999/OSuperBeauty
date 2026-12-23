        #
        # low-level code to handle traps from user space into
        # the kernel, and returns from kernel to user.
        #
        # the kernel maps the page holding this code
        # at the same virtual address (TRAMPOLINE)
        # in user and kernel space so that it continues
        # to work when it switches page tables.
        # kernel.ld causes this code to start at 
        # a page boundary.
        #

#include <platform.h>
#include "memlayout.h"

.section trampsec
.globl trampoline
.globl usertrap
trampoline:
.align 4
.globl uservec
uservec:    
	#
        # trap.c sets stvec to point here, so
        # traps from user space start here,
        # in supervisor mode, but with a
        # user page table.
        #

        # v2224: sscratch holds this thread's p->trapframe kernel address
        # (set by usertrapret).  Swap user a0 into sscratch so a0 becomes the
        # trapframe pointer; no per-thread TRAPFRAME PTE remap or TLB flush.
        csrrw a0, sscratch, a0

        # A60 fast syscall entry: read scause once.  t0 is saved first so it
        # can be used as scratch; only an ecall from U-mode (scause == 8)
        # takes the fast path.  Exceptions and interrupts fall through to
        # the full-save path below, which saves every user register.
        sd t0, 72(a0)
        csrr t0, scause
        addi t0, t0, -8
        bnez t0, uservec_full

        # Fast path: save user a0 (in sscratch) plus only the caller-saved
        # registers and sp.  Callee-saved s0-s11 are preserved by the C ABI
        # across usertrap_fast(); gp/tp are preserved by swtch().  The
        # fast C handler may materialize s0-s11/gp/tp into the trapframe
        # and jump to the slow paths if a signal or clone/fork/exec/sigreturn
        # is pending.
        csrr t0, sscratch
        sd t0, 112(a0)
        sd ra, 40(a0)
        sd sp, 48(a0)
        sd t1, 80(a0)
        sd t2, 88(a0)
        sd a1, 120(a0)
        sd a2, 128(a0)
        sd a3, 136(a0)
        sd a4, 144(a0)
        sd a5, 152(a0)
        sd a6, 160(a0)
        sd a7, 168(a0)
        sd t3, 256(a0)
        sd t4, 264(a0)
        sd t5, 272(a0)
        sd t6, 280(a0)

        # initialize kernel stack pointer, from p->trapframe->kernel_sp
        ld sp, 8(a0)

        # kernel_satp (unused in non-KPTI) caches usertrap_fast's address.
        # jalr leaves ra pointing at the next instruction (in this page) so
        # the C helper returns here with a0 = trapframe, a1 = next target.
        ld t0, 0(a0)
        jalr ra, t0, 0
        bnez a1, fast_slow

userret_fast:
        # Restore only the registers saved on the fast path.  s0-s11 still
        # hold the user values restored by usertrap_fast()'s epilogue, and
        # gp/tp were preserved by swtch().
        ld ra, 40(a0)
        ld sp, 48(a0)
        ld t0, 72(a0)
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld a1, 120(a0)
        ld a2, 128(a0)
        ld a3, 136(a0)
        ld a4, 144(a0)
        ld a5, 152(a0)
        ld a6, 160(a0)
        ld a7, 168(a0)
        ld t3, 256(a0)
        ld t4, 264(a0)
        ld t5, 272(a0)
        ld t6, 280(a0)

	# restore user a0
        ld a0, 112(a0)

        # return to user mode and user pc.
        # usertrap_fast()/usertrapret() set up sstatus and sepc.
        sret

fast_slow:
        # a1 is the kernel entry to jump to (old usertrap or the signal
        # finish helper); a0 is the trapframe.  Complete the trapframe by
        # materializing the registers not saved on the fast path.  At this
        # point they still hold the user's values (C ABI + swtch preserve
        # them).
        sd gp, 56(a0)
        sd tp, 64(a0)
        sd s0, 96(a0)
        sd s1, 104(a0)
        sd s2, 176(a0)
        sd s3, 184(a0)
        sd s4, 192(a0)
        sd s5, 200(a0)
        sd s6, 208(a0)
        sd s7, 216(a0)
        sd s8, 224(a0)
        sd s9, 232(a0)
        sd s10, 240(a0)
        sd s11, 248(a0)
        # Call the target (usertrap never returns; usertrap_fast_finish
        # delivers the pending signal and returns next == 0 with a0 = tf).
        jalr ra, a1, 0
        j userret_fast

uservec_full:
        # Exceptions and device interrupts: save all user registers as before.
        # t0 was already saved at 72(a0) by the scause check above.
        csrr t0, sscratch
        sd t0, 112(a0)
        sd ra, 40(a0)
        sd sp, 48(a0)
        sd gp, 56(a0)
        sd tp, 64(a0)
        sd t1, 80(a0)
        sd t2, 88(a0)
        sd s0, 96(a0)
        sd s1, 104(a0)
        sd a1, 120(a0)
        sd a2, 128(a0)
        sd a3, 136(a0)
        sd a4, 144(a0)
        sd a5, 152(a0)
        sd a6, 160(a0)
        sd a7, 168(a0)
        sd s2, 176(a0)
        sd s3, 184(a0)
        sd s4, 192(a0)
        sd s5, 200(a0)
        sd s6, 208(a0)
        sd s7, 216(a0)
        sd s8, 224(a0)
        sd s9, 232(a0)
        sd s10, 240(a0)
        sd s11, 248(a0)
        sd t3, 256(a0)
        sd t4, 264(a0)
        sd t5, 272(a0)
        sd t6, 280(a0)

        # initialize kernel stack pointer, from p->trapframe->kernel_sp
        ld sp, 8(a0)

        # load the address of usertrap(), from p->trapframe->kernel_trap
        ld t0, 16(a0)
        jr t0

.globl userret
userret:
        # v21.14 non-KPTI: called by usertrapret() in trap.c to return from
        # kernel to user.  Full restore path used for exceptions, interrupts,
        # forkret, and slow/materialized syscall returns.
        #
        # v2259: usertrapret passes the trapframe in a0; no sscratch CSR.
        # restore all but a0 from TRAPFRAME
        ld ra, 40(a0)
        ld sp, 48(a0)
        ld gp, 56(a0)
        ld tp, 64(a0)
        ld t0, 72(a0)
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld s0, 96(a0)
        ld s1, 104(a0)
        ld a1, 120(a0)
        ld a2, 128(a0)
        ld a3, 136(a0)
        ld a4, 144(a0)
        ld a5, 152(a0)
        ld a6, 160(a0)
        ld a7, 168(a0)
        ld s2, 176(a0)
        ld s3, 184(a0)
        ld s4, 192(a0)
        ld s5, 200(a0)
        ld s6, 208(a0)
        ld s7, 216(a0)
        ld s8, 224(a0)
        ld s9, 232(a0)
        ld s10, 240(a0)
        ld s11, 248(a0)
        ld t3, 256(a0)
        ld t4, 264(a0)
        ld t5, 272(a0)
        ld t6, 280(a0)

	# restore user a0
        ld a0, 112(a0)
        
        # return to user mode and user pc.
        # usertrapret() set up sstatus and sepc.
        sret

.globl sig_userret
sig_userret:
        # a0 = kernel direct-map pointer to ucontext mcontext (m[0]=epc,
        # m[1..31] = ra,sp,gp,tp,t0,t1,t2,s0,s1,a0..a7,s2..s11,t3..t6).
        # Restore all user registers straight from the frame; sepc has been
        # set by the caller.  t0 is the walk base and is loaded last.
        mv t0, a0
        ld ra, 8(t0)
        ld sp, 16(t0)
        ld gp, 24(t0)
        ld tp, 32(t0)
        ld t1, 48(t0)
        ld t2, 56(t0)
        ld s0, 64(t0)
        ld s1, 72(t0)
        ld a0, 80(t0)
        ld a1, 88(t0)
        ld a2, 96(t0)
        ld a3, 104(t0)
        ld a4, 112(t0)
        ld a5, 120(t0)
        ld a6, 128(t0)
        ld a7, 136(t0)
        ld s2, 144(t0)
        ld s3, 152(t0)
        ld s4, 160(t0)
        ld s5, 168(t0)
        ld s6, 176(t0)
        ld s7, 184(t0)
        ld s8, 192(t0)
        ld s9, 200(t0)
        ld s10, 208(t0)
        ld s11, 216(t0)
        ld t3, 224(t0)
        ld t4, 232(t0)
        ld t5, 240(t0)
        ld t6, 248(t0)
        ld t0, 40(t0)
        sret
