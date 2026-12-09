/* Processes side by side (mx OS apps plan, step 2e-2): the one in front
   (a game, the program the kernel started last) and those beside it (up to
   two: a service, and above it one that started the front's), each a
   program with its core at a run of its own and without VM that started the
   next with mx_loader_launch_beside (or became the service) and goes on
   running.

   Only the front's core has TLB entries of its own (mx OS plan step 6, part
   5, 2026-11-27): a side's core is reached by refills (maxsdk's vm.c asks
   mx__core_pa below), 32 KiB entries of the VM's ring under its ASID, which
   leave the TLB when the kernel switches away from it (mx__vm_core_out).
   Its frames stay where they are. Nothing of a side runs at interrupt level
   (its handlers are out, end.c, and its timers wait: kproc_handler_enter),
   and what a switch reads and writes of it is in the kernel's memory (its
   part of its record, exec.c's, since 2026-11-30; here, since 2026-11-28),
   none in its own. A switch from
   one to another is (through the front's):
   - the ASID (EntryHi) and mx__core_off;
   - the part of the kernel's state of a program that each has of its own
     (resident.ld's __proc_*: heaps, memory, exceptions, threads, the pad),
     exchanged with the first part of its copy of the state, in its record
     (end_state_swap); the rest (the VM, the image, the
     home menu) is the one in front's;
   - VU0's registers (kvu0.S), at a switch between threads only.
   The scheduler switches when the next thread is the other's (ksched_pick):
   the side's threads run in its space, the others (the kernel's included,
   which act on the one in front: the command thread) in the front's. The idle
   thread runs in either. An interrupt handler runs in its process's space,
   the kernel's in the front's, and the switch back follows
   (kproc_handler_enter, ksched_dispatch).

   Not yet: the side ending or crashing while the other runs (its mx_exit ends
   the one in front), its own pad (its ports are closed while the other runs),
   a VM of its own. */

#include <mx/bios.h>
#include <mx/cpu.h>
#include <mx/kernel.h>
#include <mx/string.h>
#include <mx/vm.h>

#include "ksched.h"
#include "mxlink.h"

struct kvu0 {
  u32 vf[32][4];
  u32 vi[24];
} __attribute__((aligned(16)));
void mx__vm_core_out(void); /* maxsdk's vm.c */
u32 mx__core_pa(u32 va);
void kvu0_save(struct kvu0 *to);
void kvu0_load(const struct kvu0 *from);

/* A process beside: its part of its record (exec.c's, in the kernel's
   memory: mx OS plan step 9, part 1), with the others in exec.c's list; the
   ones beside are those whose part is on, in that list's order (a service,
   one above it). A switch, at interrupt level, reads and writes nothing of
   a side's own memory, which may be paged out. A paused program's VU0
   registers are kept here too (step 4d). */
struct side {
  struct kvu0 vu;
  int on; /* beside now */
  int proc;
  u32 asid, core_off;
  /* its copy of the kernel's state, in its record, whose first part
     (__proc_*, end_state_swap) is the other's while its own is live, and
     its own while the other's is: read whole again when it is in front */
  u8 *ps;
  u32 keep_end;  /* tlb_core_side with it (the end of its core and of those below) */
  u32 own_end;   /* the end of its own core */
  struct vm_space *space; /* its VM's address space (phase 3a), 0: none */
  u32 runs;               /* how often its space was made live (mx OS plan step 6: what wakes it) */
  u32 split_va;           /* its core's fast part is pages from here (vm.c's own refills), 0: not */
};
u32 kproc_rec_size(void) { return (sizeof(struct side) + 63) & ~63u; }
static int nsides; /* how many are on */
static struct side *loaded; /* the side whose space, state and VU0 are live; 0 the front's */
/* the one beside of proc, 0 if none */
static struct side *side_of(int proc) {
  struct side *d;
  for (int i = 0; proc > 0 && nsides && (d = exec_rec_side(i)); i++)
    if (d->on && d->proc == proc)
      return d;
  return 0;
}
/* the last one beside (the top of exec.c's list), 0 if none */
static struct side *side_top(void) {
  struct side *d, *top = 0;
  for (int i = 0; nsides && (d = exec_rec_side(i)); i++)
    if (d->on)
      top = d;
  return top;
}
static void keep_top(void) {
  struct side *t = side_top();
  tlb_core_side(t ? t->keep_end : 0);
}
/* the spaces handlers left, the last one's on top: a handler entered inside
   another (the kernel's timer handler runs in the front's, and a process's
   timer callback, called by it, in that process's) */
static struct side *handler_prev[4];
static struct vm_space *handler_space[4]; /* the VM's space it left, 0: the same */
static int handler_depth;
static u32 front_asid, front_core_off;
static struct kvu0 vu_front;
static u32 switches;
/* PCSX2's TLB (tlb.c: the emu build, or the PS2 build where the kernel's
   start found the ASID ignored) */
