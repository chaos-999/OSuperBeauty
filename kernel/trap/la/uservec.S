# code to switch between user and kernel space.

	# kernel.ld causes this to be aligned
        # to a page boundary.
        #
#include "asm.h"

.section u_eentry
.globl uservec
.align 4

uservec:    
        # trap.c sets eentry to point here, so
        # traps from user space start here,
        # in privilege0, but with a
        # user page table.
        #
        # CSR.SAVE0 points to where the process's p->trapframe is
        # mapped into user space, at TRAPFRAME.
        #
        
        # swap a0 and SAVE0 so that a0 is TRAPFRAME
        csrwr  $a0, LOONGARCH_CSR_SAVE0

        # A60 fast syscall entry: save t0 first (scratch), then check whether
        # this is a syscall exception (ECODE == 0xB, bits 21..16 of ESTAT).
        # Any other exception/interrupt takes the full-save path below.
        st.d   $t0, $a0, 88
        csrrd  $t0, LOONGARCH_CSR_ESTAT
        bstrpick.d $t0, $t0, 0x15, 0x10
        addi.w $t0, $t0, -11
        beqz   $t0, uservec_syscall_entry
        addi.w $t0, $t0, 10
        srli.w $t0, $t0, 2
        bnez   $t0, uservec_full
        // page fault ecode 1/2/3/4: lean handler
uservec_pf:
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        st.d   $t0, $a0, 24
        st.d   $ra, $a0, 0
        st.d   $sp, $a0, 16
        st.d   $a1, $a0, 32
        st.d   $a2, $a0, 40
        st.d   $a3, $a0, 48
        st.d   $a4, $a0, 56
        st.d   $a5, $a0, 64
        st.d   $a6, $a0, 72
        st.d   $a7, $a0, 80
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        st.d   $t4, $a0, 120
        st.d   $t5, $a0, 128
        st.d   $t6, $a0, 136
        st.d   $t7, $a0, 144
        st.d   $t8, $a0, 152
        st.d   $s0, $a0, 176
        move   $s0, $a0
        ld.d   $sp, $a0, 248
        ld.d   $t0, $a0, 336
        jirl   $ra, $t0, 0
        bnez   $a0, uservec_pf_slow
        move   $t1, $s0
        ld.d   $s0, $t1, 176
        move   $a0, $t1
        b      userret_fast
uservec_pf_slow:
        move   $t1, $s0
        ld.d   $s0, $t1, 176
        ld.d   $a1, $t1, 256
        move   $a0, $t1
        b      fast_slow
uservec_syscall_entry:
        # Direct asm fast path for getpid(172)/getppid(110)/gettid(178).
        li.w   $t0, 169
        blt    $a7, $t0, uservec_low_nr
        li.w   $t0, 179
        bge    $a7, $t0, uservec_syscall_fast
        li.w   $t0, 172
        beq    $a7, $t0, uservec_simple
        li.w   $t0, 173
        beq    $a7, $t0, uservec_simple
        li.w   $t0, 178
        beq    $a7, $t0, uservec_simple
        li.w   $t0, 169
        beq    $a7, $t0, uservec_gettimeofday_fast
        b      uservec_syscall_fast
uservec_gettimeofday_fast:
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        st.d   $t4, $a0, 120
        st.d   $t5, $a0, 128
        st.d   $t6, $a0, 136
        st.d   $t7, $a0, 144
        st.d   $t8, $a0, 152
        bnez   $a1, gtod_fallback_la
        move   $t1, $a0
        csrrd  $t2, LOONGARCH_CSR_SAVE0
        beqz   $t2, gtod_fallback_la
#ifdef LA2K1000
        srli.d $t0, $t2, 39
#else
        srli.d $t0, $t2, 46
