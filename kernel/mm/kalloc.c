// Physical memory allocator, now using buddy allocator
// Provides compatibility interface for existing kernel code

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include <lock/lock.h>
#include <lock/fastlock.h>
#include "platform.h"
#include "defs.h"
#include "buddy.h"

#ifdef RISCV
#define RV_CBO_ZERO_T0 ".word 0x0042a00f\n\t"
static inline __attribute__((always_inline)) void page_zero(void *dst) {
    asm volatile(
        "mv t0, %0\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        "addi t0, t0, 64\n\t"
        RV_CBO_ZERO_T0
        :
        : "r"(dst)
        : "t0", "memory");
}
#else
static inline __attribute__((always_inline)) void page_zero(void *dst) {
    int _ie = intr_get();
    if (_ie) intr_off();
    char *d2 = (char *)dst + 2048;
    asm volatile(
        "addi.d $sp, $sp, -32\n\t"
        "xvst $xr0, $sp, 0\n\t"
        "xvxor.v $xr0, $xr0, $xr0\n\t"
        ::: "memory");
    asm volatile(
        "xvst $xr0, %0, 0\n\t"
        "xvst $xr0, %0, 32\n\t"
        "xvst $xr0, %0, 64\n\t"
        "xvst $xr0, %0, 96\n\t"
        "xvst $xr0, %0, 128\n\t"
        "xvst $xr0, %0, 160\n\t"
        "xvst $xr0, %0, 192\n\t"
        "xvst $xr0, %0, 224\n\t"
        "xvst $xr0, %0, 256\n\t"
        "xvst $xr0, %0, 288\n\t"
        "xvst $xr0, %0, 320\n\t"
        "xvst $xr0, %0, 352\n\t"
        "xvst $xr0, %0, 384\n\t"
        "xvst $xr0, %0, 416\n\t"
        "xvst $xr0, %0, 448\n\t"
        "xvst $xr0, %0, 480\n\t"
        "xvst $xr0, %0, 512\n\t"
        "xvst $xr0, %0, 544\n\t"
        "xvst $xr0, %0, 576\n\t"
        "xvst $xr0, %0, 608\n\t"
        "xvst $xr0, %0, 640\n\t"
        "xvst $xr0, %0, 672\n\t"
        "xvst $xr0, %0, 704\n\t"
        "xvst $xr0, %0, 736\n\t"
        "xvst $xr0, %0, 768\n\t"
        "xvst $xr0, %0, 800\n\t"
        "xvst $xr0, %0, 832\n\t"
        "xvst $xr0, %0, 864\n\t"
        "xvst $xr0, %0, 896\n\t"
        "xvst $xr0, %0, 928\n\t"
        "xvst $xr0, %0, 960\n\t"
        "xvst $xr0, %0, 992\n\t"
        "xvst $xr0, %0, 1024\n\t"
        "xvst $xr0, %0, 1056\n\t"
        "xvst $xr0, %0, 1088\n\t"
        "xvst $xr0, %0, 1120\n\t"
        "xvst $xr0, %0, 1152\n\t"
        "xvst $xr0, %0, 1184\n\t"
        "xvst $xr0, %0, 1216\n\t"
        "xvst $xr0, %0, 1248\n\t"
        "xvst $xr0, %0, 1280\n\t"
        "xvst $xr0, %0, 1312\n\t"
        "xvst $xr0, %0, 1344\n\t"
        "xvst $xr0, %0, 1376\n\t"
        "xvst $xr0, %0, 1408\n\t"
        "xvst $xr0, %0, 1440\n\t"
        "xvst $xr0, %0, 1472\n\t"
        "xvst $xr0, %0, 1504\n\t"
        "xvst $xr0, %0, 1536\n\t"
        "xvst $xr0, %0, 1568\n\t"
        "xvst $xr0, %0, 1600\n\t"
        "xvst $xr0, %0, 1632\n\t"
        "xvst $xr0, %0, 1664\n\t"
        "xvst $xr0, %0, 1696\n\t"
        "xvst $xr0, %0, 1728\n\t"
        "xvst $xr0, %0, 1760\n\t"
        "xvst $xr0, %0, 1792\n\t"
        "xvst $xr0, %0, 1824\n\t"
        "xvst $xr0, %0, 1856\n\t"
        "xvst $xr0, %0, 1888\n\t"
        "xvst $xr0, %0, 1920\n\t"
        "xvst $xr0, %0, 1952\n\t"
        "xvst $xr0, %0, 1984\n\t"
        "xvst $xr0, %0, 2016\n\t"
        "xvst $xr0, %1, 0\n\t"
        "xvst $xr0, %1, 32\n\t"
        "xvst $xr0, %1, 64\n\t"
        "xvst $xr0, %1, 96\n\t"
        "xvst $xr0, %1, 128\n\t"
        "xvst $xr0, %1, 160\n\t"
        "xvst $xr0, %1, 192\n\t"
        "xvst $xr0, %1, 224\n\t"
        "xvst $xr0, %1, 256\n\t"
        "xvst $xr0, %1, 288\n\t"
        "xvst $xr0, %1, 320\n\t"
        "xvst $xr0, %1, 352\n\t"
        "xvst $xr0, %1, 384\n\t"
        "xvst $xr0, %1, 416\n\t"
        "xvst $xr0, %1, 448\n\t"
        "xvst $xr0, %1, 480\n\t"
        "xvst $xr0, %1, 512\n\t"
        "xvst $xr0, %1, 544\n\t"
        "xvst $xr0, %1, 576\n\t"
        "xvst $xr0, %1, 608\n\t"
        "xvst $xr0, %1, 640\n\t"
        "xvst $xr0, %1, 672\n\t"
        "xvst $xr0, %1, 704\n\t"
        "xvst $xr0, %1, 736\n\t"
        "xvst $xr0, %1, 768\n\t"
        "xvst $xr0, %1, 800\n\t"
        "xvst $xr0, %1, 832\n\t"
        "xvst $xr0, %1, 864\n\t"
        "xvst $xr0, %1, 896\n\t"
        "xvst $xr0, %1, 928\n\t"
        "xvst $xr0, %1, 960\n\t"
        "xvst $xr0, %1, 992\n\t"
        "xvst $xr0, %1, 1024\n\t"
        "xvst $xr0, %1, 1056\n\t"
        "xvst $xr0, %1, 1088\n\t"
        "xvst $xr0, %1, 1120\n\t"
        "xvst $xr0, %1, 1152\n\t"
        "xvst $xr0, %1, 1184\n\t"
        "xvst $xr0, %1, 1216\n\t"
        "xvst $xr0, %1, 1248\n\t"
        "xvst $xr0, %1, 1280\n\t"
        "xvst $xr0, %1, 1312\n\t"
        "xvst $xr0, %1, 1344\n\t"
        "xvst $xr0, %1, 1376\n\t"
        "xvst $xr0, %1, 1408\n\t"
        "xvst $xr0, %1, 1440\n\t"
        "xvst $xr0, %1, 1472\n\t"
        "xvst $xr0, %1, 1504\n\t"
        "xvst $xr0, %1, 1536\n\t"
        "xvst $xr0, %1, 1568\n\t"
        "xvst $xr0, %1, 1600\n\t"
        "xvst $xr0, %1, 1632\n\t"
        "xvst $xr0, %1, 1664\n\t"
        "xvst $xr0, %1, 1696\n\t"
        "xvst $xr0, %1, 1728\n\t"
        "xvst $xr0, %1, 1760\n\t"
        "xvst $xr0, %1, 1792\n\t"
        "xvst $xr0, %1, 1824\n\t"
        "xvst $xr0, %1, 1856\n\t"
        "xvst $xr0, %1, 1888\n\t"
        "xvst $xr0, %1, 1920\n\t"
        "xvst $xr0, %1, 1952\n\t"
        "xvst $xr0, %1, 1984\n\t"
        "xvst $xr0, %1, 2016\n\t"
        :
        : "r"(dst), "r"(d2)
        : "memory");
    asm volatile(
        "xvld $xr0, $sp, 0\n\t"
        "addi.d $sp, $sp, 32\n\t"
        ::: "memory");
    if (_ie) intr_on();
}
static inline void page_zero_batch(void **out, int got) {
    int _ie = intr_get();
    if (_ie) intr_off();
    asm volatile(
        "addi.d $sp, $sp, -32\n\t"
        "xvst $xr0, $sp, 0\n\t"
        "xvxor.v $xr0, $xr0, $xr0\n\t"
        ::: "memory");
    for (int i = 0; i < got; i++) {
        char *dst = (char *)out[i];
        char *d2 = dst + 2048;
        asm volatile(
            "xvst $xr0, %0, 0\n\t"
            "xvst $xr0, %0, 32\n\t"
            "xvst $xr0, %0, 64\n\t"
            "xvst $xr0, %0, 96\n\t"
            "xvst $xr0, %0, 128\n\t"
            "xvst $xr0, %0, 160\n\t"
            "xvst $xr0, %0, 192\n\t"
            "xvst $xr0, %0, 224\n\t"
            "xvst $xr0, %0, 256\n\t"
            "xvst $xr0, %0, 288\n\t"
            "xvst $xr0, %0, 320\n\t"
            "xvst $xr0, %0, 352\n\t"
            "xvst $xr0, %0, 384\n\t"
            "xvst $xr0, %0, 416\n\t"
            "xvst $xr0, %0, 448\n\t"
            "xvst $xr0, %0, 480\n\t"
            "xvst $xr0, %0, 512\n\t"
            "xvst $xr0, %0, 544\n\t"
            "xvst $xr0, %0, 576\n\t"
            "xvst $xr0, %0, 608\n\t"
            "xvst $xr0, %0, 640\n\t"
            "xvst $xr0, %0, 672\n\t"
            "xvst $xr0, %0, 704\n\t"
            "xvst $xr0, %0, 736\n\t"
            "xvst $xr0, %0, 768\n\t"
            "xvst $xr0, %0, 800\n\t"
            "xvst $xr0, %0, 832\n\t"
            "xvst $xr0, %0, 864\n\t"
            "xvst $xr0, %0, 896\n\t"
            "xvst $xr0, %0, 928\n\t"
            "xvst $xr0, %0, 960\n\t"
            "xvst $xr0, %0, 992\n\t"
            "xvst $xr0, %0, 1024\n\t"
            "xvst $xr0, %0, 1056\n\t"
            "xvst $xr0, %0, 1088\n\t"
            "xvst $xr0, %0, 1120\n\t"
            "xvst $xr0, %0, 1152\n\t"
            "xvst $xr0, %0, 1184\n\t"
            "xvst $xr0, %0, 1216\n\t"
            "xvst $xr0, %0, 1248\n\t"
            "xvst $xr0, %0, 1280\n\t"
            "xvst $xr0, %0, 1312\n\t"
            "xvst $xr0, %0, 1344\n\t"
            "xvst $xr0, %0, 1376\n\t"
            "xvst $xr0, %0, 1408\n\t"
            "xvst $xr0, %0, 1440\n\t"
            "xvst $xr0, %0, 1472\n\t"
            "xvst $xr0, %0, 1504\n\t"
            "xvst $xr0, %0, 1536\n\t"
            "xvst $xr0, %0, 1568\n\t"
            "xvst $xr0, %0, 1600\n\t"
            "xvst $xr0, %0, 1632\n\t"
            "xvst $xr0, %0, 1664\n\t"
            "xvst $xr0, %0, 1696\n\t"
            "xvst $xr0, %0, 1728\n\t"
            "xvst $xr0, %0, 1760\n\t"
            "xvst $xr0, %0, 1792\n\t"
            "xvst $xr0, %0, 1824\n\t"
            "xvst $xr0, %0, 1856\n\t"
            "xvst $xr0, %0, 1888\n\t"
            "xvst $xr0, %0, 1920\n\t"
            "xvst $xr0, %0, 1952\n\t"
            "xvst $xr0, %0, 1984\n\t"
            "xvst $xr0, %0, 2016\n\t"
            "xvst $xr0, %1, 0\n\t"
            "xvst $xr0, %1, 32\n\t"
            "xvst $xr0, %1, 64\n\t"
            "xvst $xr0, %1, 96\n\t"
            "xvst $xr0, %1, 128\n\t"
            "xvst $xr0, %1, 160\n\t"
            "xvst $xr0, %1, 192\n\t"
            "xvst $xr0, %1, 224\n\t"
            "xvst $xr0, %1, 256\n\t"
            "xvst $xr0, %1, 288\n\t"
            "xvst $xr0, %1, 320\n\t"
            "xvst $xr0, %1, 352\n\t"
            "xvst $xr0, %1, 384\n\t"
            "xvst $xr0, %1, 416\n\t"
            "xvst $xr0, %1, 448\n\t"
            "xvst $xr0, %1, 480\n\t"
            "xvst $xr0, %1, 512\n\t"
            "xvst $xr0, %1, 544\n\t"
            "xvst $xr0, %1, 576\n\t"
            "xvst $xr0, %1, 608\n\t"
            "xvst $xr0, %1, 640\n\t"
            "xvst $xr0, %1, 672\n\t"
            "xvst $xr0, %1, 704\n\t"
            "xvst $xr0, %1, 736\n\t"
            "xvst $xr0, %1, 768\n\t"
            "xvst $xr0, %1, 800\n\t"
            "xvst $xr0, %1, 832\n\t"
            "xvst $xr0, %1, 864\n\t"
            "xvst $xr0, %1, 896\n\t"
            "xvst $xr0, %1, 928\n\t"
            "xvst $xr0, %1, 960\n\t"
            "xvst $xr0, %1, 992\n\t"
            "xvst $xr0, %1, 1024\n\t"
            "xvst $xr0, %1, 1056\n\t"
            "xvst $xr0, %1, 1088\n\t"
            "xvst $xr0, %1, 1120\n\t"
            "xvst $xr0, %1, 1152\n\t"
            "xvst $xr0, %1, 1184\n\t"
            "xvst $xr0, %1, 1216\n\t"
            "xvst $xr0, %1, 1248\n\t"
            "xvst $xr0, %1, 1280\n\t"
            "xvst $xr0, %1, 1312\n\t"
            "xvst $xr0, %1, 1344\n\t"
            "xvst $xr0, %1, 1376\n\t"
            "xvst $xr0, %1, 1408\n\t"
            "xvst $xr0, %1, 1440\n\t"
            "xvst $xr0, %1, 1472\n\t"
            "xvst $xr0, %1, 1504\n\t"
            "xvst $xr0, %1, 1536\n\t"
            "xvst $xr0, %1, 1568\n\t"
            "xvst $xr0, %1, 1600\n\t"
            "xvst $xr0, %1, 1632\n\t"
            "xvst $xr0, %1, 1664\n\t"
            "xvst $xr0, %1, 1696\n\t"
            "xvst $xr0, %1, 1728\n\t"
            "xvst $xr0, %1, 1760\n\t"
            "xvst $xr0, %1, 1792\n\t"
            "xvst $xr0, %1, 1824\n\t"
            "xvst $xr0, %1, 1856\n\t"
            "xvst $xr0, %1, 1888\n\t"
            "xvst $xr0, %1, 1920\n\t"
            "xvst $xr0, %1, 1952\n\t"
            "xvst $xr0, %1, 1984\n\t"
            "xvst $xr0, %1, 2016\n\t"
            :
            : "r"(dst), "r"(d2)
            : "memory");
    }
    asm volatile(
        "xvld $xr0, $sp, 0\n\t"
        "addi.d $sp, $sp, 32\n\t"
        ::: "memory");
    if (_ie) intr_on();
}
#endif

