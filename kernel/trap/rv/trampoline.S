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
        beqz t0, uservec_syscall_entry
        addi t0, t0, -5
        beqz t0, uservec_pf
        addi t0, t0, -2
        beqz t0, uservec_pf
        j uservec_full
uservec_pf:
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
        sd s0, 96(a0)
        mv s0, a0
        ld sp, 8(a0)
        ld t0, 336(a0)
        jalr ra, t0, 0
        bnez a0, uservec_pf_slow
        mv t1, s0
        ld s0, 96(t1)
        csrw sscratch, t1
        mv a0, t1
        j userret_fast
uservec_pf_slow:
        mv t1, s0
        ld s0, 96(t1)
        ld a1, 16(t1)
        mv a0, t1
        j fast_slow
uservec_syscall_entry:
        # Direct asm fast path for getpid(172)/getppid(110)/gettid(178).
        # Only t0/t1 are used (both saved here); if anything unusual is
        # pending (killed/ptraced/signal) fall back to the generic C fast
        # path so signal delivery and ptrace stops stay exact.
        li t0, 169
        bltu a7, t0, uservec_low_nr
        li t0, 179
        bgeu a7, t0, uservec_syscall_fast
        li t0, 172
        beq a7, t0, uservec_simple
        li t0, 173
        beq a7, t0, uservec_simple
        li t0, 178
        beq a7, t0, uservec_simple
        li t0, 169
        beq a7, t0, uservec_gettimeofday_fast
        j uservec_syscall_fast
uservec_gettimeofday_fast:
        # save user t1..t6 (t0 was saved by uservec entry); a0 is trapframe
        sd t1, 80(a0)
        sd t2, 88(a0)
        sd t3, 256(a0)
        sd t4, 264(a0)
        sd t5, 272(a0)
        sd t6, 280(a0)
        bnez a1, gtod_fallback          # non-NULL timezone -> C path
        mv t1, a0                       # t1 = trapframe
        csrr t2, sscratch               # user tv_addr (old user a0)
        beqz t2, gtod_fallback
        srli t0, t2, 38                 # >= MAXVA
        bnez t0, gtod_fallback
        slli t0, t2, 52
        srli t0, t0, 52
        li t3, 0xff0
        bgtu t0, t3, gtod_fallback      # struct timeval crosses page
        ld t3, 344(t1)                  # &p->pagetable
        ld t3, 0(t3)                    # root
        srli t0, t2, 30
        andi t0, t0, 0x1ff
        slli t0, t0, 3
        add t0, t3, t0
        ld t3, 0(t0)
        andi t0, t3, 0x3ff
        li t4, 1
        bne t0, t4, gtod_fallback
        srli t3, t3, 10
        slli t3, t3, 12
        srli t0, t2, 21
        andi t0, t0, 0x1ff
        slli t0, t0, 3
        add t0, t3, t0
        ld t3, 0(t0)
        andi t0, t3, 0x3ff
        li t4, 1
        bne t0, t4, gtod_fallback
        srli t3, t3, 10
        slli t3, t3, 12
        srli t0, t2, 12
        andi t0, t0, 0x1ff
        slli t0, t0, 3
        add t0, t3, t0
        ld t3, 0(t0)                    # leaf PTE
        li t4, 0x115                    # V|R|W|COW
        and t0, t3, t4
        li t4, 0x15                     # V|U|W, no COW
        bne t0, t4, gtod_fallback
        srli t5, t3, 10
        slli t5, t5, 12
        slli t0, t2, 52
        srli t0, t0, 52
        add t5, t5, t0                  # t5 = kernel alias of user tv
        rdtime t0
        li t3, 10000000
        divu t4, t0, t3                 # elapsed seconds
        remu t0, t0, t3
        li t3, 10
        divu t0, t0, t3                 # elapsed usec
        li t3, 1640995200
        add t4, t4, t3                  # unix sec
        li t3, 1000000
        mul t6, t4, t3
        add t6, t6, t0                  # total usec timestamp
        ld t3, 352(t1)                  # &gt_now_last
        ld t2, 0(t3)
        bltu t2, t6, gtod_ok
        addi t6, t2, 1
        li t2, 1000000
        divu t4, t6, t2
        remu t0, t6, t2
gtod_ok:
        sd t6, 0(t3)
        sd t4, 0(t5)
        sd t0, 8(t5)
        csrr t2, sepc
        addi t2, t2, 4
        csrw sepc, t2
        csrw sscratch, t1
        ld t0, 72(t1)
        ld t2, 88(t1)
        ld t3, 256(t1)
        ld t4, 264(t1)
        ld t5, 272(t1)
        ld t6, 280(t1)
        ld t1, 80(t1)
        li a0, 0
        sret