#endif
        bnez   $t0, gtod_fallback_la
        andi   $t0, $t2, 0xfff
        li.w   $t3, 0xff1
        bgeu   $t0, $t3, gtod_fallback_la
        ld.d   $t3, $t1, 344
        ld.d   $t3, $t3, 0
        # level 3
        srli.d $t0, $t2, 39
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, gtod_fallback_la
        srli.d $t4, $t3, 61
        bnez   $t4, gtod_fallback_la
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        # level 2
        srli.d $t0, $t2, 30
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, gtod_fallback_la
        srli.d $t4, $t3, 61
        bnez   $t4, gtod_fallback_la
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        # level 1
        srli.d $t0, $t2, 21
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, gtod_fallback_la
        srli.d $t4, $t3, 61
        bnez   $t4, gtod_fallback_la
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        # level 0 leaf
        srli.d $t0, $t2, 12
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        li.w   $t4, 0x30d
        and    $t4, $t3, $t4
        li.w   $t5, 0x10d
        bne    $t4, $t5, gtod_fallback_la
        srli.d $t5, $t3, 12
        slli.d $t5, $t5, 12
        li.d   $t4, 0x9000000000000000
        or     $t5, $t5, $t4
        andi   $t0, $t2, 0xfff
        add.d  $t5, $t5, $t0
        rdtime.d $t0, $t3
        li.d   $t3, 100000000
        div.d  $t4, $t0, $t3
        mod.d  $t0, $t0, $t3
        li.d   $t3, 100
        div.d  $t0, $t0, $t3
        li.d   $t3, 1640995200
        add.d  $t4, $t4, $t3
        li.d   $t3, 1000000
        mul.d  $t6, $t4, $t3
        add.d  $t6, $t6, $t0
        ld.d   $t3, $t1, 352
        ld.d   $t2, $t3, 0
        bltu   $t2, $t6, gtod_ok_la
        addi.d $t6, $t2, 1
        li.d   $t2, 1000000
        div.d  $t4, $t6, $t2
        mod.d  $t0, $t6, $t2
gtod_ok_la:
        st.d   $t6, $t3, 0
        st.d   $t4, $t5, 0
        st.d   $t0, $t5, 8
        csrrd  $t2, 0x6
        addi.d $t2, $t2, 4
        csrwr  $t2, 0x6
        csrwr  $t1, LOONGARCH_CSR_SAVE0
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $t1, $t0, 96
        ld.d   $t2, $t0, 104
        ld.d   $t3, $t0, 112
        ld.d   $t4, $t0, 120
        ld.d   $t5, $t0, 128
        ld.d   $t6, $t0, 136
        ld.d   $t7, $t0, 144
        ld.d   $t8, $t0, 152
        ld.d   $t0, $t0, 88
        move   $a0, $zero
        ertn
gtod_fallback_la:
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        ld.d   $t3, $a0, 112
        ld.d   $t4, $a0, 120
        ld.d   $t5, $a0, 128
        ld.d   $t6, $a0, 136
        ld.d   $t7, $a0, 144
        ld.d   $t8, $a0, 152
        b      uservec_syscall_fast
uservec_low_nr:
        addi.w $t0, $a7, -62
        sltui  $t0, $t0, 3
        beqz   $t0, uservec_syscall_fast
        li.w   $t0, 1
        bne    $a2, $t0, uservec_syscall_fast
        li.w   $t0, 63
        beq    $a7, $t0, uservec_read_dev_fast
        li.w   $t0, 64
        beq    $a7, $t0, uservec_write_dev_fast
uservec_lseek_fast:
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        move   $t1, $a0
        bnez   $a2, lseek_fallback
        blt    $a1, $zero, lseek_fallback
        csrrd  $t0, LOONGARCH_CSR_SAVE0   # fd (old user a0)
        slli.w $t0, $t0, 0       # sign-extend int fd
        li.w   $t2, 256
        bgeu   $t0, $t2, lseek_fallback
        ld.d   $a0, $t1, 288     # cached_proc
        ld.d   $a0, $a0, 832     # p->ofile
        slli.d $t2, $t0, 3
        add.d  $a0, $a0, $t2
        ld.d   $a0, $a0, 0       # struct file *
        beqz   $a0, lseek_fallback
        ld.w   $t2, $a0, 0       # f_type
        li.w   $t0, 2            # FD_REG
        bne    $t2, $t0, lseek_fallback
        ld.bu  $t2, $a0, 29      # f_ext4_dir
        bnez   $t2, lseek_fallback
        ld.d   $t2, $a0, 72      # f_extfile
        beqz   $t2, lseek_fallback
        st.d   $a1, $t2, 24      # ef->fpos = offset
        st.d   $a1, $a0, 16      # f->f_pos = offset
        move   $a0, $a1          # return offset