/* COW page references: one entry per physical page (1G / 4K max). */
#define MAX_PHYS_PAGES (1UL << 20)
static unsigned short page_ref[MAX_PHYS_PAGES];
static struct spinlock page_ref_lock;

static inline uint64 pref_idx(uint64 pa) {
#ifdef LOONGARCH
    pa &= PAMASK;
#endif
    return (pa >> PGSHIFT) & (MAX_PHYS_PAGES - 1);
}

/*
 * icount: a buddy_alloc/buddy_free of an order-0 page walks the 18-level
 * buddy tree twice (~300 guest instructions per page).  Page faults,
 * munmap/brk teardown, small kmalloc buffers and page-table allocation
 * cycle the same order-0 pages constantly, so keep a small LIFO cache of
 * freed order-0 pages in front of the buddy allocator.  The bitmap marks
 * pages allocated through the order-0 paths (kalloc/kalloc_nz/kmalloc<=4K
 * and kalloc_batch) so kfree(kfree_phys_many) knows a pointer is a single
 * page; unmarked pointers (multi-page kmalloc blocks, LA 128K data blocks)
 * still go straight to buddy_kfree.
 */
/* a97: 8192-page (32 MiB) LIFO order-0 page cache.  The previous 512-page
 * cap spilled >95% of a 10k-page mallocng free burst to buddy_free_leaf_many;
 * retaining the burst lets the next allocation pop directly from the cache. */
