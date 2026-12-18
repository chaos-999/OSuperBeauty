#include "asm.h"

.section tlbrentry
.globl handle_tlbr
.align 0x4
handle_tlbr:
	csrwr	$t0, LOONGARCH_CSR_TLBRSAVE
	csrwr	$t1, LOONGARCH_CSR_SAVE1
	csrwr	$t2, LOONGARCH_CSR_SAVE2
	csrwr	$t3, LOONGARCH_CSR_SAVE3
	csrrd	$t0, LOONGARCH_CSR_TLBRBADV
	la.local $t1, la_h_code_n
	ld.d	$t1, $t1, 0
	beqz	$t1, tlbr_check_data
	la.local $t1, la_h_code_va
	ld.d	$t1, $t1, 0
	blt	$t0, $t1, tlbr_check_data
	la.local $t2, la_h_code_span
	ld.d	$t2, $t2, 0
	add.d	$t2, $t1, $t2
	bge	$t0, $t2, tlbr_check_data
	la.local $t2, la_h_code_end
	ld.d	$t3, $t2, 0
	blt	$t0, $t3, tlbr_code0
	ld.d	$t3, $t2, 8
	blt	$t0, $t3, tlbr_code1
	li.d	$t3, 2
	b	tlbr_code_idx
tlbr_code0:
	li.d	$t3, 0
	b	tlbr_code_idx
tlbr_code1:
	li.d	$t3, 1
tlbr_code_idx:
	ori	$t0, $t3, 0x800
	slli.d	$t2, $t3, 3
	la.local $t1, la_h_code_elo0
	add.d	$t1, $t1, $t2
	ld.d	$t1, $t1, 0
	csrwr	$t1, LOONGARCH_CSR_TLBRELO0
	la.local $t1, la_h_code_elo1
	add.d	$t1, $t1, $t2
	ld.d	$t1, $t1, 0
	csrwr	$t1, LOONGARCH_CSR_TLBRELO1
	la.local $t1, la_h_code_ps
	add.d	$t1, $t1, $t2
	ld.d	$t1, $t1, 0
	csrrd	$t3, LOONGARCH_CSR_TLBREHI
	srli.d	$t3, $t3, 6
	slli.d	$t3, $t3, 6
	or	$t3, $t3, $t1
	csrwr	$t3, LOONGARCH_CSR_TLBREHI
	csrwr	$t0, LOONGARCH_CSR_TLBIDX
	tlbwr
	b	tlbr_huge_done

tlbr_check_data:
	/* ---- per-process 128K heap window (PS=16, writable) ---- */
	la.local $t1, la_h_data_va
	ld.d	$t1, $t1, 0
	beqz	$t1, tlbr_normal
	blt	$t0, $t1, tlbr_normal
	li.d	$t2, 0x20000
	add.d	$t2, $t1, $t2
	bge	$t0, $t2, tlbr_normal
	la.local $t2, la_h_data_elo
	ld.d	$t2, $t2, 0
	li.d	$t3, 0x10000
	add.d	$t3, $t2, $t3
	csrwr	$t2, LOONGARCH_CSR_TLBRELO0
	csrwr	$t3, LOONGARCH_CSR_TLBRELO1
	csrrd	$t3, LOONGARCH_CSR_TLBREHI
	srli.d	$t3, $t3, 6
	slli.d	$t3, $t3, 6
	ori	$t3, $t3, 16
	csrwr	$t3, LOONGARCH_CSR_TLBREHI
	csrrd	$t1, LOONGARCH_CSR_ASID
	li.d	$t2, 61
	mod.d	$t1, $t1, $t2
	addi.d	$t1, $t1, 3
	ori	$t1, $t1, 0x800
	csrwr	$t1, LOONGARCH_CSR_TLBIDX
	tlbwr

tlbr_huge_done:
	/* Restore the reset PS for later normal refills. */
	csrrd	$t3, LOONGARCH_CSR_TLBREHI
	srli.d	$t3, $t3, 6
	slli.d	$t3, $t3, 6
	ori	$t3, $t3, 12
	csrwr	$t3, LOONGARCH_CSR_TLBREHI
	b	tlbr_restore

tlbr_normal:
	csrrd	$t0, LOONGARCH_CSR_PGD
	lddir	$t0, $t0, 3
	andi	$t1, $t0, 1
	beqz	$t1, tlbr_invalid
	addi.d  $t0, $t0, -1
	lddir	$t0, $t0, 2
	andi	$t1, $t0, 1
	beqz	$t1, tlbr_invalid
	addi.d  $t0, $t0, -1
	lddir   $t0, $t0, 1
	andi	$t1, $t0, 1
	beqz	$t1, tlbr_invalid
	addi.d  $t0, $t0, -1
	ldpte	$t0, 0
	ldpte	$t0, 1
	tlbfill
	b	tlbr_restore

tlbr_invalid:
	csrwr	$zero, LOONGARCH_CSR_TLBRELO0
	csrwr	$zero, LOONGARCH_CSR_TLBRELO1
	csrrd	$t3, LOONGARCH_CSR_TLBREHI
	srli.d	$t3, $t3, 6
	slli.d	$t3, $t3, 6
	ori	$t3, $t3, 12
	csrwr	$t3, LOONGARCH_CSR_TLBREHI
	tlbfill

tlbr_restore:
	csrrd	$t3, LOONGARCH_CSR_SAVE3
	csrrd	$t2, LOONGARCH_CSR_SAVE2
	csrrd	$t0, LOONGARCH_CSR_TLBRSAVE
	csrrd	$t1, LOONGARCH_CSR_SAVE1
	ertn