lseek_finish:
        csrrd  $t0, 0x6
        addi.d $t0, $t0, 4
        csrwr  $t0, 0x6
        csrwr  $t1, LOONGARCH_CSR_SAVE0
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $t1, $t0, 96
        ld.d   $t2, $t0, 104
        ld.d   $t0, $t0, 88
        ertn
lseek_fallback:
        move   $a0, $t1
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        b      uservec_syscall_fast
uservec_read_dev_fast:
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        st.d   $t4, $a0, 120
        st.d   $t5, $a0, 128
        csrrd  $t1, LOONGARCH_CSR_SAVE0
        slli.w $t1, $t1, 0
        li.w   $t2, 256
        bgeu   $t1, $t2, la_rd_fail
        ld.d   $t0, $a0, 288
        ld.d   $t0, $t0, 832
        slli.d $t1, $t1, 3
        add.d  $t0, $t0, $t1
        ld.d   $t1, $t0, 0
        beqz   $t1, la_rd_fail
        ld.w   $t0, $t1, 0
        li.w   $t2, 8
        bne    $t0, $t2, la_rd_fail
        ld.w   $t0, $t1, 8
        andi   $t0, $t0, 1
        bnez   $t0, la_rd_fail
        move   $t2, $a1
#ifdef LA2K1000
        srli.d $t0, $t2, 39
#else
        srli.d $t0, $t2, 46
#endif
        bnez   $t0, la_rd_fail
        ld.d   $t3, $a0, 344
        ld.d   $t3, $t3, 0
        srli.d $t0, $t2, 39
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, la_rd_fail
        srli.d $t4, $t3, 61
        bnez   $t4, la_rd_fail
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        srli.d $t0, $t2, 30
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, la_rd_fail
        srli.d $t4, $t3, 61
        bnez   $t4, la_rd_fail
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        srli.d $t0, $t2, 21
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        andi   $t4, $t3, 0x3ff
        li.w   $t5, 1
        bne    $t4, $t5, la_rd_fail
        srli.d $t4, $t3, 61
        bnez   $t4, la_rd_fail
        srli.d $t3, $t3, 12
        slli.d $t3, $t3, 12
        li.d   $t4, 0x9000000000000000
        or     $t3, $t3, $t4
        srli.d $t0, $t2, 12
        andi   $t0, $t0, 0x1ff
        slli.d $t0, $t0, 3
        add.d  $t0, $t3, $t0
        ld.d   $t3, $t0, 0
        li.w   $t4, 0x30d
        and    $t4, $t3, $t4
        li.w   $t5, 0x10d
        bne    $t4, $t5, la_rd_fail
        srli.d $t5, $t3, 12
        slli.d $t5, $t5, 12
        li.d   $t4, 0x9000000000000000
        or     $t5, $t5, $t4
        andi   $t0, $t2, 0xfff
        add.d  $t5, $t5, $t0
        st.b   $zero, $t5, 0
        csrrd  $t0, 0x6
        addi.d $t0, $t0, 4
        csrwr  $t0, 0x6
        csrwr  $a0, LOONGARCH_CSR_SAVE0
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $t1, $t0, 96
        ld.d   $t2, $t0, 104
        ld.d   $t3, $t0, 112
        ld.d   $t4, $t0, 120
        ld.d   $t5, $t0, 128
        ld.d   $t0, $t0, 88
        li.w   $a0, 1
        ertn
la_rd_fail:
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        ld.d   $t3, $a0, 112
        ld.d   $t4, $a0, 120
        ld.d   $t5, $a0, 128
        b      uservec_syscall_fast