#define PCACHE_SIZE 8192
static void *pcache[PCACHE_SIZE];
static int pcache_n;
static struct spinlock pcache_lock;
static uint64 pcache_bits[MAX_PHYS_PAGES / 64];

static inline void pcache_mark_locked(void *p) {
    uint64 i = pref_idx((uint64)p);
    pcache_bits[i >> 6] |= 1ULL << (i & 63);
}
static void *pcache_pop(void) {
    void *r = 0;
    int _sl1 = fastspin_enter(&pcache_lock);
    if (pcache_n > 0) {
        r = pcache[--pcache_n];
        pcache_mark_locked(r);
    }
    fastspin_exit(&pcache_lock, _sl1);
    return r;
}
static void pcache_mark(void *p) {
    int _sl2 = fastspin_enter(&pcache_lock);
    pcache_mark_locked(p);
    fastspin_exit(&pcache_lock, _sl2);
}
/* Returns 2 when pa is an order-0 page that did not fit in the cache (it
 * may be freed directly as a leaf), 1 when cached, 0 for a multi-page block
 * that must go through the root-descending buddy_kfree(). */
static int pcache_push(void *pa) {
    int st = 0;
    int _sl3 = fastspin_enter(&pcache_lock);
    uint64 i = pref_idx((uint64)pa);
    uint64 bit = 1ULL << (i & 63);
    if (pcache_bits[i >> 6] & bit) {
        pcache_bits[i >> 6] &= ~bit;
        if (pcache_n < PCACHE_SIZE) {
            pcache[pcache_n++] = pa;
            st = 1;
        } else {
            st = 2;
        }
    }
    fastspin_exit(&pcache_lock, _sl3);
    return st;
}
int page_ref_get(uint64 pa) {
    int _sl4 = fastspin_enter(&page_ref_lock);
    int v = page_ref[pref_idx(pa)];
    fastspin_exit(&page_ref_lock, _sl4);
    return v;
}
void page_ref_inc(uint64 pa) {
    if (is_zero_page(pa)) return;
    int _sl5 = fastspin_enter(&page_ref_lock);
    page_ref[pref_idx(pa)]++;
    fastspin_exit(&page_ref_lock, _sl5);
}
void page_ref_inc_many(uint64 *pas, int n) {
    if (n <= 0) return;
    int _sl6 = fastspin_enter(&page_ref_lock);
    for (int i = 0; i < n; i++) {
        uint64 pa = pas[i];
        if (!is_zero_page(pa)) page_ref[pref_idx(pa)]++;
    }
    fastspin_exit(&page_ref_lock, _sl6);
}
#ifdef LOONGARCH
void page_ref_set_block(void *base, int npages) {
    uint64 pa = (uint64)base;
    int _sl7 = fastspin_enter(&page_ref_lock);
    for (int i = 0; i < npages; i++) {
        page_ref[pref_idx(pa + (uint64)i * PGSIZE)] = 0x4000;
    }
    fastspin_exit(&page_ref_lock, _sl7);
}
void page_ref_clear_block(void *base, int npages) {
    uint64 pa = (uint64)base;
    int _sl8 = fastspin_enter(&page_ref_lock);
    for (int i = 0; i < npages; i++) {
        page_ref[pref_idx(pa + (uint64)i * PGSIZE)] = 0;
    }
    fastspin_exit(&page_ref_lock, _sl8);
}
#endif
void page_ref_pin_file(uint64 pa) {
    int _sl = fastspin_enter(&page_ref_lock);
    page_ref[pref_idx(pa)] = 0x4000;
    fastspin_exit(&page_ref_lock, _sl);
}
int page_ref_dec(uint64 pa) {
    /* The shared zero page is never released; report it as still referenced. */
    if (is_zero_page(pa)) return 1;
    int _sl9 = fastspin_enter(&page_ref_lock);
    int v = --page_ref[pref_idx(pa)];
    fastspin_exit(&page_ref_lock, _sl9);
    return v;
}