gtod_fallback:
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld t3, 256(a0)
        ld t4, 264(a0)
        ld t5, 272(a0)
        ld t6, 280(a0)
        j uservec_syscall_fast
uservec_low_nr:
        addi t0, a7, -62
        sltiu t0, t0, 3
        beqz t0, uservec_syscall_fast
        li t0, 1
        bne a2, t0, uservec_syscall_fast
        li t0, 63
        beq a7, t0, uservec_read_dev_fast
        li t0, 64
        beq a7, t0, uservec_write_dev_fast
uservec_lseek_fast:
        # lseek(fd, off, SEEK_SET) on an FD_REG file.  Arguments are still
        # live in a1/a2 (uservec has not saved them yet) and fd is in
        # sscratch; only scratch t0/t1/t2 are used (saved here).
        sd t1, 80(a0)
        sd t2, 88(a0)
        mv t1, a0
        bnez a2, lseek_fallback
        bltz a1, lseek_fallback
        csrr t0, sscratch       # fd (old user a0)
        sext.w t0, t0
        li t2, 256
        bgeu t0, t2, lseek_fallback
        ld a0, 288(t1)          # cached_proc
        ld a0, 840(a0)          # p->ofile
        slli t2, t0, 3
        add a0, a0, t2
        ld a0, 0(a0)            # struct file *
        beqz a0, lseek_fallback
        lw t2, 0(a0)            # f_type
        li t0, 2                # FD_REG
        bne t2, t0, lseek_fallback
        lbu t2, 29(a0)          # f_ext4_dir
        bnez t2, lseek_fallback
        ld t2, 72(a0)           # f_extfile
        beqz t2, lseek_fallback
        sd a1, 24(t2)           # ef->fpos = offset
        sd a1, 16(a0)           # f->f_pos = offset
        mv a0, a1               # return offset
lseek_finish:
        csrr t0, sepc
        addi t0, t0, 4
        csrw sepc, t0
        csrw sscratch, t1
        ld t2, 88(t1)
        ld t0, 72(t1)
        ld t1, 80(t1)
        sret
lseek_fallback:
        mv a0, t1
        ld t1, 80(a0)
        ld t2, 88(a0)
        j uservec_syscall_fast
uservec_read_dev_fast:
        sd t1, 80(a0)
        sd t2, 88(a0)
        sd t3, 256(a0)
        csrr t1, sscratch
        sext.w t1, t1
        li t2, 256
        bgeu t1, t2, rv_rd_fail
        ld t0, 288(a0)
        ld t0, 840(t0)
        slli t1, t1, 3
        add t0, t0, t1
        ld t1, 0(t0)
        beqz t1, rv_rd_fail
        lw t0, 0(t1)
        li t2, 8
        bne t0, t2, rv_rd_fail
        lw t0, 8(t1)
        andi t0, t0, 1
        bnez t0, rv_rd_fail
        srli t0, a1, 38
        bnez t0, rv_rd_fail
        ld t0, 344(a0)
        ld t0, 0(t0)
        srli t2, a1, 30
        andi t2, t2, 0x1ff
        slli t2, t2, 3
        add t2, t0, t2
        ld t2, 0(t2)
        andi t0, t2, 0x3ff
        li t3, 1
        bne t0, t3, rv_rd_fail
        srli t2, t2, 10
        slli t2, t2, 12
        srli t0, a1, 21
        andi t0, t0, 0x1ff
        slli t0, t0, 3
        add t0, t2, t0
        ld t2, 0(t0)
        andi t0, t2, 0x3ff
        li t3, 1
        bne t0, t3, rv_rd_fail
        srli t2, t2, 10
        slli t2, t2, 12
        srli t0, a1, 12
        andi t0, t0, 0x1ff
        slli t0, t0, 3
        add t0, t2, t0
        ld t2, 0(t0)
        li t3, 0x115
        and t0, t2, t3
        li t3, 0x15
        bne t0, t3, rv_rd_fail
        srli t2, t2, 10
        slli t2, t2, 12
        slli t0, a1, 52
        srli t0, t0, 52
        add t2, t2, t0
        sb zero, 0(t2)
        csrr t0, sepc
        addi t0, t0, 4
        csrw sepc, t0
        csrw sscratch, a0
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld t3, 256(a0)
        ld t0, 72(a0)
        li a0, 1
        sret
rv_rd_fail:
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld t3, 256(a0)
        j uservec_syscall_fast