extern int tlb_emu;
void tlb_emu_hide(void);
void tlb_emu_unhide(void);
#define EMU_ASID(a)                                                                        \
  do {                                                                                     \
    if (tlb_emu)                                                                           \
      tlb_emu_asid(a);                                                                     \
  } while (0)

/* to the space of side to (0: the front's), through the front's: each
   side's copy of the state is exchanged with the front's */
static void switch_to(struct side *to, int vu) {
  if (to == loaded)
    return;
  if (vu) {
    kvu0_save(loaded ? &loaded->vu : &vu_front);
    kvu0_load(to ? &to->vu : &vu_front);
  }
  if (loaded) {
    /* back to the front's: the side's core's entries out first (on PCSX2
       too before the front's are written again) */
    struct side *d = loaded;
    mx__vm_core_out();
    end_state_swap(d->ps);
    mx__asid_set(front_asid);
    mx__core_off = front_core_off;
    if (tlb_emu)
      tlb_emu_unhide();
    EMU_ASID(front_asid);
  }
  if (to) {
    struct side *d = to;
    front_asid = mx__asid, front_core_off = mx__core_off;
    if (tlb_emu)
      tlb_emu_hide();
    mx__asid_set(d->asid);
    mx__core_off = d->core_off;
    EMU_ASID(d->asid);
    end_state_swap(d->ps);
    d->runs++;
  }
  loaded = to;
  switches++;
}

/* Kernel version 67: the VM's address space of a thread's process (vm.c: the
   old one's TLB entries out, the fast refill on the new one), at every
   switch of threads, whatever is in front: exec.c's exec_space_of (its
   process's, the kernel's for the kernel's threads). The ASID and the state
   above still go through the front's. */
static void space_to(int proc) {
  struct vm_space *s = exec_space_of(proc);
  if (s)
    mx__vm_space_switch(s);
}

/* maxsdk's vm.c, at a TLB refill (interrupts off): va's physical address
   in the core of the side whose space is live, 0 if it is not in one */
u32 mx__core_pa(u32 va) {
  struct side *d = loaded;
  if (!d || mx__asid != d->asid || va < 0x00100000u || va >= d->own_end || (d->split_va && va >= d->split_va))
    return 0;
  return va + d->core_off;
}

/* exec.c: the process of side record rec has its core as pages from va on
   (0: whole again) */
void kproc_side_split(void *rec, u32 va) { ((struct side *)rec)->split_va = va; }

/* the last one beside (0: none) */
int kproc_side(void) {
  struct side *t = side_top();
  return t ? t->proc : 0;
}
int kproc_is_side(int proc) { return side_of(proc) != 0; }
u32 kproc_switches(void) { return switches; }
/* how often process proc ran beside since it went there; ~0u: not beside */
u32 kproc_side_runs(int proc) {
  struct side *d = side_of(proc);
  return d ? d->runs : ~0u;
}

/* ksched_pick, interrupts off: the next thread is of proc */
void kproc_thread(int proc) {
  if (nsides)
    switch_to(side_of(proc), 1);
  space_to(proc);
}

/* ksched_dispatch: a handler of proc runs in its process: a side's in the
   side's, the others in the front's (the kernel's too: the VM's vblank
   works on the front's VM). The kernel's state of a program with it: what a
   handler calls of the kernel may use it. 1: switched, kproc_handler_leave
   after it: back to the space it was entered from. One entered inside
   another has its own way back (with one way back for both, a side's thread
   whose own timer came in went on in the front's space, and the PS2 hung). */
int kproc_handler_enter(int proc) {
  /* a process that waits (paused, or for the one it started): not mapped,
     its handler must not run (a libgl program's timer ran in the other's
     memory and crashed it: mx OS plan step 4d) */
  if (proc > 0 && ptab_waiting(proc))
    return -1;
  struct side *want = nsides ? side_of(proc) : 0;
  /* a side's core has no entries of its own: nothing of it at interrupt
     level (a timer of it waits until it is in front again) */
  if (want)
    return -1;
  /* a program's handler in its space (kernel version 67: the interrupted
     thread may be another's, or the kernel's); the kernel's handlers (the
     VM's vblank) in whichever is live */
  struct vm_space *s = proc > 0 ? exec_space_of(proc) : 0, *was = mx__vm_space_now();
  if (s == was)
    s = 0;
  if ((want == loaded && !s) || handler_depth == (int)(sizeof handler_prev / sizeof handler_prev[0]))
    return 0;
  handler_prev[handler_depth] = loaded;
  handler_space[handler_depth++] = s ? was : 0;
  if (want != loaded)
    switch_to(want, 0);
  if (s)
    mx__vm_space_switch(s);
  return 1;
}
void kproc_handler_leave(void) {
  if (!handler_depth)
    return;
  handler_depth--;
  if (handler_prev[handler_depth] != loaded)
    switch_to(handler_prev[handler_depth], 0);
  if (handler_space[handler_depth])
    mx__vm_space_switch(handler_space[handler_depth]);
}