/*
 * v21.47: the shared read-only zero page.
 *
 * Linux backs a hole in a read-only tmpfs mapping with one global zero page
 * (empty_zero_page).  We allocated a private page per fault instead, so a
 * large read-only mapping of a zero-filled file (lmbench's lat_pagefault
 * maps the 645 MiB /var/tmp/XXX) ran the 1 GiB guest out of memory, kalloc()
 * failed, and the fault path delivered SIGSEGV -- the benchmark then
 * measured garbage (a *negative* "Pagefaults" number, scored 0.0).
 *
 * The page is mapped read-only, so nothing can write into it; every free
 * path goes through page_ref_dec() and the increment/decrement are both
 * ignored for this page, so no unmap can ever release it.
 */
uint64 zero_page_phys;

void zero_page_init(void) {
    void *z = kalloc();
    if (z == NULL) return;
    page_zero(z);
    zero_page_phys = PTE2PA(PA2PTE((uint64)z));
}

uint64 zero_page_pa(void) { return zero_page_phys; }

// Initialize memory allocator using buddy system
void kinit() {
    initlock(&page_ref_lock, "page_ref");
    initlock(&pcache_lock, "pcache");
    buddy_init();
    zero_page_init();
}

// Allocate one page of physical memory using buddy allocator
void *kalloc(void) {
    void *r = pcache_pop();
    if (r) {
        int _sl10 = fastspin_enter(&page_ref_lock);
        page_ref[pref_idx((uint64)r)] = 1;
        fastspin_exit(&page_ref_lock, _sl10);
        page_zero(r);
        return r;
    }
    /*
     * Refill the order-0 cache from one contiguous buddy block (up to 64
     * pages) instead of one root-to-leaf buddy_alloc() descent per page.
     * Single-page faults (lazy brk, sparse malloc) previously paid that
     * descent for every page; stashing the rest keeps future allocations on
     * the fast path.  Pages are handed out zeroed one at a time, as before.
     */
    void *blk[64];
    void *ovf[64];
    int novf = 0;
    int got = buddy_alloc_pages(64, blk);
    if (got <= 0) return 0;
    if (got > 1) {
        int _sl11 = fastspin_enter(&pcache_lock);
        for (int i = 1; i < got; i++) {
            if (pcache_n < PCACHE_SIZE) {
                pcache[pcache_n++] = blk[i];
            } else {
                /* Only possible if the cache was refilled concurrently while
                 * we held no lock: never leak these order-0 leaves, hand
                 * them back to the buddy allocator below. */
                ovf[novf++] = blk[i];
            }
        }
        pcache_mark_locked(blk[0]);
        fastspin_exit(&pcache_lock, _sl11);
    } else {
        pcache_mark(blk[0]);
    }
    if (novf) buddy_free_leaf_many(ovf, novf);
    int _sl12 = fastspin_enter(&page_ref_lock);
    page_ref[pref_idx((uint64)blk[0])] = 1;
    fastspin_exit(&page_ref_lock, _sl12);
    page_zero(blk[0]);
    return blk[0];
}