uservec_write_dev_fast:
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        csrrd  $t1, LOONGARCH_CSR_SAVE0
        slli.w $t1, $t1, 0
        li.w   $t2, 256
        bgeu   $t1, $t2, la_wr_fail
        ld.d   $t0, $a0, 288
        ld.d   $t0, $t0, 832
        slli.d $t1, $t1, 3
        add.d  $t0, $t0, $t1
        ld.d   $t1, $t0, 0
        beqz   $t1, la_wr_fail
        ld.w   $t0, $t1, 0
        li.w   $t2, 9
        bne    $t0, $t2, la_wr_fail
        ld.w   $t0, $t1, 8
        andi   $t0, $t0, 3
        beqz   $t0, la_wr_fail
        ld.bu  $t0, $t1, 85
        li.w   $t2, 110
        bne    $t0, $t2, la_wr_fail
        csrrd  $t0, 0x6
        addi.d $t0, $t0, 4
        csrwr  $t0, 0x6
        csrwr  $a0, LOONGARCH_CSR_SAVE0
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $t1, $t0, 96
        ld.d   $t2, $t0, 104
        ld.d   $t3, $t0, 112
        ld.d   $t0, $t0, 88
        li.w   $a0, 1
        ertn
la_wr_fail:
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        ld.d   $t3, $a0, 112
        b      uservec_syscall_fast

uservec_simple:
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        move   $t1, $a0
        ld.d   $a0, $t1, 288     # cached_proc
        ld.w   $t0, $a0, 68      # fast_flags
        bnez   $t0, simple_fallback
        li.w   $t0, 172
        beq    $a7, $t0, simple_getpid
        li.w   $t0, 173
        beq    $a7, $t0, simple_getppid
        ld.w   $a0, $a0, 244     # gettid -> tid
        b      simple_finish
simple_getpid:
        ld.w   $a0, $a0, 240     # tgid
        b      simple_finish
simple_getppid:
        ld.d   $t0, $a0, 312     # parent
        beqz   $t0, 1f
        ld.w   $a0, $t0, 236     # parent->pid
        b      simple_finish
1:      move   $a0, $zero
simple_finish:
        csrrd  $t0, 0x6
        addi.d $t0, $t0, 4
        csrwr  $t0, 0x6
        csrwr  $t1, LOONGARCH_CSR_SAVE0
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $t1, $t0, 96
        ld.d   $t2, $t0, 104
        ld.d   $t0, $t0, 88
        ertn
simple_fallback:
        move   $a0, $t1
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        b      uservec_syscall_fast

uservec_c_fallback:
        ld.d   $t0, $a0, 280
        jirl   $ra, $t0, 0
        bnez   $a1, fast_slow
        b      userret_fast

uservec_syscall_fast:
        # Save user a0 (held in SAVE0) and caller-saved registers.
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        st.d   $t0, $a0, 24
        st.d   $ra, $a0, 0
        st.d   $sp, $a0, 16
        st.d   $a1, $a0, 32
        st.d   $a2, $a0, 40
        st.d   $a3, $a0, 48
        st.d   $a4, $a0, 56
        st.d   $a5, $a0, 64
        st.d   $a6, $a0, 72
        st.d   $a7, $a0, 80
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        st.d   $t4, $a0, 120
        st.d   $t5, $a0, 128
        st.d   $t6, $a0, 136
        st.d   $t7, $a0, 144
        st.d   $t8, $a0, 152

        ld.d   $sp, $a0, 248

        # Fast pre-checks.
        ld.d   $t0, $a0, 288     # p
        ld.w   $t2, $t0, 68      # fast_flags
        bnez   $t2, uservec_c_fallback
        addi.w $t2, $a7, -220
        li.w   $t1, 2
        bltu   $t2, $t1, uservec_c_fallback
        li.w   $t1, 400
        bgeu   $a7, $t1, uservec_c_fallback
        li.w   $t1, 139
        beq    $a7, $t1, uservec_c_fallback

        csrrd  $t2, 0x6
        addi.d $t2, $t2, 4
        st.d   $t2, $a0, 264

        ld.d   $t1, $a0, 296
        slli.d $t2, $a7, 3
        add.d  $t1, $t1, $t2
        ld.d   $t1, $t1, 0
        beqz   $t1, uservec_c_fallback

        st.d   $s0, $a0, 176
        move   $s0, $a0
        ld.d   $t2, $a0, 312
        st.w   $zero, $t2, 0
        jirl   $ra, $t1, 0

        move   $t1, $s0          # tf (preserved by the C ABI)
        st.d   $a0, $t1, 24
        ld.d   $t0, $t1, 288     # p
        ld.w   $t2, $t0, 68      # fast_flags
        bnez   $t2, uservec_post_slow
        ld.d   $t2, $t1, 320     # &need_resched
        ld.w   $t2, $t2, 0
        bnez   $t2, uservec_post_slow

        ld.d   $s0, $t1, 176     # restore user s0
        ld.d   $t2, $t1, 304
        csrwr  $t2, 0xc
        li.w   $t2, 7
        csrwr  $t2, 0x1
        ld.d   $t2, $t1, 264
        csrwr  $t2, 0x6
        move   $a0, $t1
        b      userret_fast