uservec_write_dev_fast:
        sd t1, 80(a0)
        sd t2, 88(a0)
        sd t3, 256(a0)
        csrr t1, sscratch
        sext.w t1, t1
        li t2, 256
        bgeu t1, t2, rv_wr_fail
        ld t0, 288(a0)
        ld t0, 840(t0)
        slli t1, t1, 3
        add t0, t0, t1
        ld t1, 0(t0)
        beqz t1, rv_wr_fail
        lw t0, 0(t1)
        li t2, 9
        bne t0, t2, rv_wr_fail
        lw t0, 8(t1)
        andi t0, t0, 3
        beqz t0, rv_wr_fail
        lbu t0, 85(t1)
        li t2, 110
        bne t0, t2, rv_wr_fail
        csrr t0, sepc
        addi t0, t0, 4
        csrw sepc, t0
        csrw sscratch, a0
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld t3, 256(a0)
        ld t0, 72(a0)
        li a0, 1
        sret
rv_wr_fail:
        ld t1, 80(a0)
        ld t2, 88(a0)
        ld t3, 256(a0)
        j uservec_syscall_fast

uservec_simple:
        sd t1, 80(a0)
        sd t2, 88(a0)
        mv t1, a0
        ld a0, 288(t1)          # cached_proc
        lw t0, 68(a0)           # fast_flags
        bnez t0, simple_fallback
        la t2, initcode_start   # dummy
        li t0, 172
        beq a7, t0, simple_getpid
        li t0, 173
        beq a7, t0, simple_getppid
        lw a0, 244(a0)          # gettid -> tid
        j simple_finish
simple_getpid:
        lw a0, 240(a0)          # tgid
        j simple_finish
simple_getppid:
        ld t0, 312(a0)          # parent
        beqz t0, 1f
        lw a0, 236(t0)          # parent->pid
        j simple_finish
1:      li a0, 0
simple_finish:
        csrr t0, sepc
        addi t0, t0, 4
        csrw sepc, t0
        csrw sscratch, t1
        ld t2, 88(t1)
        ld t0, 72(t1)
        ld t1, 80(t1)
        sret
simple_fallback:
        mv a0, t1
        ld t1, 80(a0)
        ld t2, 88(a0)
        j uservec_syscall_fast

uservec_c_fallback:
        # Rare syscall (ptraced/clone/fork/sigreturn/killed/unknown):
        # hand the already-saved trapframe to the C fast handler.
        ld t0, 0(a0)
        jalr ra, t0, 0
        bnez a1, fast_slow
        j userret_fast

uservec_syscall_fast:
        # Save user a0 (still in sscratch) to the trapframe at 112(a0).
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

        ld sp, 8(a0)

        # Fast pre-checks (same conditions as usertrap_fast()).
        ld t0, 288(a0)          # p = tf->cached_proc
        lw t2, 68(t0)           # fast_flags
        bnez t2, uservec_c_fallback
        addi t2, a7, -220
        li t1, 2
        bltu t2, t1, uservec_c_fallback
        li t1, 400
        bgeu a7, t1, uservec_c_fallback
        li t1, 139
        beq a7, t1, uservec_c_fallback

        # Advance saved user pc before entering the handler.
        csrr t2, sepc
        addi t2, t2, 4
        sd t2, 24(a0)

        # Dispatch syscalls[n] directly.
        ld t1, 296(a0)
        slli t2, a7, 3
        add t1, t1, t2
        ld t1, 0(t1)
        beqz t1, uservec_c_fallback

        # Keep the trapframe pointer in the callee-saved s0 across the C
        # call; sscratch only holds it while returning to user mode.
        sd s0, 96(a0)
        mv s0, a0
        ld t2, 312(a0)
        sw zero, 0(t2)
        jalr ra, t1, 0

        mv t1, s0               # tf (preserved by the C ABI)
        sd a0, 112(t1)
        ld t0, 288(t1)          # p
        lw t2, 68(t0)           # fast_flags
        bnez t2, uservec_post_slow
        ld t2, 320(t1)
        lw t2, 0(t2)
        bnez t2, uservec_post_slow

        ld s0, 96(t1)           # restore user s0
        ld t2, 24(t1)
        csrw sepc, t2
        csrw sscratch, t1
        mv a0, t1
        j userret_fast

uservec_post_slow:
        # Materialize the full trapframe and run the rare post-syscall
        # checks (killed/need_resched/signal) in C.
        ld s0, 96(t1)           # restore user s0 before fast_slow saves it
        ld t2, 328(t1)
        mv a0, t1
        mv a1, t2
        j fast_slow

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