static __attribute__((noinline)) void kfree_slow(void *pa) {
    int st = pcache_push(pa);
    if (st == 2) buddy_free_leaf(pa);
    else if (st == 0) buddy_kfree(pa);
}

// Free memory using buddy allocator
void kfree(void *pa) {
    if (!pa) return;

    /*
     * Filling the page with junk catches dangling references, but it is a
     * 4 KiB memset on every single kfree() -- and kalloc() zeroes the page
     * again on reuse anyway.  Under emulation that memset is a measurable
     * part of munmap(), brk() shrink and exit() address-space teardown
     * (libcbench b_malloc_big1 frees 20008 pages in one brk shrink: 14 ms
     * of the 40 ms).  Off by default; turn it on when hunting a UAF.
     */
#ifndef KALLOC_DEBUG_JUNK
#define KALLOC_DEBUG_JUNK 0
#endif
#if KALLOC_DEBUG_JUNK
    memset(pa, 1, PGSIZE);
#endif
    int _sl = fastspin_enter(&pcache_lock);
    uint64 i = pref_idx((uint64)pa);
    uint64 bit = 1ULL << (i & 63);
    if (__builtin_expect((pcache_bits[i >> 6] & bit) != 0 &&
                         pcache_n < PCACHE_SIZE, 1)) {
        pcache_bits[i >> 6] &= ~bit;
        pcache[pcache_n++] = pa;
        fastspin_exit(&pcache_lock, _sl);
        return;
    }
    fastspin_exit(&pcache_lock, _sl);
    kfree_slow(pa);
}

