#include "asm.h"

.section tlbrentry
.globl handle_tlbr
.align 0x4
handle_tlbr:
	csrwr	$t0, LOONGARCH_CSR_TLBRSAVE
	csrwr	$t1, LOONGARCH_CSR_SAVE1
	csrrd	$t0, LOONGARCH_CSR_TLBRBADV
	la.local $t1, la_h_code_limit
	ld.d	$t1, $t1, 0
	beqz	$t1, tlbr_check_data
	la.local $t1, la_h_code_va
	ld.d	$t1, $t1, 0
	blt	$t0, $t1, tlbr_check_data
	la.local $t1, la_h_code_limit
	ld.d	$t1, $t1, 0
	bge	$t0, $t1, tlbr_check_data
	/* Huge code window: save t2/t3 only on this rare path.  v2321: code
	 * windows may be lazily populated; scan the sorted loaded rng[] list. */
	csrwr	$t2, LOONGARCH_CSR_SAVE2
	csrwr	$t3, LOONGARCH_CSR_SAVE3
	la.local $t1, la_h_code_rng
	la.local $t2, la_h_code_n
	ld.d	$t2, $t2, 0
tlbr_scan:
	beqz	$t2, tlbr_huge_miss
	ld.d	$t3, $t1, 0
	blt	$t0, $t3, tlbr_huge_miss
	ld.d	$t3, $t1, 8
	blt	$t0, $t3, tlbr_found
	addi.d	$t1, $t1, 16
	addi.d	$t2, $t2, -1
	b	tlbr_scan
tlbr_found:
	la.local $t3, la_h_code_rng
	sub.d	$t3, $t1, $t3
	srli.d	$t3, $t3, 4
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

tlbr_huge_miss:
	csrrd	$t3, LOONGARCH_CSR_SAVE3
	csrrd	$t2, LOONGARCH_CSR_SAVE2
	b	tlbr_check_data

tlbr_check_data:
	/* ---- per-process 128K heap window (PS=16, writable) ---- */
	la.local $t1, la_h_data_limit
	ld.d	$t1, $t1, 0
	beqz	$t1, tlbr_normal
	la.local $t1, la_h_data_va
	ld.d	$t1, $t1, 0
	blt	$t0, $t1, tlbr_normal
	la.local $t1, la_h_data_limit
	ld.d	$t1, $t1, 0
	bge	$t0, $t1, tlbr_normal
	csrwr	$t2, LOONGARCH_CSR_SAVE2
	csrwr	$t3, LOONGARCH_CSR_SAVE3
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
	li.d	$t2, 60
	mod.d	$t1, $t1, $t2
	addi.d	$t1, $t1, 4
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
	csrrd	$t3, LOONGARCH_CSR_SAVE3
	csrrd	$t2, LOONGARCH_CSR_SAVE2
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
	tlbfill

tlbr_restore:
	csrrd	$t0, LOONGARCH_CSR_TLBRSAVE
	csrrd	$t1, LOONGARCH_CSR_SAVE1
	ertn


/* QEMU-TCG aware LA TLB maintenance helpers.
 * QEMU helpers for invtlb all/asid/page call tlb_flush() globally; TLBWR
 * only invalidates the targeted entry (tlb_flush_range_by_mmuidx). */
	.section .text
	.align 2
	.globl la_tlb_update_pair
/* void la_tlb_update_pair(uint64 pair_base, uint64 pte0, uint64 pte1) */
la_tlb_update_pair:
	csrwr	$a0, LOONGARCH_CSR_TLBEHI
	tlbsrch
	csrrd	$t0, LOONGARCH_CSR_TLBIDX
	srli.d	$t1, $t0, 31
	bnez	$t1, la_tlb_up_new
	slli.d	$t0, $t0, 52
	srli.d	$t0, $t0, 52
	li.d	$t1, 0x0c000000
	or	$t0, $t0, $t1
	csrwr	$t0, LOONGARCH_CSR_TLBIDX
	csrwr	$a1, LOONGARCH_CSR_TLBELO0
	csrwr	$a2, LOONGARCH_CSR_TLBELO1
	tlbwr
	ret
la_tlb_up_new:
	li.d	$t0, 0x0c000000
	csrwr	$t0, LOONGARCH_CSR_TLBIDX
	csrwr	$a1, LOONGARCH_CSR_TLBELO0
	csrwr	$a2, LOONGARCH_CSR_TLBELO1
	tlbfill
	ret

	.align 2
	.globl la_tlb_inv_va
/* void la_tlb_inv_va(uint64 va) */
la_tlb_inv_va:
	srli.d	$a0, $a0, 13
	slli.d	$a0, $a0, 13
	csrwr	$a0, LOONGARCH_CSR_TLBEHI
	tlbsrch
	csrrd	$t0, LOONGARCH_CSR_TLBIDX
	srli.d	$t1, $t0, 31
	bnez	$t1, la_tlb_inv_done
	slli.d	$t0, $t0, 52
	srli.d	$t0, $t0, 52
	li.d	$t1, 0x80000000
	or	$t0, $t0, $t1
	csrwr	$t0, LOONGARCH_CSR_TLBIDX
	tlbwr
la_tlb_inv_done:
	ret

