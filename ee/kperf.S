/* The performance counter exception (level 2, EE Core User's Manual 4.2.3
   and 7.2.4): a sample of the interrupted instruction for each counter that
   overflowed (bit 31), the counter loaded again (kperf.c, <mx/perf.h>).

   kperf_vec is copied to the vector, 0x8000_0080 (kperf.c); it keeps k0 and
   k1 in the vector's last 32 bytes, through kuseg (Status.ERL = 1: unmapped,
   uncached), and goes on at kperf_entry's address: the kernel's, virtual =
   physical, so through kuseg too, uncached: the handler leaves the caches
   it measures as they were (but for the vector's own line). It may come in
   any code, a level 1 handler too (k0 and k1 in use there): nothing but k0,
   k1 and t0-t3 changes, all put back. The counters do not count while ERL
   is set (7.2.1). */

#include "kperf.h"

	.set noreorder
	.set noat

	.text
	.balign 64
	.globl kperf_vec
	.globl kperf_vec_end
kperf_vec:
	sq $26, KP_K0($0)
	sq $27, KP_K1($0)
	lui $26, %hi(kperf_entry)
	addiu $26, $26, %lo(kperf_entry)
	jr $26
	nop
kperf_vec_end:

/* one counter's sample, c its number (drop, load: its words): t0-t3 free,
   k0 the state */
#define SAMPLE(c, lbl, drop, load)							\
	mfc0 $9, $10;		/* EntryHi: the ASID */			\
	andi $9, $9, 0xff;						\
	lw $10, KP_ASID($26);						\
	beq $10, $0, lbl##_keep;					\
	nop;								\
	beq $9, $10, lbl##_keep;					\
	nop;								\
	lw $10, KP_FLAGS($26);						\
	andi $10, $10, KP_ALL;						\
	bne $10, $0, lbl##_keep;					\
	nop;								\
	lw $10, KP_OTHER($26);						\
	addiu $10, $10, 1;						\
	b lbl##_load;							\
	sw $10, KP_OTHER($26);						\
lbl##_keep:								\
	lw $10, KP_WR($26);						\
	lw $11, KP_END($26);						\
	sltu $11, $10, $11;						\
	bne $11, $0, lbl##_room;					\
	nop;								\
	lw $10, drop($26);				\
	addiu $10, $10, 1;						\
	b lbl##_load;							\
	sw $10, drop($26);				\
lbl##_room:								\
	mfc0 $11, $30;		/* ErrorEPC */				\
	sw $11, 0($10);							\
	lw $8, KP_FLAGS($26);						\
	andi $8, $8, KP_RA;						\
	beq $8, $0, lbl##_ra;						\
	nop;								\
	move $8, $31;							\
lbl##_ra:								\
	sw $8, 4($10);							\
	/* info: ASID, the counter, user, EXL, BD2, a kernel address */	\
	ori $9, $9, (c) << 8;						\
	mfc0 $8, $12;		/* Status: the interrupted mode */	\
	andi $8, $8, 0x1a;	/* KSU, EXL */				\
	xori $8, $8, 0x10;	/* user: KSU 10, EXL 0 */		\
	bne $8, $0, lbl##_nu;						\
	nop;								\
	ori $9, $9, 1 << 9;						\
lbl##_nu:								\
	mfc0 $8, $12;							\
	andi $8, $8, 2;		/* EXL */				\
	beq $8, $0, lbl##_ne;						\
	nop;								\
	ori $9, $9, 1 << 10;						\
lbl##_ne:								\
	mfc0 $8, $13;		/* Cause: BD2, bit 30 */		\
	srl $8, $8, 30;							\
	andi $8, $8, 1;							\
	sll $8, $8, 11;							\
	or $9, $9, $8;							\
	lui $8, 0x01f0;		/* the kernel: 0x1F00000-0x1FFFFFF, kseg */ \
	sltu $8, $11, $8;						\
	bne $8, $0, lbl##_nk;						\
	lui $8, 0x0200;							\
	sltu $8, $11, $8;						\
	bne $8, $0, lbl##_k;						\
	lui $8, 0x8000;							\
	sltu $8, $11, $8;						\
	bne $8, $0, lbl##_nk;						\
	nop;								\
lbl##_k:								\
	ori $9, $9, 1 << 12;						\
lbl##_nk:								\
	sw $9, 8($10);							\
	mfc0 $8, $9;		/* Count */				\
	sw $8, 12($10);							\
	addiu $10, $10, 16;						\
	sw $10, KP_WR($26);						\
lbl##_load:								\
	/* the counter again: its load less the jitter (a Galois LFSR) */ \
	lw $8, load($26);					\
	lw $9, KP_MASK($26);						\
	beq $9, $0, lbl##_set;						\
	nop;								\
	lw $10, KP_LFSR($26);						\
	andi $11, $10, 1;						\
	srl $10, $10, 1;						\
	beq $11, $0, lbl##_lf;						\
	nop;								\
	lui $11, 0xd000;						\
	ori $11, $11, 1;						\
	xor $10, $10, $11;						\
lbl##_lf:								\
	sw $10, KP_LFSR($26);						\
	and $10, $10, $9;						\
	subu $8, $8, $10;						\
lbl##_set:								\
	mtpc $8, c;							\
	sync.p

	.balign 64
	.globl kperf_entry
kperf_entry:
	lui $26, %hi(kperf_st)
	addiu $26, $26, %lo(kperf_st)
	sq $8, KP_SAVE($26)
	sq $9, KP_SAVE + 16($26)
	sq $10, KP_SAVE + 32($26)
	sq $11, KP_SAVE + 48($26)
	mfpc $8, 0
	bgez $8, 1f			/* PCR0 did not overflow */
	nop
	SAMPLE(0, c0, KP_DROP0, KP_LOAD0)
1:
	mfpc $8, 1
	bgez $8, 2f
	nop
	SAMPLE(1, c1, KP_DROP1, KP_LOAD1)
2:
	lq $8, KP_SAVE($26)
	lq $9, KP_SAVE + 16($26)
	lq $10, KP_SAVE + 32($26)
	lq $11, KP_SAVE + 48($26)
	lq $27, KP_K1($0)
	lq $26, KP_K0($0)
	sync.p
	eret
	nop