/* v2208: drop page references for a batch of user pages and free those
 * whose refcount reached zero, taking page_ref_lock once and paying kfree
 * per page.  Called from uvmunmap() for contiguous unmaps (brk shrink,
 * munmap, process teardown) instead of locking per page. */
void kfree_phys_many(uint64 *pas, int n)
{
    if (n <= 0) return;
    /* a106: one pass holding page_ref + pcache locks together instead of
     * a freeps[] staging loop and a second pcache scan.  Both critical
     * sections are pure array work (no calls, no yield), interrupts are
     * already off via fastspin, and no other path nests these two locks,
     * so the combined section keeps the same single-hart protection. */
    void *tob[64];
    void *tslow[64];
    int ntb = 0, nts = 0;
    int _sl14 = fastspin_enter(&pcache_lock);
    int _sl13 = fastspin_enter(&page_ref_lock);
    for (int i = 0; i < n; i++) {
        uint64 pa = pas[i];
        if (is_zero_page(pa)) continue;
        int v = --page_ref[pref_idx(pa)];
        if (v != 0) continue;
        uint64 pv = pa;
#ifdef LOONGARCH
        pv |= DMWIN_MASK;
#endif
        void *p = (void *)pv;
        uint64 idx = pref_idx((uint64)p);
        uint64 bit = 1ULL << (idx & 63);
        if (pcache_bits[idx >> 6] & bit) {
            pcache_bits[idx >> 6] &= ~bit;
            if (pcache_n < PCACHE_SIZE) {
                pcache[pcache_n++] = p;
                continue;
            }
            tob[ntb++] = p;
        } else {
            tslow[nts++] = p;
        }
    }
    fastspin_exit(&page_ref_lock, _sl13);
    fastspin_exit(&pcache_lock, _sl14);
    if (ntb) buddy_free_leaf_many(tob, ntb);
    if (nts) buddy_kfree_many(tslow, nts);
}

