#pragma once
/* B89 temporary profiling: rdtime() segment counters for the fstat and
 * open/close hot paths.  Off by default; the build passes -DB89_PROF=1. */
#include "types.h"
#include "platform.h"

#ifndef B89_PROF
#define B89_PROF 0
#endif

#if B89_PROF
extern uint64 b89p_acc[16];
extern int b89p_nf, b89p_no, b89p_nc;
void b89p_dump(const char *tag, int n);
static inline void b89p_add(int i, uint64 d) {
    if (i >= 0 && i < 16)
        b89p_acc[i] += d;
}
#else
#define b89p_add(i, d) ((void)0)
#endif