/* exec_park, in the side's thread under its ASID (the front's space live),
   its record (rec, the kernel's memory, on top of exec.c's list) and its
   kernel state saved in state: the live state becomes the front's new one,
   as linked, and the side's part of it its own again at once, the thread
   going on. */
void kproc_side_begin(void *rec, int proc, void *state, u32 core_end, struct vm_space *space) {
  int was = mx_di();
  switch_to(0, 1); /* its thread is the front's: so it is already */
  struct side *d = rec, *below = side_top();
  memset(d, 0, sizeof *d);
  u32 below_end = below ? below->keep_end : 0;
  d->proc = proc;
  d->space = space;
  d->asid = mx__asid, d->core_off = mx__core_off;
  d->ps = state; /* its own part there: exchanged with the reset one below */
  d->own_end = core_end;
  d->keep_end = core_end > below_end ? core_end : below_end;
  tlb_core_side(d->keep_end);
  end_reset_state();
  end_state_swap(d->ps);
  /* the front's space is its, from here: the next program's */
  front_asid = 0, front_core_off = 0;
  memset(&vu_front, 0, sizeof vu_front);
  d->on = 1;
  nsides++;
  loaded = d;
  mx_irq_restore(was);
}

/* Kernel version 67: a process started beside (exec.c's exec_elf_side, the
   command thread, interrupts off; its record about to go on top of exec.c's
   list): a side from its start, its state its copy's (as linked), nothing
   of the front's live state touched */
void kproc_side_new(void *rec, int proc, void *state, u32 asid, u32 core_off, u32 core_end) {
  struct side *d = rec, *below = side_top();
  memset(d, 0, sizeof *d);
  u32 below_end = below ? below->keep_end : 0;
  d->proc = proc;
  d->asid = asid, d->core_off = core_off;
  d->ps = state;
  d->own_end = core_end;
  d->keep_end = core_end > below_end ? core_end : below_end;
  tlb_core_side(d->keep_end);
  d->on = 1;
  nsides++;
}
/* its VM's space, made by its own start (exec.c's kvm_init, in its thread:
   its space live from here) */
void kproc_side_space(void *rec, struct vm_space *space) {
  struct side *d = rec;
  int was = mx_di();
  d->space = space;
  mx__vm_space_switch(space); /* its thread's (exec.c set it in ptab first) */
  mx_irq_restore(was);
}

/* As kproc_side_begin, in the command thread (kernel version 58, mx OS plan
   step 9, part 3b: mx_front_give): the one in front goes beside while
   another comes there; the front's state live again after it (empty until
   the other's is loaded). */
void kproc_side_begin_cmd(void *rec, int proc, void *state, u32 core_end, struct vm_space *space) {
  int was = mx_di();
  kproc_side_begin(rec, proc, state, core_end, space);
  switch_to(0, 1);
  mx_irq_restore(was);
}

/* rec no longer beside (in the command thread, the front's space live):
   its threads held (ksched_proc_hold) until it is in front again or ends,
   its own part of the state in its copy again (switch_to), its TLB entries
   no longer kept */
static void side_off(struct side *d, int vu_live) {
  int was = mx_di();
  ksched_proc_hold(d->proc, 1);
  switch_to(0, 1);
  if (vu_live)
    kvu0_load(&d->vu);
  d->on = 0;
  nsides--;
  keep_top();
  mx_irq_restore(was);
}
/* exec_unpark and exec_park_drop: the last one beside (rec, the top of the
   list), its VU0 registers live */
void kproc_side_end(void *rec) {
  struct side *d = rec;
  if (d->on)
    side_off(d, 1);
}
/* A process beside that ended alone (step 4c): its record out of the
   ones beside; the TLB entries kept are the top one's (those of one in the
   middle stay kept until the ones above it end). */
void kproc_side_remove(void *rec) {
  struct side *d = rec;
  if (d->on)
    side_off(d, 0);
}

/* step 4d: VU0's registers of a program paused in front into its record's
   kproc.c part, and back */
void kproc_vu_save(void *rec) { kvu0_save(&((struct side *)rec)->vu); }
void kproc_vu_load(void *rec) { kvu0_load(&((struct side *)rec)->vu); }

/* step 4d: a process beside comes in front (exec_front_switch, the command
   thread): out of the ones beside, its threads running in the front's space
   from now (not held), its VU0 registers live; the front's state live (its
   own part is in its copy, put back by exec.c with end_state_load). */
void kproc_side_front(void *rec) {
  struct side *d = rec;
  if (!d->on)
    return;
  int was = mx_di();
  switch_to(0, 1);
  kvu0_load(&d->vu);
  d->on = 0;
  nsides--;
  keep_top();
  mx_irq_restore(was);
}

/* maxsdk's timers (src/irq/timer.c): the process a timer is added for, and
   its callback run in that process's address space (as a handler of it) */
int mx__timer_proc(void) {
  int p = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  return p > 0 ? p : 0;
}
int mx__timer_enter(int proc) { return kproc_handler_enter(proc); }
void mx__timer_leave(void) { kproc_handler_leave(); }