// Allocate variable size memory
void *kmalloc(uint64 size) {
    if (size == 0) return 0;
    if (size <= PGSIZE) {
        void *r = pcache_pop();
        if (r) {
            memset(r, 0, PGSIZE);
            return r;
        }
        r = buddy_kalloc(PGSIZE);
        if (r) pcache_mark(r);
        return r;
    }
    return buddy_kalloc(size);
}
/* Non-zeroing block: only for callers that overwrite or never read it. */
void *kmalloc_nz(uint64 size) {
    if (size == 0) return 0;
    if (size <= PGSIZE) {
        void *r = pcache_pop();
        if (r) return r;
        r = buddy_kalloc_nz(PGSIZE);
        if (r) pcache_mark(r);
        return r;
    }
    return buddy_kalloc_nz(size);
}
/* v2225: batch of zeroed one-page blocks with one page_ref_lock. */
int kalloc_batch(int n, void **out)
{
    if (n <= 0) return 0;
    int got = 0;
    int _sl15 = fastspin_enter(&pcache_lock);
    while (got < n && pcache_n > 0) {
        void *r = pcache[--pcache_n];
        pcache_mark_locked(r);
        out[got++] = r;
    }
    fastspin_exit(&pcache_lock, _sl15);
    int popped = got;
    if (got < n) {
        int more = buddy_alloc_pages(n - got, out + got);
        if (more > 0) {
            int _sl16 = fastspin_enter(&pcache_lock);
            for (int i = 0; i < more; i++)
                pcache_mark_locked(out[got + i]);
            fastspin_exit(&pcache_lock, _sl16);
            got += more;
        }
    }
    if (got > 0) {
        int _sl17 = fastspin_enter(&page_ref_lock);
        for (int i = 0; i < got; i++)
            page_ref[pref_idx((uint64)out[i])] = 1;
        fastspin_exit(&page_ref_lock, _sl17);
#ifdef LOONGARCH
        page_zero_batch(out, got);
#else
        for (int i = 0; i < got; i++) page_zero(out[i]);
#endif
    }
    (void)popped;
    return got;
}

