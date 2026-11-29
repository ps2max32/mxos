/* The sampling profiler's state (kperf.c, kperf.S; <mx/perf.h>): the words
   the level 2 handler reads and writes, by their offsets. The handler runs
   with Status.ERL = 1, where kuseg is unmapped and uncached: it reaches this
   at its address (the kernel's, virtual = physical), and the ring at its
   physical one; kperf.c through the uncached alias only. */
#ifndef KPERF_H
#define KPERF_H

#define KP_WR 0      /* the next record's physical address */
#define KP_END 4     /* the ring's physical end */
#define KP_ASID 8    /* the profiled process's ASID, 0: all */
#define KP_FLAGS 12  /* MX_PERF_* */
#define KP_LOAD0 16  /* PCR0 after a sample: 0x80000000 - period0 + mask / 2 */
#define KP_LOAD1 20
#define KP_MASK 24   /* the jitter's mask, 0: none */
#define KP_LFSR 28
#define KP_DROP0 32  /* the ring full, by counter */
#define KP_DROP1 36
#define KP_OTHER 40  /* samples of other processes, not kept */
#define KP_SAVE 64   /* t0-t3, 128 bits each */
#define KP_SIZE 128

/* where the vector keeps k0 and k1: the last 32 bytes of the counter
   vector's own 128 (0x80-0xFF, physical: kuseg at ERL = 1) */
#define KP_K0 0xE0
#define KP_K1 0xF0

#define KP_ALL 8u /* MX_PERF_ALL */
#define KP_RA 32u /* MX_PERF_RA */

#endif