uservec_post_slow:
        ld.d   $s0, $t1, 176     # restore user s0 before fast_slow saves it
        ld.d   $t2, $t1, 328
        move   $a0, $t1
        move   $a1, $t2
        b      fast_slow

userret_fast:
        # Restore only what the fast path saved.  fp/s0-s8 still hold the
        # user values restored by usertrap_fast()'s epilogue; tp/r21 were
        # preserved by swtch().
        ld.d   $t0, $a0, 24
        csrwr  $t0, LOONGARCH_CSR_SAVE0
        ld.d   $ra, $a0, 0
        ld.d   $sp, $a0, 16
        ld.d   $a1, $a0, 32
        ld.d   $a2, $a0, 40
        ld.d   $a3, $a0, 48
        ld.d   $a4, $a0, 56
        ld.d   $a5, $a0, 64
        ld.d   $a6, $a0, 72
        ld.d   $a7, $a0, 80
        ld.d   $t0, $a0, 88
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        ld.d   $t3, $a0, 112
        ld.d   $t4, $a0, 120
        ld.d   $t5, $a0, 128
        ld.d   $t6, $a0, 136
        ld.d   $t7, $a0, 144
        ld.d   $t8, $a0, 152

        # restore user a0, and save TRAPFRAME in SAVE0
        csrwr  $a0, LOONGARCH_CSR_SAVE0

        # return to user mode and user pc.
        # usertrap_fast()/usertrapret() set up prmd and era.
        ertn

fast_slow:
        # $a1 = kernel entry to jump to (old usertrap or finish helper),
        # $a0 = trapframe.  Complete the trapframe with the registers not
        # saved on the fast path; they still hold the user's values here.
        st.d   $tp, $a0, 8
        st.d   $r21, $a0, 160
        st.d   $fp, $a0, 168
        st.d   $s0, $a0, 176
        st.d   $s1, $a0, 184
        st.d   $s2, $a0, 192
        st.d   $s3, $a0, 200
        st.d   $s4, $a0, 208
        st.d   $s5, $a0, 216
        st.d   $s6, $a0, 224
        st.d   $s7, $a0, 232
        st.d   $s8, $a0, 240
        # Call target; usertrap never returns, usertrap_fast_finish returns
        # next == 0 with $a0 = trapframe so we continue in userret_fast.
        jirl   $ra, $a1, 0
        b      userret_fast

uservec_full:
        # Exceptions and device interrupts: save all user registers as before.
        # t0 was already saved at 88(a0) by the ECODE check above.
        csrrd  $t0, LOONGARCH_CSR_SAVE0
        st.d   $t0, $a0, 24
        st.d   $ra, $a0, 0
        st.d   $tp, $a0, 8
        st.d   $sp, $a0, 16
        st.d   $a1, $a0, 32
        st.d   $a2, $a0, 40
        st.d   $a3, $a0, 48
        st.d   $a4, $a0, 56
        st.d   $a5, $a0, 64
        st.d   $a6, $a0, 72
        st.d   $a7, $a0, 80
        st.d   $t1, $a0, 96
        st.d   $t2, $a0, 104
        st.d   $t3, $a0, 112
        st.d   $t4, $a0, 120
        st.d   $t5, $a0, 128
        st.d   $t6, $a0, 136
        st.d   $t7, $a0, 144
        st.d   $t8, $a0, 152
        st.d   $r21, $a0, 160
        st.d   $fp, $a0, 168
        st.d   $s0, $a0, 176
        st.d   $s1, $a0, 184
        st.d   $s2, $a0, 192
        st.d   $s3, $a0, 200
        st.d   $s4, $a0, 208
        st.d   $s5, $a0, 216
        st.d   $s6, $a0, 224
        st.d   $s7, $a0, 232
        st.d   $s8, $a0, 240

        # restore kernel stack pointer from p->trapframe->kernel_sp
        ld.d   $sp, $a0, 248

        # load the address of usertrap(), p->trapframe->kernel_trap
        ld.d   $t0, $a0, 256
        jr     $t0