/* Non-zeroing page: for callers that overwrite it before any user access. */
void *kalloc_nz(void) {
    void *r = pcache_pop();
    if (r) {
        int _sl18 = fastspin_enter(&page_ref_lock);
        page_ref[pref_idx((uint64)r)] = 1;
        fastspin_exit(&page_ref_lock, _sl18);
        return r;
    }
    r = buddy_kalloc_nz(PGSIZE);
    if (r) {
        pcache_mark(r);
        int _sl19 = fastspin_enter(&page_ref_lock);
        page_ref[pref_idx((uint64)r)] = 1;
        fastspin_exit(&page_ref_lock, _sl19);
    }
    return r;
}

/* Fast path for single-page anonymous faults: pcache hit without the
 * refill/slow-path stack frame of kalloc().  Falls back to kalloc() on miss. */
void *kalloc_fault(void) {
    void *r = 0;
    int _sl = fastspin_enter(&pcache_lock);
    if (__builtin_expect(pcache_n > 0, 1)) {
        r = pcache[--pcache_n];
        pcache_mark_locked(r);
    }
    fastspin_exit(&pcache_lock, _sl);
    if (__builtin_expect(r == 0, 0))
        return kalloc();
    int _sl2 = fastspin_enter(&page_ref_lock);
    page_ref[pref_idx((uint64)r)] = 1;
    fastspin_exit(&page_ref_lock, _sl2);
    page_zero(r);
    return r;
}

// Allocate cleared memory
void *kcalloc(uint n, uint64 size) {
    if (n == 0 || size == 0) return 0;

    // Check for overflow
    if (size != 0 && n > ((uint64)-1) / size) {
        return 0;
    }

    uint64 total = n * size;
    void *ptr = buddy_kalloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}