.globl userret
userret:
        # userret(TRAPFRAME)
        # switch from kernel to user.
        # usertrapret() calls here.
        # a0: TRAPFRAME, in user page table.  Full restore path.

        # v21.15: PGDL already points at this process's user page table
        # (installed by the scheduler on context switch or by execve).

        # put the saved user a0 in SAVE0, so we can swap with TRAPFRAME at the end
        ld.d   $t0, $a0, 24
        csrwr  $t0, LOONGARCH_CSR_SAVE0

        # restore all but a0 from TRAPFRAME
        ld.d   $ra, $a0, 0
        ld.d   $tp, $a0, 8
        ld.d   $sp, $a0, 16
        ld.d   $a1, $a0, 32
        ld.d   $a2, $a0, 40
        ld.d   $a3, $a0, 48
        ld.d   $a4, $a0, 56
        ld.d   $a5, $a0, 64
        ld.d   $a6, $a0, 72
        ld.d   $a7, $a0, 80
        ld.d   $t0, $a0, 88
        ld.d   $t1, $a0, 96
        ld.d   $t2, $a0, 104
        ld.d   $t3, $a0, 112
        ld.d   $t4, $a0, 120
        ld.d   $t5, $a0, 128
        ld.d   $t6, $a0, 136
        ld.d   $t7, $a0, 144
        ld.d   $t8, $a0, 152
        ld.d   $r21, $a0, 160
        ld.d   $fp, $a0, 168
        ld.d   $s0, $a0, 176
        ld.d   $s1, $a0, 184
        ld.d   $s2, $a0, 192
        ld.d   $s3, $a0, 200
        ld.d   $s4, $a0, 208
        ld.d   $s5, $a0, 216
        ld.d   $s6, $a0, 224
        ld.d   $s7, $a0, 232
        ld.d   $s8, $a0, 240

        # restore user a0, and save TRAPFRAME in SAVE0
        csrwr  $a0, LOONGARCH_CSR_SAVE0

        # return to user mode and user pc.
        # usertrapret() set up prmd and era.
        ertn

.globl sig_userret
sig_userret:
        # a0 = kernel pointer to ucontext mcontext (m[0]=era, m[1]=r0=0,
        # m[2..32] = ra,tp,sp,a0..a7,t0..t8,r21,fp,s0..s8).
        # a1 = trapframe pointer to leave in CSR.SAVE0 for the next trap.
        # Restore every user register directly; era has been set by caller.
        # $t0 is the walk base and is loaded last; the csrwr also clobbers
        # a1 (old SAVE0) before a1 is reloaded from the frame.
        move   $t0, $a0
        csrwr  $a1, LOONGARCH_CSR_SAVE0
        ld.d   $ra, $t0, 16
        ld.d   $tp, $t0, 24
        ld.d   $sp, $t0, 32
        ld.d   $a0, $t0, 40
        ld.d   $a1, $t0, 48
        ld.d   $a2, $t0, 56
        ld.d   $a3, $t0, 64
        ld.d   $a4, $t0, 72
        ld.d   $a5, $t0, 80
        ld.d   $a6, $t0, 88
        ld.d   $a7, $t0, 96
        ld.d   $t1, $t0, 112
        ld.d   $t2, $t0, 120
        ld.d   $t3, $t0, 128
        ld.d   $t4, $t0, 136
        ld.d   $t5, $t0, 144
        ld.d   $t6, $t0, 152
        ld.d   $t7, $t0, 160
        ld.d   $t8, $t0, 168
        ld.d   $r21, $t0, 176
        ld.d   $fp, $t0, 184
        ld.d   $s0, $t0, 192
        ld.d   $s1, $t0, 200
        ld.d   $s2, $t0, 208
        ld.d   $s3, $t0, 216
        ld.d   $s4, $t0, 224
        ld.d   $s5, $t0, 232
        ld.d   $s6, $t0, 240
        ld.d   $s7, $t0, 248
        ld.d   $s8, $t0, 256
        ld.d   $t0, $t0, 104
        ertn
