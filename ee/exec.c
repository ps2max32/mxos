/* Programs: the ELF read through the IOP's file server and put in place by
   the EE (maxsdk's loader/mxload.c, which this replaces), where ps2link has
   the IOP do it (SifLoadElf), then started in a thread of its own, as
   ps2link starts one.

   Segments in maxsdk's VM (a program linked with ld/maxsdk-vm.ld) are left
   to the program's start-up, which reads them from argv[0]; such a program
   gets MX_LOADER_MAGIC in place of ps2link's pid (<mx/loader.h>), so it
   knows it may. Every other program gets ps2link's argument block as it
   is: ps2sdk programs run as under ps2link. */

#include <mx/bios.h>
#include <mx/hw/formats.h>
#include <mx/hw/regs.h>
#include <mx/debug.h>
#include <mx/iop.h>
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/proc.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/timer.h>
#include <mx/vm.h>

#include "ksched.h"
#include "kreplace.h"
#include "mxlink.h"

struct ehdr {
  u8 ident[16];
  u16 type, machine;
  u32 version, entry, phoff, shoff, flags;
  u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct phdr {
  u32 type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

/* EE kernel CreateThread parameters */
struct thread_param {
  int status;
  void *func;
  void *stack;
  int stack_size;
  void *gp;
  int initial_priority;
  int current_priority;
  u32 attr, option;
};

#define PT_LOAD 1
#define PT_NOTE 4
#define PF_X 1
#define MAX_PHDRS 16
#define LOW 0x00100000u
#define TOP 0x02000000u
/* below LOW: loaders (ps2link, a kernel from before it moved up), above the EE
   kernel; started by ExecPS2 */
#define LOADER_LOW 0x00088000u
#define USER_PRIO 64

static int user_tid; /* 0: no program */
/* the running program is on libmxk (it called program()): it can end
   without the restart (end.c) */
static int on_libmxk;
/* its core at a run of its own (step 2b, core_place) */
static int core_moved;
int exec_on_libmxk(void) { return on_libmxk; }
static struct mx_loader_args largs;
static u8 user_stack[16 * 1024] __attribute__((aligned(16)));

static int shell, next_shell;

int exec_running(void) { return user_tid != 0; }
int exec_in_shell(void) { return user_tid && shell; }
void exec_shell_next(void) { next_shell = 1; }
/* exec_elf decided on a relaunch: was it to start the shell (main.c keeps it over the restart) */
int exec_shell_was(void) { return shell; }
/* What mxlink takes: ee/resident.ld says, mxlink-high (maxsdk's script) is
   its code up to its stack's end. */
void exec_self(u32 *start, u32 *end) {
  extern char __self_start[] __attribute__((weak)), __self_end[] __attribute__((weak));
  extern char __text_start[], __stack[], __stack_size[];
  *start = (u32)(uintptr_t)(__self_end ? __self_start : __text_start);
  *end = __self_end ? (u32)(uintptr_t)__self_end
                    : (u32)(uintptr_t)__stack + (u32)(uintptr_t)__stack_size;
}

/* in its own memory (MX_KERNEL_LO), not in the programs' */
int exec_resident(void) {
  u32 start, end;
  exec_self(&start, &end);
  return start >= MX_KERNEL_LO;
}

/* The program ended without the restart (main.c): its thread is gone. */
static void kvm_front_gone(void);
void kvm_off(void);
void exec_ended(void) {
  kvm_front_gone();
  exec_park_forget();
  core_moved = 0;
  user_tid = 0;
  on_libmxk = 0;
}

void exec_kill(void) {
  if (!user_tid)
    return;
  mx_bios_terminate_thread(user_tid);
  mx_bios_delete_thread(user_tid);
  user_tid = 0;
}

/* Step 2b (docs/mx-os-plan.md): a libmxk program of version 9 with VM has its
   core at a physical run of its own, under its ASID: [LOW, core_end) at LOW +
   mx__core_off, the top of main memory; the VM's frames are the memory below
   it, from LOW. CORE_HEAP: the core heap after the program (the VM's tables,
   the physical allocator); MIN_FRAMES: less than that left, the program runs
   at its own addresses. */
/* the ASIDs given out, in turn (1-255; 0 is the kernel's and the programs'
   not on libmxk). Stale entries of an earlier one are gone: the TLB is the
   BIOS's again at each end (tlb_restore). */
static u32 last_asid;
static u32 asid_new(void);
#define CORE_HEAP (256u << 10)
#define MIN_FRAMES (4u << 20)
#define MIB (1u << 20)
static u32 core_end, frames_hi;
static u32 core_slots; /* the TLB entries of its core (tlb_core_map) */

/* A libmxk program's notes (maxsdk's src/base/kstubs.c, <mx/loader.h>'s
   MX_CORE_HEAP): where its mx__core_off is, if it was built for a kernel of
   version 9 or later, the core heap it asks for (0: none), and where its
   core's fast part starts (version 38; 0: none, all of it the interrupt
   part). */
/* its ELF's build-id (.note.gnu.build-id, in the same PT_NOTE: maxsdk's
   link), 0s without; for the profiler (kperf.c) */
static u8 note_build_id[20];
static u32 *mxk_note(int fd, const struct phdr *ph, u32 n, u32 *heap, u32 *version, u32 *fast) {
  u32 *at = 0;
  *heap = *version = *fast = 0;
  memset(note_build_id, 0, sizeof note_build_id);
  for (u32 i = 0; i < n; i++) {
    const struct phdr *p = &ph[i];
    u32 w[64];
    if (p->type != PT_NOTE || p->filesz < 16 || p->filesz > sizeof w ||
        mx_fio_lseek(fd, (s32)p->offset, MX_FIO_SEEK_SET) != (int)p->offset ||
        mx_fio_read(fd, w, p->filesz) != (int)p->filesz)
      continue;
    /* notes of name "MXK": {namesz 4, descsz, type, "MXK\0", desc} */
    for (u32 k = 0; k + 4 <= p->filesz / 4;) {
      u32 dw = (w[k + 1] + 3) / 4;
      if (w[k] != 4 || k + 4 + dw > p->filesz / 4)
        break;
      const u32 *d = &w[k + 4];
      if (!memcmp(&w[k + 3], "GNU", 4) && w[k + 2] == 3 && w[k + 1] == 20)
        memcpy(note_build_id, d, 20);
      else if (!memcmp(&w[k + 3], "MXK", 4)) {
        if (w[k + 2] == MXK_NOTE_TYPE && w[k + 1] == 8 && d[0] >= 9 && d[1] >= LOW && d[1] < TOP &&
            !(d[1] & 3)) {
          at = (u32 *)(uintptr_t)d[1];
          *version = d[0];
        }
        else if (w[k + 2] == MXK_NOTE_HEAP && w[k + 1] == 4)
          *heap = d[0];
        else if (w[k + 2] == MXK_NOTE_FAST && w[k + 1] == 4)
          *fast = d[0];
      }
      k += 4 + dw;
    }
  }
  return at;
}

/* The core's run: the ASID set and the TLB written, before the load. 0, or
   -1: the program at its own addresses. */
static u32 core_phys; /* where its run is */
static u32 core_fast; /* the address of its core's fast part (mx OS plan step 6) */
static int core_vm;    /* the program has VM segments */
static u32 mem_top(void);
/* phase 3a (below, exec_park): parked programs with VM, and the core of
   the one in front when it is frames of the VM's pool */
static int vm_kept;
/* mx OS plan 4e: the VM made at the kernel's boot (kvm_boot), the kernel's,
   on between programs: every program's core is frames of its pool, its VM a
   space of its own, and one without VM that takes all memory is refused.
   Without it (PCSX2's recompiler) programs are placed as before. */
static int vm_boot;
static struct vm_space *boot_space;
#define VM_KEPT (vm_kept || vm_boot)
static void *core_pin;
static u32 core_pin_bytes;

/* the BIOS's mappings again after a start that failed with the core
   mapped or the ASID set, and the VM's entries over them when the VM goes
   on (as at a program's end, program_ended): without them the frames'
   window (MX_PHYS_WIN) was gone, and the kernel hung at its next use of
   the VM's tables (a shell's start of a program whose core did not fit) */
static void tlb_back(void) {
  int was = mx_di();
  tlb_restore();
  if (VM_KEPT)
    mx__vm_tlb_again();
  mx_irq_restore(was);
}

static int core_place(u32 end, u32 heap) {
  /* its size and where its run must be: the TLB entries that cover it
     (tlb.c: no more whole MiBs since 2026-11-17) */
  u32 align = MIB, va_end = tlb_core_plan(end + heap - LOW, &align), run = va_end - LOW;
  if (va_end > MX_CORE_HI)
    return -1;
  u32 phys;
  if (VM_KEPT) {
    /* a program beside has VM: the core is frames of its pool (phase 3a) */
    void *p = mx__vm_frames_take_aligned(run, align);
    if (!p)
      return -1;
    phys = (u32)(uintptr_t)p - MX_PHYS_WIN;
    core_pin = p, core_pin_bytes = run;
    /* the kernel's, not the caller's space's (mx_proc_spawn runs here in
       the starting program's call): given back by the kernel alone, at
       this program's end; as the caller's they went with the caller's end */
    {
      void mx__vm_frames_owner(void *p, u32 bytes, u32 space);
      mx__vm_frames_owner(p, run, 0);
    }
  } else {
    u32 top = mem_top();
    if (top < LOW + MIN_FRAMES + run)
      return -1;
    phys = (top - run) & ~(align - 1);
  }
  mx__asid_set(asid_new());
  mx__core_off = phys - LOW;
  int n = tlb_core_map(va_end, mx__core_off);
  if (n >= 0)
    mx__vm_tlb_fix(); /* the VM on (another's): not its ring's any more */
  if (n < 0) {
    tlb_back();
    if (core_pin)
      mx__vm_frames_give(core_pin, core_pin_bytes);
    core_pin = 0, core_pin_bytes = 0;
    return -1;
  }
  core_slots = (u32)n;
  core_moved = 1;
  core_end = va_end;
  core_phys = frames_hi = phys;
  return 0;
}

/* ---- step 2c: a program waits for one it started ---------------------------

   mx_loader_launch from a program whose core is at a run of its own and
   without VM (mxshell): it stays. Its other threads are suspended and its
   interrupt handlers taken from the BIOS (end_park), the kernel's state of it
   kept in its record (the kernel's memory); the other's run goes below its own. At the
   other's end it is mapped again, its kernel state put back, its handlers
   added again, and its call returns the other's exit status. */
/* A stack of them (since 2026-11-12): a service at the bottom, and
   one above it that waits for or runs beside the program in front. */
#define MAX_PARK 6 /* records in the programs' own memory (4b): only pointers here */
struct park_slot {
  int on, tid, shell, beside;
  u32 pad_closes; /* pads_closed() when it stopped: its ports still open if the same */
  int proc;   /* its process */
  int waiter; /* a thread waiting for its end or its start (0: none) */
  int child;  /* the process of the program it started, once it runs; -1:
                 it did not start (a service's spawn) */
  int service; /* it stays beside every program in front (proc_service) */
  u32 asid, core_off, core_end, core_phys, frames_hi, core_slots;
  u32 core_fast; /* its fast part from here */
  int split;     /* that part is pages of its space now (core_split) */
  int split_due; /* to be split once the next program's space is the live one */
  struct mx_loader_args largs;
  u8 *state; /* the kernel's state of it (end_state_save) */
  void *end_rec; /* its end.c part */
  struct vm_space *space; /* its VM's address space (vm.c), 0: none */
  void *core_pin;         /* its core, when frames of the VM's pool */
  u32 core_pin_bytes;
  void *blk; /* this record's block (rec_pool; freed at exec_unpark) */
  void *side_rec; /* its kproc.c part; with vu_kept its VU0 registers (step 4d) */
  int vu_kept;
  char path[256]; /* its path, the kernel's "Last" again when it is in front */
};
/* Each a record in the kernel's memory (mx OS plan step 9, part 1; before,
   step 4b: in the waiting program's own core heap, with a whole copy of the
   kernel's state): this slot, end.c's and kproc.c's part, and the packed
   copy of its kernel state (end_state_save), so that nothing of a process
   that is not in front needs its own memory to be there. */
static struct park_slot *parks[MAX_PARK];
#define REC_BYTES 6656
static u8 rec_pool[MAX_PARK][REC_BYTES] __attribute__((aligned(64)));
static u8 rec_used[MAX_PARK];
/* a record: slot, end.c's part, kproc.c's part, the state; 0 when none is
   free (cannot be: as many as parks) or it does not fit (a build's check) */
static struct park_slot *rec_new(void) {
  u32 n_slot = (sizeof(struct park_slot) + 63) & ~63u, n_end = end_rec_size();
  u32 n_side = kproc_rec_size(), n_state = end_state_size();
  if (n_slot + n_end + n_side + n_state > REC_BYTES || n_state > KSTATE_MAX)
    return 0;
  for (int i = 0; i < MAX_PARK; i++)
    if (!rec_used[i]) {
      rec_used[i] = 1;
      u8 *b = rec_pool[i];
      struct park_slot *q = (struct park_slot *)b;
      memset(q, 0, sizeof *q);
      q->blk = b;
      q->end_rec = b + n_slot;
      q->side_rec = b + n_slot + n_end;
      memset(q->side_rec, 0, n_side); /* not beside (kproc.c) */
      q->state = b + n_slot + n_end + n_side;
      return q;
    }
  return 0;
}
static void rec_free(void *blk) {
  for (int i = 0; i < MAX_PARK; i++)
    if (blk == rec_pool[i])
      rec_used[i] = 0;
}
static struct park_slot park_none; /* `park` with none waiting */
static int npark;

/* kproc.c, interrupts off too (the scheduler): the list as it is; changed
   with interrupts off */
void *exec_rec_side(int i) { return i < npark ? parks[i]->side_rec : 0; }
/* the next ASID, in turn, none that a parked program (waiting, beside, a
   service) or the one in front still has: after 255 starts the turn came
   round to a waiting one's, the new program's TLB entries were its, and
   the kernel crashed (k46_spawnloop, round 254) */
static u32 asid_new(void) {
  for (int n = 0; n < 255; n++) {
    last_asid = last_asid % 255 + 1;
    int used = last_asid == mx__asid;
    for (int i = 0; i < npark && !used; i++)
      used = parks[i]->asid == last_asid;
    if (!used)
      break;
  }
  return last_asid;
}
/* kernel version 67: the record of the caller's process when it is beside
   (a process started beside calls program, irq_tables and mx_vm_init from
   its own start there), 0 for the front's and the kernel's threads */
static struct park_slot *side_self(void) {
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  if (me <= 0 || me == end_proc_front())
    return 0;
  for (int i = 0; i < npark; i++)
    if (parks[i]->proc == me && parks[i]->beside)
      return parks[i];
  return 0;
}
struct parked *exec_side_end_rec(void) {
  struct park_slot *q = side_self();
  return q ? q->end_rec : 0;
}
/* the one the program in front was started by (parks[0] when none waits) */
#define park (*(npark ? parks[npark - 1] : &park_none))
/* the last one back in front (exec_unpark), for its waiting thread */
static int park_done, park_status;

/* ---- VM programs side by side (mx OS plan, phase 3a step 3) ----------------------

   A program with VM may wait for or run beside another: its address space
   (vm.c) stays, the VM's state is not set back (end.c, exec_vm_kept), and
   the next program's mx_vm_init makes it a space of its own on the same
   frames and swap file (kvm_init); its core is a run of those frames,
   pinned (core_place). Its end gives both back (kvm_front_gone). */
static struct vm_space *front_space; /* the program in front's, while vm_kept */
int exec_vm_kept(void) { return VM_KEPT; }
/* Kernel version 67: the address space a thread of proc runs in (kproc.c, at
   every switch of threads, interrupts off): its process's, whether it is in
   front or beside; the kernel's (proc 0) and one without a space of its own
   the kernel's. 0 (the VM not the kernel's): as it is. What is in front
   does not choose a space any more (until 66 the front's and the kernel's
   threads ran in front_space, and each change of the front had a moment in
   which a thread ran in a space that was not its process's: one freed while
   live, one beside's under the front's ASID; k97_prio on the PS2). */
struct vm_space *mx__vm_space_by_id(u32 id);
struct vm_space *exec_space_of(int proc) {
  if (!vm_boot)
    return 0;
  u32 id = proc > 0 ? ptab_space_id(proc) : 0;
  struct vm_space *s = id ? mx__vm_space_by_id(id) : 0;
  return s ? s : boot_space;
}
/* proc's own space, 0: none (the kernel's is not its) */
static struct vm_space *own_space(int proc) {
  u32 id = proc > 0 ? ptab_space_id(proc) : 0;
  return id ? mx__vm_space_by_id(id) : 0;
}
/* a process's space s goes: no process has it from here (ptab first: a
   switch back to one of its threads looks there, and finds the kernel's),
   not live, then freed */
u32 mx__vm_space_id(const struct vm_space *s);
static void kvm_space_drop(struct vm_space *s) {
  /* one already gone (two ways to its end): not again */
  if (!s || mx__vm_space_by_id(mx__vm_space_id(s)) != s)
    return;
  int was = mx_di();
  ptab_space_gone(mx__vm_space_id(s));
  if (mx__vm_space_now() == s)
    mx__vm_space_switch(boot_space);
  mx_irq_restore(was);
  mx__vm_space_free(s);
}
/* the kernel is done with process proc (main.c, before ptab_wait_wake): a
   space the process table still gives it was left behind by its end (a path
   that took its record before its start-up made it: mxlink's execee gives
   the front at once). Freed here, and said: each such path is a bug. */
void exec_proc_done(int proc) {
  struct vm_space *s = own_space(proc);
  if (!s)
    return;
  con_log(CON_RED, "process %d: its address space was left at its end (freed now)", proc);
  int was = mx_di();
  if (front_space == s)
    front_space = 0;
  for (int i = 0; i < npark; i++)
    if (parks[i]->space == s)
      parks[i]->space = 0, vm_kept--;
  mx_irq_restore(was);
  kvm_space_drop(s);
}
/* the program in front is gone (its mx_exit, a crash, a kill): its space and
   core back to the VM, the one below current */
static void kvm_front_gone(void) {
  /* kernel version 67: its space no process's before it goes (until 66 the
     switch back from a thread beside during mx__vm_space_free's wait for
     the VM's lock made it live again: freed while live, and the next pages
     placed went to a space that was gone; k97_prio on the PS2) */
  struct vm_space *gone = front_space;
  front_space = 0;
  if (VM_KEPT)
    kvm_space_drop(gone);
  if (core_pin)
    mx__vm_frames_give(core_pin, core_pin_bytes);
  core_pin = 0, core_pin_bytes = 0;
}
struct park_slot;
static void core_split(struct park_slot *q);
static int kvm_init(const struct mx_vm_config *c) {
  if (!VM_KEPT)
    return mx_vm_init(c);
  /* kernel version 67: a process started beside makes its space there (the
     front's stays live for the front) */
  int me = ksched_thread_proc(mx_bios_get_thread_id());
  struct park_slot *self = side_self();
  if (self ? self->space || !vm_boot : front_space != 0)
    return -1; /* on already */
  /* 4e: only MXOS's swap file (swap.c attaches it when its device is
     there); the one the program names is not used */
  /* with a swap file (its own or MXOS's) its VM is the size it asks for,
     128 MiB if it does not say; without one, the first space's (the frames;
     4e: the frames) */
  struct vm_space *s =
      mx__vm_space_new(vm_boot || !c->swap[0] ? c->size : c->size ? c->size : 128u << 20);
  if (!s)
    return -1;
  mx__vm_space_limit(s, c->frames); /* its frames: at most what it asks for */
  /* still beside? Its starter may have given it the front meanwhile
     (mxlink's execee gives it at once, mx_front_give after mx_proc_spawn):
     exec_front_switch then took its record with no space in it, and the
     space went into a record that was freed, front_space stayed 0, and the
     space was never freed at its end (the PS2's table of spaces full after
     four host runs). Its threads' from here (ptab: kproc.c), with
     interrupts off: as the front's or as the side's, never between. */
  int was = mx_di();
  int beside = 0;
  for (int i = 0; self && i < npark; i++)
    beside |= parks[i] == self && self->proc == me && self->beside;
  ptab_space(me, mx__vm_space_id(s));
  if (beside) {
    self->space = s;
    vm_kept++;
    mx_irq_restore(was);
    kproc_side_space(self->side_rec, s);
    return 0;
  }
  if (front_space) { /* front now, and its space made meanwhile: cannot be */
    ptab_space(me, mx__vm_space_id(front_space));
    mx_irq_restore(was);
    mx__vm_space_free(s);
    return -1;
  }
  mx__vm_space_switch(s); /* live at once */
  front_space = s;
  core_vm = 1; /* given the front before this (core_vm from its record's space: 0) */
  mx_irq_restore(was);
  for (int i = 0; i < npark; i++) /* those below it: their fast parts pages now */
    if (parks[i]->split_due) {
      parks[i]->split_due = 0;
      core_split(parks[i]);
    }
  /* its swap file, if the VM has none yet (the one that turned it on) */
  if (!vm_boot && mx__vm_swap_open(c->swap) < 0) {
    kvm_front_gone();
    return -1;
  }
  /* its writer thread (clean_frames), which mx_vm_init starts only for the
     program that turns the VM on: started here it would be this program's
     and end with it, so it is given to the process that has the VM's lock
     (the one the VM ends with) */
  int ids[3];
  if (mx__vm_writer(c->clean_frames, ids)) {
    int owner = ksched_sema_proc(ids[2]);
    if (owner >= 0) {
      ksched_set_proc(ids[0], owner);
      ksched_set_sema_proc(ids[1], owner);
    }
  }
  return 0;
}
static void kvm_shutdown(void) {
  /* a process beside that ends (step 4c): its space goes in its end
     (exec_side_ended), the front's VM stays */
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  if (me > 0 && me != end_proc_front() && kproc_is_side(me))
    return;
  if (VM_KEPT) {
    kvm_front_gone(); /* the VM goes on, the others' */
    return;
  }
  /* the last with VM: its pinned core back first (its space was not the
     first when the one that turned the VM on ended before it, step 4c) */
  if (core_pin)
    mx__vm_frames_give(core_pin, core_pin_bytes);
  core_pin = 0, core_pin_bytes = 0, front_space = 0;
  mx__vm_shutdown();
}

/* mx OS plan 4e: the VM at the kernel's boot, after the IOP is up (its
   swap file; the IOP modules were read to the programs' memory, free now).
   The frames are all memory up to the kernel: from 1 MiB while the BIOS is
   used, else (mx OS plan step 4a, part 3) the BIOS's memory too, but the
   vectors' first page and the frame of the host's commands (cmd.c: mxlink's
   IOP module writes them at 0xFF800). The tables are in the kernel's last
   64 KiB (resident.ld: __mx_tables).
   0, or -1: programs are placed as before. */
int mx__vm_boot(u32 phys_lo, u32 phys_hi, int prio);
int mx__vm_frame_reserve(u32 phys);
int mx__vm_refill_hist(struct mx_vm_hot *out, int max);
const void *mx__vm_map_file_flags(const char *path, u32 *size, u32 flags);
int mx__vm_clean(void);
static u32 frames_lo = LOW;
void mx__heap_range(void *lo, void *hi);
extern const char *mx__loader_swap;
int kvm_boot(void) {
  if (!exec_resident())
    return -1;
  extern char __mx_tables[];
  u32 top = MX_KERNEL_HI, tables = (u32)(uintptr_t)__mx_tables;
  mx__heap_range((void *)(uintptr_t)(top - tables), (void *)(uintptr_t)top);
  frames_lo = kirq_bios_gone() ? KIRQ_BIOS_LO : LOW;
  if (mx__vm_boot(frames_lo, MX_KERNEL_LO, 1) < 0)
    return -1;
  if (frames_lo < LOW && mx__vm_frame_reserve(0x000FF800u) < 0)
    con_log(CON_RED, "the frame of the host's commands could not be kept out of the VM");
  vm_boot = 1;
  boot_space = mx__vm_space_now();
  return 0; /* its swap file: swap.c */
}
int kvm_on(void) { return vm_boot; }
/* the kernel replaced, or restarted: the BIOS's TLB and handlers back (the
   restart's start makes the VM again) */
void kvm_off(void) {
  if (!vm_boot)
    return;
  mx__vm_shutdown();
  mx__vm_swap_close();
  vm_boot = 0, boot_space = 0;
}
/* the kernel's restart (main.c): the BIOS's TLB and handlers back before its
   data is set back (the swap file: the boot's IOP cleanup closes it) */
void kvm_restart(void) {
  if (vm_boot)
    mx__vm_shutdown();
}

/* the program's core heap (maxsdk's src/vm/heap.c, the kernel's copy) */
void *mx__phys_alloc(u32 bytes, u32 align);
void mx__phys_free(void *p);

static u32 mem_top(void) {
  return npark ? park.core_phys : MX_KERNEL_LO;
}
int exec_parked(void) { return npark; }
/* step 4d: the shell's process when it waits, is paused or runs beside
   (mx_proc_spawn) the one in front, else 0; and whether proc is one that waits or is paused (not a service),
   so that the command thread can bring it in front */
int exec_shell_parked(void) {
  for (int i = npark - 1; i >= 0; i--)
    if (parks[i]->shell && !parks[i]->service)
      return parks[i]->proc;
  return 0;
}
int exec_proc_parked(int proc) {
  for (int i = 0; proc > 0 && i < npark; i++)
    if (parks[i]->proc == proc)
      return 1;
  return 0;
}
/* the program a parked one started (proc_spawn, proc_wait; kernel version
   14): its process once it runs, and the last one's end */
/* before a start: its process, or -1, comes in park.child (exec_park_started,
   exec_park_start_failed); a failed start's -1 is not the next one's */
/* the caller's own (a thread of a parked program: the service's may ask
   after the one above it parked too), else the last */
static struct park_slot *own_park(void) {
  int proc = ksched_thread_proc(mx_bios_get_thread_id());
  for (int i = npark - 1; i >= 0; i--)
    if (parks[i]->proc == proc)
      return parks[i];
  return &park;
}
void exec_park_wait_set(void) {
  struct park_slot *q = own_park();
  q->waiter = mx_bios_get_thread_id();
  q->child = 0; /* this start's (kernel version 61: an earlier one's may have ended beside) */
}
void exec_park_wait_clear(void) {
  int was = mx_di();
  struct park_slot *q = own_park();
  if (q->waiter == mx_bios_get_thread_id())
    q->waiter = 0;
  mx_irq_restore(was);
}
int exec_park_child(void) { return npark ? own_park()->child : 0; }
/* the command thread, the program started */
/* mx OS plan step 6, part 5: the fast part of a parked program's core (one
   that waits or runs beside) becomes pages of its space (maxsdk's vm.c,
   mx__vm_core_split), which the one in front may have when it needs the
   frames; in the command thread, once the core's TLB entries are another's
   (the next program's mapped). Its thread stacks and this record stay. Its
   calls answered first: the IOP writes the answer where its buffer was. */
int mx__vm_core_split(struct vm_space *s, u32 va, u32 bytes, u32 phys, const u32 *keep, int nkeep);
void mx__vm_core_join(struct vm_space *s);
int mx__sif_sleeper_tid(int i);
static int calls_of(int proc) {
  int n = 0;
  for (int i = 0; i < 8; i++) {
    int tid = mx__sif_sleeper_tid(i);
    n += tid > 0 && ksched_thread_proc(tid) == proc;
  }
  return n;
}
/* a process's threads held (ksched_proc_hold), but never while one of them
   has the VM's lock: core_join takes it, and would wait for ever (that
   thread, in a fault of its own, runs on once it is let go). Nor while one
   has the file server's (kernel version 63: a thread beside held in the
   middle of its mx_printf, and the command thread's next log line, or
   another program's page from its file, waited for ever; k46_spawnloop) */
int mx__vm_lock_holder(void);
int mx__fio_owner(void);
static void proc_hold(int proc) {
  for (;;) {
    ksched_proc_hold(proc, 1);
    int o = mx__vm_lock_holder(), f = mx__fio_owner();
    if ((!o || ksched_thread_proc(o) != proc) && (f <= 0 || ksched_thread_proc(f) != proc))
      return;
    ksched_proc_hold(proc, 0);
    mx_sleep_us(1000);
  }
}
static void core_split(struct park_slot *q) {
  if (!q->space || q->split || q->core_fast >= q->core_end || !q->proc)
    return;
  for (int w = 0; w < 1000 && calls_of(q->proc); w++)
    mx_sleep_us(1000);
  if (calls_of(q->proc))
    return; /* still waits for the IOP: whole */
  /* beside: its threads held while its core becomes pages, as at
     core_join (one that ran meanwhile would find its pages half made) */
  if (q->beside)
    proc_hold(q->proc);
  static u32 keep[2 * 25];
  int n = ksched_proc_stacks(q->proc, keep, 25);

  int r = mx__vm_core_split(q->space, q->core_fast, q->core_end - q->core_fast,
                            q->core_phys + (q->core_fast - LOW), keep, n);
  if (q->beside)
    ksched_proc_hold(q->proc, 0);
  if (r < 0)
    return;
  q->split = 1;
  if (q->beside)
    kproc_side_split(q->side_rec, q->core_fast);
  ptab_split(q->proc, 1);
  con_debug("  process %d: its core's fast part (%u KiB) as pages, %d stacks kept", q->proc,
          (q->core_end - q->core_fast) >> 10, n);
}
/* back in front: its fast part whole again where it was, before its core
   is mapped and its state read */
static void core_join(struct park_slot *q) {
  if (!q->split)
    return;
  u32 t0 = mx_count();
  mx__vm_core_join(q->space);
  q->split = 0;

  con_debug("  process %d: its core whole again (%u us)", q->proc, (mx_count() - t0) / (MX_EE_HZ / 1000000));
  kproc_side_split(q->side_rec, 0);
  ptab_split(q->proc, 0);
}

void exec_park_started(void) {
  park.child = end_proc_front();
  if (park.waiter)
    mx_bios_wakeup_thread(park.waiter);
  park.split_due = 1; /* at the next program's kvm_init: its space live, not this one's */
}

/* ---- a service (kernel version 18): it stays beside each program in front -- */

/* the program in front was started by the service (none waits above it) */
int exec_park_service(void) { return npark && park.service; }
/* the caller is a service (kernel version 62: the role from the boot's
   configuration, in front or beside) */
int exec_service_caller(void) { return ptab_is_service(ksched_thread_proc(mx_bios_get_thread_id())); }
/* the command thread: the service's program did not start */
void exec_park_start_failed(void) {
  park.child = -1;
  if (park.waiter)
    mx_bios_wakeup_thread(park.waiter);
}
/* the command thread: the program in front ended and the front is free
   (kernel version 61, mx OS plan step 9, part 3c1): those beside it go on;
   the one that started it, waiting for it, is woken */
void exec_front_ended(int ended, int status) {
  kvm_front_gone(); /* also when it did not end by its mx_exit (a kill, a crash) */
  (void)status;
  /* its END: main.c's end_told, to its parent */
  for (int i = 0; i < npark; i++)
    if (parks[i]->child == ended) {
      parks[i]->child = 0;
      if (parks[i]->waiter)
        mx_bios_wakeup_thread(parks[i]->waiter);
    }
}
/* one beside, not a service, runs (it may claim the free front) */
int exec_beside_others(void) {
  for (int i = 0; i < npark; i++)
    if (parks[i]->beside && !parks[i]->service)
      return 1;
  return 0;
}
/* the service's process, else 0 */
int exec_service_proc(void) {
  for (int i = 0; i < npark; i++)
    if (parks[i]->service)
      return parks[i]->proc;
  return 0;
}
/* 1: ended, its status in *status; 0: it runs (nohang); -1: not a program
   this one started. Kernel version 61: by the table alone, wherever the
   caller is (in front, beside); its end wakes it (ptab_wait_wake), and it is
   ended for this call only once the kernel is done with it (before, the host
   link's start right after its kill of the shell ran into the shell's end) */
int kproc_wait(int id, int *status, int nohang) {
  int me = ksched_thread_proc(mx_bios_get_thread_id());
  if (id <= 0 || (me > 0 && ptab_parent(id) != me && ptab_alive(id)))
    return -1;
  for (;;) {
    int was = mx_di();
    int r = ptab_status(id, status);
    if (r == 1 && !ptab_done(id))
      r = 0; /* ended, the kernel still cleans up after it (a start now froze the EE) */
    if (r == 0 && !nohang)
      ptab_wait_set(id, mx_bios_get_thread_id());
    mx_irq_restore(was);
    if (r == 1)
      ptab_reap(id); /* its parent has it: no longer a zombie */
    if (r != 0 || nohang)
      return r;
    mx_bios_sleep_thread();
  }
}

int kproc_list(struct mx_proc_info *p, int max) { return ptab_list(p, max); }
int kproc_self(void) { return ksched_thread_proc(mx_bios_get_thread_id()); }
int exec_park_done(void) { return park_done; }
volatile int *exec_park_done_flag(void) { return &park_done; }
int exec_park_status(void) { return park_status; }

/* in the program's thread: 0, it waits now; -1, it cannot. beside (step
   2e-2, kproc.c): its other threads go on beside the other program, its
   core's TLB entries kept. */
char *exec_park_path(void) { return park.path; }

int exec_park(int beside) {
  /* one without VM waits above another only beside: it crashed at once
     (its stack in the next one's core) and takes the restart's way; one
     with VM waits above a service as alone (its core pinned frames) */
  /* the VM at the boot: its state is no program's (end_state_save) */
  if (npark == MAX_PARK || (npark && !beside && !core_vm) || !core_moved || !on_libmxk ||
      !end_tables_known() || !vm_boot)
    return -1;
  struct park_slot *q = rec_new();
  if (!q)
    return -1;
  if (end_park(mx_bios_get_thread_id(), beside, q->end_rec) < 0) {
    rec_free(q->blk);
    return -1;
  }
  q->tid = user_tid, q->shell = shell, q->beside = beside;
  pad_watch_quiet();
  q->pad_closes = pads_closed();
  /* its VM stays: not saved or set back with the rest (end.c) */
  /* its own from the process table (kernel version 67): not the live one (the
     kernel's in the command thread), nor only when core_vm (0 for one given the
     front before its start-up made its space: its space left at its end) */
  q->space = mx_vm_active() ? own_space(end_proc_front()) : 0;
  vm_kept += q->space != 0;
  front_space = 0;
  q->core_pin = core_pin, q->core_pin_bytes = core_pin_bytes;
  core_pin = 0, core_pin_bytes = 0;
  q->proc = end_proc_front();
  ptab_state(q->proc, beside ? MX_PROC_BESIDE : MX_PROC_WAITING);
  q->asid = mx__asid, q->core_off = mx__core_off, q->core_end = core_end;
  q->core_phys = core_phys, q->frames_hi = frames_hi, q->core_slots = core_slots;
  q->core_fast = core_fast, q->split = 0, q->split_due = 0;
  q->largs = largs;
  end_state_save(q->state);
  park_done = 0, q->waiter = 0, q->child = 0, q->service = ptab_is_service(q->proc);
  q->on = 1;
  int was = mx_di();
  parks[npark] = q;
  npark++;
  mx_irq_restore(was);
  /* the next program starts with the kernel's state as linked; beside, it
     goes on with its own part of it (kproc_side_begin) */
  if (beside) {
    kproc_side_begin(q->side_rec, ksched_thread_proc(mx_bios_get_thread_id()), q->state, core_end,
                     q->space);
  } else
    end_reset_state();
  user_tid = 0, shell = 0, on_libmxk = 0, core_moved = 0;
  return 0;
}

/* in the command thread, the other ended (or did not start: status -1): the
   one it was started by is in front again */
/* end 0 (kernel version 61): not after an end, the front was free (a claim) */
void exec_unpark(int status, int end) {
  int ended = end_proc_front(); /* before its state is the other's */
  if (end) {
    kperf_end(ended); /* its samples, before its end is told */
    kvm_front_gone();
  }
  /* beside: its threads held until it is in front again, before its core
     is whole again (core_join moves its pages back to their frames: a
     thread of it that ran meanwhile touched them half moved, and
     k94_coreout's hung on the PS2 now and then) */
  int side = 0;
  if (park.beside) {
    side = park.proc;
    proc_hold(side);
    kproc_side_end(park.side_rec);
  }
  core_join(&park);
  mx__asid_set(park.asid);
  mx__core_off = park.core_off;
  int n = tlb_core_map(park.core_end, park.core_off);
  if (n >= 0)
    mx__vm_tlb_fix();
  core_slots = n < 0 ? 0 : (u32)n;
  if (n < 0) {
    /* cannot be: it was mapped so before */
    mx__core_off = 0;
    mxlink_restart();
  }
  end_state_load(park.state);
  if (park.pad_closes != pads_closed())
    mx__pad_forget(); /* its ports were closed: its next mx_pad_init opens them */
  pad_watch_quiet();
  user_tid = park.tid, shell = park.shell, on_libmxk = 1, core_moved = 1;
  core_vm = park.space != 0;
  core_end = park.core_end, core_phys = park.core_phys, frames_hi = park.frames_hi;
  core_fast = park.core_fast;
  largs = park.largs;
  /* its address space in front again */
  if (park.space) {
    int was = mx_di();
    mx__vm_space_switch(park.space);
    front_space = park.space;
    mx_irq_restore(was);
    vm_kept--;
    if (!VM_KEPT)
      front_space = 0; /* the VM is its alone again */
  }
  core_pin = park.core_pin, core_pin_bytes = park.core_pin_bytes;
  if (park.vu_kept) /* paused by another's mx_proc_front (step 4d) */
    kproc_vu_load(park.side_rec);
  /* its video mode and display, which the one that ended may have changed
     (its state above is this one's again: what it last set): a parent in
     1080i got its child's 480i back, and its beam racing's strip lines
     never came (k74_hireslost) */
  home_video_again();
  if (!park.beside)
    end_unpark(park.end_rec);
  else
    end_unpark_beside(park.end_rec);
  park.on = 0;
  int waiter = park.waiter, beside = park.beside;
  ptab_state(park.proc, MX_PROC_FRONT);
  void *blk = park.blk;
  int was = mx_di();
  npark--; /* park is another slot from here (a service's, below it) */
  mx_irq_restore(was);
  rec_free(blk);
  if (end) {
    park_status = status;
    park_done = 1;
  }
  /* its END: main.c's end_told, to its parent (step 9, part 2) */
  (void)ended;
  if (side)
    ksched_proc_hold(side, 0);
  if (waiter && end) {
    if (!beside) /* its thread held itself (main.c, launch) */
      ksched_proc_hold(ksched_thread_proc(waiter), 0);
    mx_bios_wakeup_thread(waiter);
  }
}

/* A process beside the one in front ended alone (step 4c), in the command
   thread: its threads and what it made by its tag gone, its VM space and
   pinned core back to the VM, its slot out. Its core (a run of physical
   memory below the others' when not VM frames) stays unused until those
   above it end. 0, or -1 when proc is not one beside. */
int exec_side_ended(int proc) {
  int j = -1;
  for (int i = 0; i < npark; i++)
    if (parks[i]->proc == proc && parks[i]->beside)
      j = i;
  if (j < 0)
    return -1;
  /* its threads held, none with the VM's lock (a kill: they ran on) */
  proc_hold(proc);
  struct park_slot *q = parks[j];
  struct vm_space *space = q->space;
  void *pin = q->core_pin;
  u32 pin_bytes = q->core_pin_bytes;
  int service = q->service;
  for (int i = 0; i < npark; i++)
    if (parks[i]->child == proc)
      parks[i]->child = 0; /* its starter's record of it (it ended beside) */
  kproc_side_remove(q->side_rec);
  end_side_off(proc);
  int was = mx_di();
  for (int k = j; k + 1 < npark; k++)
    parks[k] = parks[k + 1];
  npark--;
  mx_irq_restore(was);
  rec_free(q->blk);
  if (space) {
    kvm_space_drop(space); /* not its threads' from here (held, but ksched_pick still looks) */
    vm_kept--;
  }
  if (pin)
    mx__vm_frames_give(pin, pin_bytes);
  return service;
}

/* Step 4d, in the command thread (the front's space and kernel state live):
   process proc (waiting or beside, not the service) in front; the one in
   front paused, as if it waited for it: its record in its own heap, its
   handlers out, all its threads suspended (end_park with the command thread
   as self), on top of the list, so that it is in front again when proc
   ends. 0, or -1. */
/* keep (kernel version 58, mx_front_give): the one in front goes on beside
   (its threads running, as one that started another beside it), not paused */
int exec_front_switch(int proc, char *path, int keep) {
  int j = -1;
  for (int i = 0; i < npark; i++)
    if (parks[i]->proc == proc)
      j = i;
  if (j < 0 || !user_tid || !core_moved || !on_libmxk || !end_tables_known() || !vm_boot) {
    con_log(CON_GREY, "front switch to %d refused: parked %d, thread %d, core moved %d, libmxk %d, tables %d, VM %d",
            proc, j, user_tid, core_moved, on_libmxk, end_tables_known(), vm_boot);
    return -1;
  }
  /* both held for the whole switch (kernel version 66: the threads of all
     processes ordered by their priority alone): the one coming, beside,
     before its record leaves the list (a thread of it woken meanwhile ran
     in the front's half-made space: side_of found it no longer), and the
     one going when it goes on beside (its other threads would run while
     its state is saved and its side made). Never while one of their threads
     has the VM's or the file server's lock (proc_hold). */
  int going = end_proc_front(), in_held = parks[j]->beside, out_held = keep && going > 0;
  if (in_held)
    proc_hold(proc);
  if (out_held)
    proc_hold(going);
  /* one beside that ended meanwhile (its thread in mxlink_return, its end
     beside not yet done: side_end_now) does not come in front: its end
     goes on as one beside */
  if (!ptab_alive(proc) || side_end_pending() == proc) {
    if (in_held)
      ksched_proc_hold(proc, 0);
    if (out_held)
      ksched_proc_hold(going, 0);
    con_log(CON_GREY, "front switch to %d refused: it ends", proc);
    return -1;
  }
  /* the one in front waits */
  struct park_slot *q = rec_new();
  if (!q || end_park(mx_bios_get_thread_id(), keep, q->end_rec) < 0) {
    con_log(CON_GREY, "front switch to %d refused: %s", proc, q ? "the one in front not parked" : "no park record");
    if (q)
      rec_free(q->blk);
    if (in_held)
      ksched_proc_hold(proc, 0);
    if (out_held)
      ksched_proc_hold(going, 0);
    return -1;
  }
  struct park_slot *t = parks[j];
  int was = mx_di();
  for (int k = j; k + 1 < npark; k++)
    parks[k] = parks[k + 1];
  parks[npark - 1] = q;
  mx_irq_restore(was);
  q->tid = user_tid, q->shell = shell, q->beside = keep;
  q->pad_closes = pads_closed();
  /* its own from the process table (kernel version 67): not the live one (the
     kernel's in the command thread), nor only when core_vm (0 for one given the
     front before its start-up made its space: its space left at its end) */
  q->space = mx_vm_active() ? own_space(end_proc_front()) : 0;
  vm_kept += q->space != 0;
  q->core_pin = core_pin, q->core_pin_bytes = core_pin_bytes;
  q->proc = end_proc_front();
  q->service = ptab_is_service(q->proc); /* as exec_park's (a service that gave the front) */
  ptab_state(q->proc, keep ? MX_PROC_BESIDE : MX_PROC_WAITING);
  q->asid = mx__asid, q->core_off = mx__core_off, q->core_end = core_end;
  q->core_phys = core_phys, q->frames_hi = frames_hi, q->core_slots = core_slots;
  q->core_fast = core_fast, q->split = 0;
  q->largs = largs;
  end_state_save(q->state);
  if (keep) {
    /* beside from now, as exec_park's: its part of the state its own, its
       VU0 registers kept with it (switch_to) */
    kproc_side_begin_cmd(q->side_rec, q->proc, q->state, core_end, q->space);
  } else {
    kproc_vu_save(q->side_rec);
    q->vu_kept = 1;
  }
  memcpy(q->path, path, sizeof q->path);
  q->on = 1;
  /* proc in front: as exec_unpark, without the end of a child; beside, its
     threads held (above) while its core is made whole again and until it
     is in front */
  core_join(t); /* before its record and state are read */
  if (t->beside)
    kproc_side_front(t->side_rec);
  mx__asid_set(t->asid);
  mx__core_off = t->core_off;
  int n = tlb_core_map(t->core_end, t->core_off);
  if (n >= 0)
    mx__vm_tlb_fix();
  core_slots = n < 0 ? 0 : (u32)n;
  if (n < 0) {
    mx__core_off = 0;
    mxlink_restart();
  }
  end_state_load(t->state);
  /* its ports: open as it left them, unless a program's end closed them
     meanwhile (step 4d: the home button's game reads its pad again) */
  if (t->pad_closes != pads_closed())
    mx__pad_forget();
  user_tid = t->tid, shell = t->shell, on_libmxk = 1, core_moved = 1;
  core_vm = t->space != 0;
  core_end = t->core_end, core_phys = t->core_phys, frames_hi = t->frames_hi;
  core_fast = t->core_fast;
  largs = t->largs;
  front_space = 0;
  if (t->space) {
    int was = mx_di();
    mx__vm_space_switch(t->space);
    front_space = t->space;
    mx_irq_restore(was);
    vm_kept--;
  }
  core_pin = t->core_pin, core_pin_bytes = t->core_pin_bytes;
  if (t->vu_kept)
    kproc_vu_load(t->side_rec);
  home_video_again(); /* its video mode, which the other may have changed */
  pad_watch_quiet();
  if (t->beside)
    end_unpark_beside(t->end_rec);
  else
    end_unpark(t->end_rec);
  ptab_state(proc, MX_PROC_FRONT);
  memcpy(path, t->path, sizeof t->path);
  rec_free(t->blk);
  if (in_held)
    ksched_proc_hold(proc, 0);
  if (out_held)
    ksched_proc_hold(going, 0);
  core_split(q); /* the paused one's entries and space are another's now: its fast part pages */
  return 0;
}

/* The front was free (kernel version 61, mx OS plan step 9, part 3c1): proc,
   beside or paused, to the top of the list, where exec_unpark takes it; -1
   when it is not there (a service never comes in front). */
int exec_park_top(int proc) {
  int j = -1;
  for (int i = 0; proc > 0 && i < npark; i++)
    if (parks[i]->proc == proc)
      j = i;
  if (j < 0 || user_tid)
    return -1;
  struct park_slot *t = parks[j];
  int was = mx_di();
  for (int k = j; k + 1 < npark; k++)
    parks[k] = parks[k + 1];
  parks[npark - 1] = t;
  mx_irq_restore(was);
  return 0;
}
/* the one in front gave the front up (exec_park(1) in its thread): its fast
   part becomes pages at the next program's start */
void exec_park_released(void) { park.split_due = 1; }

/* a program ended: nothing of it is kept here (each park's record is
   freed when it is in front again or ends) */
void exec_park_forget(void) {}

/* the other takes all memory: the waiting one ends with it. Only one that
   waits alone: one above a service cannot give the service's memory */
int exec_park_drop(void) {
  if (npark != 1 || vm_kept)
    return -1;
  if (park.beside)
    kproc_side_end(park.side_rec); /* held: its threads end with the other's */
  end_drop(park.end_rec);
  ptab_end(park.proc, -1); /* it ends with the other */
  ptab_wait_wake(park.proc);
  park.on = 0;
  park.state = 0;
  void *blk = park.blk;
  int was = mx_di();
  npark = 0;
  mx_irq_restore(was);
  rec_free(blk);
  return 0;
}

static int fail(int fd, const char *path, const char *what) {
  if (core_moved) {
    core_moved = 0;
    tlb_back();
  }
  if (fd >= 0)
    mx_fio_close(fd);
  con_log(CON_RED, "%s: %s", path, what);
  return -1;
}

/* argv from ps2link's packet: argc strings one after the other */
static void set_args_in(struct mx_args *a, int argc, const char *args, u32 len);
static void set_args(int argc, const char *args, u32 len) { set_args_in(&largs.args, argc, args, len); }
static void set_args_in(struct mx_args *a, int argc, const char *args, u32 len) {
  if (len > sizeof a->payload)
    len = sizeof a->payload;
  memcpy(a->payload, args, len);
  a->payload[sizeof a->payload - 1] = 0;
  if (argc > MX_MAX_ARGS)
    argc = MX_MAX_ARGS;
  u32 t = 0;
  int i = 0;
  while (i < argc && t < sizeof a->payload) {
    a->argv[i++] = &a->payload[t];
    t += strlen(&a->payload[t]) + 1;
  }
  a->argc = i;
}

static const char *next_swap;
void exec_swap(const char *swap) { next_swap = swap; }
/* the next start in the background (kernel version 59, mx_proc_spawn_bg) */
static int next_bg;
void exec_bg(int bg) { next_bg = bg; }
/* the process that starts the next program (main.c's launch); 0: the kernel */
static int next_parent;
void exec_parent(int proc) { next_parent = proc; }
/* the next program is the boot's service (kernel version 62: a role only) */
static int next_service;
void exec_service_next(void) { next_service = 1; }
/* the working directory of the next start (kernel version 40): a program's
   start by another (main.c's launch: the dir it gave, else its own); ""
   for the kernel's own starts and the host's: the ELF's directory */
static char next_dir[MX_FIO_CWD_MAX];
void exec_dir(const char *dir) {
  u32 n = dir ? (u32)strlen(dir) : 0;
  if (n >= sizeof next_dir)
    n = 0;
  memcpy(next_dir, dir, n);
  next_dir[n] = 0;
}

void mx__sif_waits(u32 out[4]);
void mx__exception_vector(void);
extern u32 mx__text_lo, mx__text_hi;
extern const char *mx__loader_swap;
void mx__fio_dir_of(const char *path, char *out);

/* a libmxk program's text for its crash report (mx_exception_init) */
static const char **program_note;
const char *const *exec_note(void) { return program_note; }
/* Called by every libmxk program: its SIF is the kernel's, so the kernel's
   reports may go to the tty too. note: 0, the VM being the kernel's (a
   program of version 3 has its own). With the kernel's VM on, the kernel's
   exception handlers stay as they are (set at its boot, the VM's in front):
   setting them again here had a moment, with interrupts on, in which a TLB
   miss of any process went to the crash report in place of the VM (a
   program started beside hung the PS2 now and then, or ended the shell). */
static void exception_setup(const char **note) {
  if (!side_self()) /* the front's crash report: not one beside's (version 67) */
    program_note = note;
  if (!VM_KEPT)
    mx_exception_init();
  mx_debug_sinks(MX_SINK_SIO | MX_SINK_TTY);
}

static void kernel_program(void *heap_lo, void *heap_hi, void *vm_lo, void *vm_hi) {
  /* kernel version 67: started beside, its core heap to its core's end
     (its own state is live in its thread) */
  struct park_slot *self = side_self();
  if (self) {
    mx__heap_range(heap_lo, (void *)(uintptr_t)self->core_end);
    mx__vm_image_range(vm_lo, vm_hi);
    return;
  }
  on_libmxk = 1;
  /* the swap file's size (plan 3c), before the program's mx_vm_init */
  u32 swap_bytes = 0;
  if (!VM_KEPT && kswap_path(&swap_bytes))
    mx__vm_swap_size(swap_bytes);
  if (core_moved) {
    /* its ASID and core run since the load: the core heap ends with the
       run, the frames are below it */
    mx__heap_range(heap_lo, (void *)(uintptr_t)core_end);
    if (!VM_KEPT) /* else the frames are the VM's already, its core among them */
      mx__vm_frames(LOW, frames_hi);
  } else {
    mx__asid_set(asid_new());
    mx__heap_range(heap_lo, heap_hi);
  }
  mx__vm_image_range(vm_lo, vm_hi);
}

static void kernel_heaps(struct mx_heap *h[3]) {
  h[0] = mx_heap_pinned, h[1] = mx_heap_stream, h[2] = mx_heap_paged;
}

static int kmem_read(u32 phys, void *to, u32 n) { return kmem_copy(phys, to, n, 0); }
static int kmem_write(u32 phys, const void *from, u32 n) {
  return kmem_copy(phys, (void *)(uintptr_t)from, n, 1);
}

/* the kernel's services for libmxk (<mx/kernel.h>) */
static const char *program_swap;
static const char *kernel_swap(void) { return program_swap; }
static const struct mxk_services kernel = {
    .magic = MX_KERNEL_MAGIC,
    .version = MX_KERNEL_VERSION,
    .size = sizeof kernel,
    .exit = mxlink_return,
    .launch = mxlink_launch,
    .swap = kernel_swap,
    .sif_bind_tries = mx_sif_bind_tries,
    .sif_bound = mx_sif_bound,
    .sif_call = mx__sif_call,
    .sif_call_async = mx_sif_call_async,
    .sif_wait = mx_sif_wait,
    .sif_serve = mx_sif_serve,
    .iop_read = mx_iop_read,
    .iop_reset = mx_iop_reset,
    .sif_waits = mx__sif_waits,
    .exception_vector = mx__exception_vector,
    .exception_setup = exception_setup,
    .crash = mxlink_crash,
    .program = kernel_program,
    .heaps = kernel_heaps,
    .mx__core_fault = mx__core_fault,
    .mx__paddr_fault = mx__paddr_fault,
    .mx_tty_write = klog_tty_write,
#define MXK_ENTRY(ret, name, params, args) .name = name,
    MXK_CALLS(MXK_ENTRY)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"
    /* VM programs side by side (phase 3a): through the kernel's own */
    .mx_vm_init = kvm_init,
    .mx__vm_shutdown = kvm_shutdown,
#pragma clang diagnostic pop
    .fio_ending = mx__fio_ending,
    .pad_init = pad_init,
    .pad_read = pad_read,
    .gs_display = home_gs_display,
    .gs_mode = home_gs_mode,
    .crtc_set = kvideo_crtc_set,
    .iop_write = mx__iop_write_phys,
    .board_offset = kvideo_board_offset,
    .home_wanted = home_wanted,
    .home_run = home_run,
    .irq_tables = end_irq_tables,
    .kthreads = &ksched_kthreads,
    .pad_rumble = pad_rumble,
    .launch_beside = mxlink_launch_beside,
    .proc_self = kproc_self,
    .proc_list = kproc_list,
    .port_create = kmsg_port_create,
    .port_find = kmsg_port_find,
    .port_delete = kmsg_port_delete,
    .msg_send = kmsg_send,
    .msg_receive = kmsg_receive,
    .msg_reply = kmsg_reply,
    .proc_spawn = kproc_spawn,
    .proc_wait = kproc_wait,
    .proc_kill = kproc_kill,
    .proc_front = kproc_front,
    .proc_shell = kproc_shell,
    .dev_list = kdev_list,
    .dev_gen = kdev_gen,
    .dev_eject = kdev_eject,
    .swap_set = kswap_set,
    .swap_info = kswap_info,
    .notify = knotify,
    .notify_read = knotify_read,
    .notify_seq = knotify_seq,
    .setting_get = ksetting_get,
    .setting_set = ksetting_set_shell,
    .setting_list = ksetting_list,
    .setting_seq = ksetting_seq,
    .pad_info = kpad_info,
    .pad_disconnect = kpad_disconnect,
    .pad_pair = kpad_pair,
    .pad_pair_state = kpad_pair_state,
    .pad_paired = kpad_paired,
    .pad_forget = kpad_forget,
    .pad_gen = kpad_gen,
    .time_now = ktime_now,
    .time_set = ktime_set,
    .net_status = knet_status,
    .home_picture_set = kpic_set,
    .home_picture = kpic_get,
    .home_picture_read = kpic_read,
    .front_wait = kproc_front_wait,
    .gfx_gen = end_gfx_gen,
    .proc_in_front = kproc_in_front,
    .proc_event_mask = kmsg_event_mask,
    .perf_start = kperf_start,
    .perf_stop = kperf_stop,
    .front_give = kproc_front_give,
    .proc_spawn_bg = kproc_spawn_bg,
    .proc_main = kproc_main,
    .front_manager = kproc_front_manager,
    .front_take = kproc_front_take,
    .front_claim = kproc_front_claim,
    .front_release = kproc_front_release,
    .vm_refill_hist = mx__vm_refill_hist,
    .vm_map_file_flags = mx__vm_map_file_flags,
    .proc_memory = ptab_memory,
    .fio_chdir = mx_fio_chdir,
    .fio_getcwd = mx_fio_getcwd,
    .proc_spawn_in = kproc_spawn_in,
    .vm_clean = mx__vm_clean,
    .sleep_us = mx_sleep_us,
    .proc_events = kmsg_events,
    .log_read = klog_read,
    .iop_channel = kmsg_iop_channel,
    .proc_service = kproc_service,
    .timer_add = mx_timer_add,
    .timer_remove = mx_timer_remove,
    .timer_claim = mx_timer_claim,
    .timer_release = mx_timer_release,
    .timer_epc = mx_timer_epc,
    .phys_read = kmem_read,
    .phys_write = kmem_write,
    .video_set = kvideo_video_set_prog,
    .osd_load = kosd_load,
    .osd_frame = kosd_frame,
    .osd_ready = kosd_ready,
    .osd_loaded = kosd_loaded,
    .osd_view = kosd_view,
    .osd_screen = kosd_screen,
};

/* Another kernel in place of this one (mx OS plan 2h-2; before, a new kernel
   was tried as mxkernel-high, a loader started at 0x1E0_0000): its segments
   are read to KREPLACE_STAGE, a table of them and kreplace.S's trampoline go
   to KREPLACE_AT, and ExecPS2 starts the trampoline there with the
   arguments, which copies them over this kernel and starts the new one. */
static int exec_replace(int fd, const char *path, const struct ehdr *eh, const struct phdr *ph) {
  extern char kreplace_tramp[], kreplace_tramp_end[];
  /* the BIOS's mappings, ASID 0: after a program with VM the frames' cached
     entries are gone, and the stage and the trampoline are in frames (a
     replace after k44 crashed so, and the old kernel went on) */
  tlb_restore();
  volatile u32 *t = (volatile u32 *)(uintptr_t)KREPLACE_TABLE;
  u32 n = 0, stage = KREPLACE_STAGE, bytes = 0;
  int gone = kirq_bios_gone();
  for (u32 i = 0; i < eh->phnum; i++) {
    const struct phdr *p = &ph[i];
    if (p->type != PT_LOAD || p->memsz == 0)
      continue;
    if (n == KREPLACE_MAX)
      return fail(fd, path, "too many segments for a kernel");
    if (p->filesz && (mx_fio_lseek(fd, (s32)p->offset, MX_FIO_SEEK_SET) != (int)p->offset ||
                      mx_fio_read(fd, (void *)(uintptr_t)stage, p->filesz) != (int)p->filesz))
      return fail(fd, path, "cannot read a segment");
    t[4 + 4 * n] = p->vaddr, t[5 + 4 * n] = stage, t[6 + 4 * n] = p->filesz;
    t[7 + 4 * n] = p->memsz;
    stage = (stage + p->filesz + 63) & ~63u;
    bytes += p->memsz;
    n++;
  }
  mx_fio_close(fd);
  t[0] = n, t[1] = eh->entry, t[2] = gone ? 0x80000000u : 0, t[3] = 0;
  memcpy((void *)(uintptr_t)KREPLACE_AT, kreplace_tramp, (u32)(kreplace_tramp_end - kreplace_tramp));
  con_log(CON_YELLOW, "  a kernel (%u KiB, entry %08x): it replaces this one", bytes >> 10, eh->entry);
  if (gone) {
    /* no BIOS, so no ExecPS2 (kreplace.h): the trampoline in kernel mode,
       and what this kernel had from the BIOS in a block for the new one */
    extern u32 *mx__sif_sysregs_kept;
    struct kreplace_handoff *h = (struct kreplace_handoff *)(uintptr_t)KREPLACE_HANDOFF;
    memset(h, 0, sizeof *h);
    h->size = sizeof *h;
    h->bios_delta = kirq_bios_delta();
    kvideo_handoff(h, 0);
    if (largs.args.argc > 0 && largs.args.argv[0]) {
      u32 l = strlen(largs.args.argv[0]);
      memcpy(h->path, largs.args.argv[0], l < sizeof h->path ? l : sizeof h->path - 1);
    }
    kirq_sif0_off();
    mx_debug_flush();
    mx_di();
    h->status = mx_status();
    mx__sif_sysregs_kept = h->sysregs;
    mx__sif_dma_give();
    h->magic = KREPLACE_MAGIC;
    mx_dcache_flush_all();
    mx_icache_invalidate_all();
    kirq_handoff(KREPLACE_AT, 1, (u32)(uintptr_t)h->path);
  }
  kirq_off();
  mx_debug_flush();
  tlb_writable();
  mx__sif_dma_give();
  mx_dcache_flush_all();
  mx_icache_invalidate_all();
  mx_bios_exec_ps2((void *)KREPLACE_AT, 0, largs.args.argc, largs.args.argv);
  return fail(-1, path, "ExecPS2 returned");
}

int exec_elf(int argc, const char *args, u32 args_len) {
  if (user_tid) {
    con_log(CON_RED, "a program is running already");
    return -1;
  }
  shell = next_shell;
  next_shell = 0;
  int bg = next_bg;
  next_bg = 0;
  int parent = next_parent, service = next_service;
  next_parent = 0, next_service = 0;
  /* started by a program (kernel version 41): the display off until this one
     sets its own (its mx_display_apply, through gs_display), so the TV does
     not show the starter's last picture while this one loads and fills GS
     memory; not for one in the background, which gives the front back
     before its main (the starter's picture stays) */
  if (parent > 0 && !bg && parent != exec_service_proc())
    MX_R64(MX_GS_PMODE) = MX_SET(GS_PMODE_CRTMD, 1);
  /* in the background (every spawn since kernel version 63) the starter's
     picture stays: the console's lines not over it */
  if (bg && parent > 0)
    con_hide();
  static char dir[MX_FIO_CWD_MAX];
  memcpy(dir, next_dir, sizeof dir);
  next_dir[0] = 0;
  set_args(argc < 1 ? 1 : argc, args, args_len);
  const char *path = largs.args.argv[0];
  if (exec_returns())
    con_log(CON_WHITE, "exec %s (%u returned before, the last with status %d)", path,
            exec_returns(), (int)exec_last_status());
  else
    con_log(CON_WHITE, "exec %s", path);
  /* a hang's report (main.c), with the host listening: its next program */
  if (!strncmp(path, "host:", 5))
    hang_log();

  static struct ehdr eh;
  static struct phdr ph[MAX_PHDRS];
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0)
    return fail(-1, path, "cannot open");
  /* a process table full of the living and of zombies whose status may be
     asked for (step 9, part 3): no start, as Linux's fork */
  if (ksched_active() && !ptab_room())
    return fail(fd, path, "no room in the process table");
  if (mx_fio_read(fd, &eh, sizeof eh) != sizeof eh || eh.ident[0] != 0x7f ||
      eh.ident[1] != 'E' || eh.ident[2] != 'L' || eh.ident[3] != 'F' ||
      eh.machine != 8 /* MIPS */)
    return fail(fd, path, "not a MIPS ELF");
  if (eh.phentsize != sizeof(struct phdr) || eh.phnum == 0 || eh.phnum > MAX_PHDRS)
    return fail(fd, path, "unexpected program headers");
  u32 phbytes = eh.phnum * sizeof(struct phdr);
  if (mx_fio_lseek(fd, (s32)eh.phoff, MX_FIO_SEEK_SET) != (int)eh.phoff ||
      mx_fio_read(fd, ph, phbytes) != (int)phbytes)
    return fail(fd, path, "cannot read the program headers");

  /* check all before loading any: a bad one leaves memory as it was */
  u32 self_start, self_end;
  exec_self(&self_start, &self_end);
  int vm = 0, loader = 0, over_self = 0;
  for (u32 i = 0; i < eh.phnum; i++) {
    const struct phdr *p = &ph[i];
    if (p->type != PT_LOAD || p->memsz == 0)
      continue;
    if (p->vaddr >= MX_VM_BASE && p->vaddr < MX_VM_LIMIT) {
      vm++;
      continue;
    }
    if (p->vaddr >= LOADER_LOW && p->vaddr < LOW)
      loader = 1;
    if (p->filesz > p->memsz || p->vaddr < LOADER_LOW || p->vaddr + p->memsz > TOP ||
        p->vaddr + p->memsz < p->vaddr) {
      con_log(CON_RED, "segment %u at %08x, %u bytes: not in %08x-%08x", i, p->vaddr, p->memsz,
              LOADER_LOW, TOP);
      return fail(fd, path, "a segment is not where the kernel can load it");
    }
    /* not over the kernel itself */
    if (p->vaddr < self_end && p->vaddr + p->memsz > self_start) {
      if (p->vaddr >= MX_KERNEL_LO) {
        over_self = 1; /* in the kernel's memory: another kernel, which replaces this one */
        continue;
      }
      con_log(CON_RED, "segment %u at %08x, %u bytes: over the kernel at %08x-%08x", i, p->vaddr,
              p->memsz, self_start, self_end);
      return fail(fd, path, "it would overwrite the kernel");
    }
  }
  if (over_self && !vm) {
    /* with a service beside or a VM kept, the replace would take the TLB
       entry the VM's tables are read through (MX_PHYS_WIN) and stage the
       new kernel in the VM's frames: the old kernel crashed at the next
       vblank. The kernel restarts first and starts this again, before any
       service: nothing beside, no VM */
    if (exec_parked() || vm_kept) {
      mx_fio_close(fd);
      con_log(CON_YELLOW, "  a kernel: first the restart, without the services");
      mxlink_takeover(argc, args, args_len);
    }
    kvm_off(); /* the kernel's VM (4e): nothing else runs, its frames are free */
    return exec_replace(fd, path, &eh, ph);
  }
  /* mx OS plan 2h-2: the kernel runs MXOS programs only (libmxk, kernel
     version 10 or later), and other kernels (above); a standalone ELF (libmx,
     ps2sdk's, a loader such as ps2link) is started by mxboot or a legacy
     loader instead */
  if (loader)
    return fail(fd, path, "a loader (below 1 MiB): not an MXOS program");
  /* step 2b: a libmxk program of version 9 with VM, its core at a physical
     run of its own (core_place), from here, so that the load goes there */
  u32 *core_off_at = 0, heap = 0, version = 0, fast = 0;
  core_moved = 0;
  core_vm = vm;
  core_off_at = mxk_note(fd, ph, eh.phnum, &heap, &version, &fast);
  if (version < 10)
    return fail(fd, path, "not an MXOS program (libmxk): a standalone ELF is started by mxboot or a "
                          "legacy loader");
  if (!exec_resident())
    core_off_at = 0;
  int note_v9 = core_off_at != 0;
  if (core_off_at && !vm && !heap)
    core_off_at = 0; /* without VM: all memory, unless it asks for a core heap */
  /* 4e: all memory is the VM's; such a program is not started */
  if (vm_boot && !core_off_at)
    return fail(fd, path, "takes all memory (no VM and no MX_CORE_HEAP): not under this kernel");
  if (core_off_at) {
    u32 end = LOW;
    for (u32 i = 0; i < eh.phnum; i++) {
      const struct phdr *p = &ph[i];
      if (p->type == PT_LOAD && p->memsz && !(p->vaddr >= MX_VM_BASE && p->vaddr < MX_VM_LIMIT) &&
          p->vaddr + p->memsz > end)
        end = p->vaddr + p->memsz;
    }
    if ((u32)(uintptr_t)core_off_at + 4 > end || core_place(end, vm ? CORE_HEAP : heap) < 0) {
      core_off_at = 0;
      if (vm_boot)
        return fail(fd, path, "no memory for its core");
    }
  }
  /* a program waiting for this one (step 2c) is given up when this one
     cannot have a run of its own: it takes all memory */
  int dropped = 0;
  if (!core_off_at && exec_parked()) {
    if (exec_park_drop() < 0)
      return fail(fd, path, vm_kept ? "takes all memory, and a program with VM waits or runs beside"
                                    : "takes all memory, and a service and a program wait");
    con_log(CON_YELLOW, "  %s takes all memory: the program that started it ends", path);
    dropped = 1;
  }
  /* at its own addresses: the BIOS's mappings, ASID 0 (after a program that
     waits, the TLB and the ASID are still that one's) */
  if (!core_off_at && (mx__asid || mx__core_off || dropped))
    tlb_restore();
  u32 bytes = 0, text_lo = ~0u, text_hi = 0;
  for (u32 i = 0; i < eh.phnum; i++) {
    const struct phdr *p = &ph[i];
    if (p->type == PT_LOAD && (p->flags & PF_X)) {
      text_lo = p->vaddr < text_lo ? p->vaddr : text_lo;
      text_hi = p->vaddr + p->memsz > text_hi ? p->vaddr + p->memsz : text_hi;
    }
    if (p->type != PT_LOAD || p->memsz == 0 || (p->vaddr >= MX_VM_BASE && p->vaddr < MX_VM_LIMIT))
      continue;
    u8 *d = (u8 *)(uintptr_t)p->vaddr;
    if (p->filesz && (mx_fio_lseek(fd, (s32)p->offset, MX_FIO_SEEK_SET) != (int)p->offset ||
                      mx_fio_read(fd, d, p->filesz) != (int)p->filesz))
      return fail(fd, path, "cannot read a segment");
    memset(d + p->filesz, 0, p->memsz - p->filesz);
    bytes += p->memsz;
  }
  mx_fio_close(fd);
  /* its core's two parts (mx OS plan step 6): the fast part from a 32 KiB
     border inside the core, the core heap with it */
  if (fast < LOW || fast > core_end || (fast & (MX_VM_PAGE - 1)))
    fast = core_end;
  if (core_off_at) {
    *core_off_at = mx__core_off;
    con_debug("  its core at physical %08x-%08x, ASID %u: interrupt part %u KiB, fast part %u KiB",
            LOW + mx__core_off, core_end + mx__core_off, mx__asid, (fast - LOW) >> 10,
            (core_end - fast) >> 10);
  }
  if (vm)
    con_debug("  %u KiB loaded, %d VM segment%s left to the program", bytes >> 10, vm,
            vm == 1 ? "" : "s");
  else
    con_debug("  %u KiB loaded, entry %08x", bytes >> 10, eh.entry);

  mx_dcache_flush_all();
  mx_icache_invalidate_all();


  /* what is there before it: the rest is the program's at its end (end.c) */
  /* on the kernel's threads a process of its own (step 2d-3) */
  int proc = ksched_active() ? ksched_proc_new() : 0;
  if (!dir[0])
    mx__fio_dir_of(path, dir);
  /* its parent: the program that started it, else (the kernel's own start:
     the service, the shell, INIT.ELF) the service */
  ptab_start(proc, parent > 0 ? parent : exec_service_proc(), path, dir);
  if (bg)
    ptab_bg(proc, 1);
  if (service)
    ptab_service(proc);
  if (shell)
    ptab_shell(proc);
  core_fast = fast;
  if (core_moved)
    ptab_core(proc, core_phys, core_phys + (fast - LOW), core_phys + (core_end - LOW));
  ptab_build_id(proc, note_build_id);
  /* the host's profiler run (host:mxperf.txt): read here, while the kernel's
     calls to the IOP are its own (below the program has them) */
  if (core_moved)
    kperf_exec(proc, mx__asid, path);
  end_snapshot(proc);
  on_libmxk = 0;
  kirq_setup_args_clear(); /* SetupThread: not the block of the program before */
  struct thread_param tp = {0};
  tp.func = (void *)(uintptr_t)eh.entry;
  tp.stack = user_stack;
  tp.stack_size = sizeof user_stack;
  tp.initial_priority = USER_PRIO;
  int tid = mx_bios_create_thread(&tp);
  if (tid < 0)
    return fail(-1, path, "cannot create its thread");
  if (proc > 0)
    ksched_set_proc(tid, proc);
  /* ps2link: the address of the thread id; programs with VM segments:
     MX_LOADER_MAGIC, so maxsdk's start-up reads them */
  largs.pid = vm ? MX_LOADER_MAGIC : (u32)(uintptr_t)&user_tid;
  /* the way back for maxsdk programs: only from the resident mxlink (below
     the programs; mxlink-high is in their memory) */
  largs.ret_magic = exec_resident() ? MX_LOADER_RET : 0;
  largs.ret = mxlink_return;
  largs.launch_magic = exec_resident() ? MX_LOADER_LAUNCH : 0;
  largs.launch = mxlink_launch;
  /* the swap file: its launch's, else MXOS's (mc0:/MXOS/SWAP.CFG, plan 3c) */
  u32 swap_bytes = 0;
  const char *mxos_swap = kswap_path(&swap_bytes);
  /* 4e: only MXOS's */
  largs.swap = program_swap = mx__loader_swap = next_swap && !vm_boot ? next_swap : mxos_swap;
  next_swap = 0;
  largs.kernel_magic = exec_resident() ? MX_KERNEL_MAGIC : 0;
  largs.kernel = &kernel;

  program_note = 0;
  mx__text_lo = text_lo;
  mx__text_hi = text_hi;
  exec_started(path);
  status_state(shell ? ST_MENU : ST_RUNNING, path);
  /* from here the program owns the IOP's SIF replies and the screen: the
     debug output to the serial port only (con_log) */
  mx_debug_flush();
  mx_debug_sinks(MX_SINK_SIO);
  /* a program not built for this kernel may load another loader over it:
     the BIOS's interrupt table then (step 2d-1) */
  if (!note_v9)
    kirq_off();
  user_tid = tid;
  ksys_watch_set(mx__asid); /* its BIOS syscalls counted (step 2h-3) */
  {
    void mx__sif_by_reset(void);
    mx__sif_by_reset(); /* and the calls that wait for the IOP while it runs */
  }
  if (mx_bios_start_thread(tid, &largs) < 0) {
    user_tid = 0;
    mx_bios_delete_thread(tid);
    return fail(-1, path, "cannot start its thread");
  }
  return 0;
}

/* Kernel version 67 (mx OS plan step 11): a program started beside the one
   in front, never in front for its start (mx_proc_spawn, mx_proc_spawn_bg).
   Before, it was started in front as every program and gave the front back
   before its main: its starter was parked meanwhile, its interrupt handlers
   out (a shell's beam racing strips stopped for the load, about 200 ms from
   USB, and its picture flickered). Here, in the command thread with the
   front's space and state live and untouched: its core frames of the VM's
   pool, written through their window; its state as linked, in its record;
   its record on top of the list, a side from its start (kproc.c); then its
   thread. Its start calls program, irq_tables and mx_vm_init beside
   (side_self). The process's number, or -1. */
static int side_fail(int fd, const char *path, const char *what, void *pin, u32 pin_bytes) {
  if (pin)
    mx__vm_frames_give(pin, pin_bytes);
  if (fd >= 0)
    mx_fio_close(fd);
  con_log(CON_RED, "%s: %s", path, what);
  return -1;
}
int exec_elf_side(int argc, const char *args, u32 args_len, int front_first) {
  int parent = next_parent;
  next_parent = 0, next_bg = 0, next_shell = 0, next_service = 0;
  static char dir[MX_FIO_CWD_MAX];
  memcpy(dir, next_dir, sizeof dir);
  next_dir[0] = 0;
  const char *swap = next_swap;
  next_swap = 0;
  (void)swap; /* 4e: MXOS's swap file only */
  static struct mx_args a;
  set_args_in(&a, argc < 1 ? 1 : argc, args, args_len);
  const char *path = a.argv[0];
  con_log(CON_WHITE, "exec %s beside", path);
  if (!strncmp(path, "host:", 5))
    hang_log(); /* as exec_elf: the host listens (its runs come this way since version 67) */
  if (!vm_boot || npark == MAX_PARK)
    return side_fail(-1, path, "no room beside", 0, 0);

  static struct ehdr eh;
  static struct phdr ph[MAX_PHDRS];
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0)
    return side_fail(-1, path, "cannot open", 0, 0);
  if (!ptab_room())
    return side_fail(fd, path, "no room in the process table", 0, 0);
  if (mx_fio_read(fd, &eh, sizeof eh) != sizeof eh || eh.ident[0] != 0x7f || eh.ident[1] != 'E' ||
      eh.ident[2] != 'L' || eh.ident[3] != 'F' || eh.machine != 8)
    return side_fail(fd, path, "not a MIPS ELF", 0, 0);
  if (eh.phentsize != sizeof(struct phdr) || eh.phnum == 0 || eh.phnum > MAX_PHDRS)
    return side_fail(fd, path, "unexpected program headers", 0, 0);
  u32 phbytes = eh.phnum * sizeof(struct phdr);
  if (mx_fio_lseek(fd, (s32)eh.phoff, MX_FIO_SEEK_SET) != (int)eh.phoff ||
      mx_fio_read(fd, ph, phbytes) != (int)phbytes)
    return side_fail(fd, path, "cannot read the program headers", 0, 0);
  u32 heap = 0, version = 0, fast = 0;
  u32 *core_off_at = mxk_note(fd, ph, eh.phnum, &heap, &version, &fast);
  if (version < 10 || !core_off_at)
    return side_fail(fd, path, "not an MXOS program (libmxk)", 0, 0);
  int vm = 0;
  u32 end = LOW, text_lo = ~0u, text_hi = 0;
  for (u32 i = 0; i < eh.phnum; i++) {
    const struct phdr *p = &ph[i];
    if (p->type != PT_LOAD || p->memsz == 0)
      continue;
    if (p->flags & PF_X) {
      text_lo = p->vaddr < text_lo ? p->vaddr : text_lo;
      text_hi = p->vaddr + p->memsz > text_hi ? p->vaddr + p->memsz : text_hi;
    }
    if (p->vaddr >= MX_VM_BASE && p->vaddr < MX_VM_LIMIT) {
      vm++;
      continue;
    }
    if (p->filesz > p->memsz || p->vaddr < LOW || p->vaddr + p->memsz > MX_CORE_HI ||
        p->vaddr + p->memsz < p->vaddr)
      return side_fail(fd, path, "a segment is not in the core", 0, 0);
    if (p->vaddr + p->memsz > end)
      end = p->vaddr + p->memsz;
  }
  if (!vm && !heap)
    return side_fail(fd, path, "takes all memory (no VM and no MX_CORE_HEAP)", 0, 0);
  if ((u32)(uintptr_t)core_off_at < LOW || (u32)(uintptr_t)core_off_at + 4 > end)
    return side_fail(fd, path, "its core offset is not in its core", 0, 0);
  /* its core: frames of the VM's pool, the TLB entries' alignment (as
     core_place, without mapping it: a side's core is refilled from its
     record, kproc.c's mx__core_pa) */
  u32 align = MIB, va_end = tlb_core_plan(end + (vm ? CORE_HEAP : heap) - LOW, &align);
  if (va_end > MX_CORE_HI)
    return side_fail(fd, path, "no memory for its core", 0, 0);
  u32 run = va_end - LOW;
  u8 *pin = mx__vm_frames_take_aligned(run, align);
  if (!pin)
    return side_fail(fd, path, "no memory for its core", 0, 0);
  {
    void mx__vm_frames_owner(void *p, u32 bytes, u32 space);
    mx__vm_frames_owner(pin, run, 0); /* the kernel's: given back at its end */
  }
  u32 phys = (u32)(uintptr_t)pin - MX_PHYS_WIN, bytes = 0;
  for (u32 i = 0; i < eh.phnum; i++) {
    const struct phdr *p = &ph[i];
    if (p->type != PT_LOAD || p->memsz == 0 || (p->vaddr >= MX_VM_BASE && p->vaddr < MX_VM_LIMIT))
      continue;
    u8 *d = pin + (p->vaddr - LOW);
    if (p->filesz && (mx_fio_lseek(fd, (s32)p->offset, MX_FIO_SEEK_SET) != (int)p->offset ||
                      mx_fio_read(fd, d, p->filesz) != (int)p->filesz))
      return side_fail(fd, path, "cannot read a segment", pin, run);
    memset(d + p->filesz, 0, p->memsz - p->filesz);
    bytes += p->memsz;
  }
  mx_fio_close(fd);
  *(u32 *)(pin + ((u32)(uintptr_t)core_off_at - LOW)) = phys - LOW;
  if (fast < LOW || fast > va_end || (fast & (MX_VM_PAGE - 1)))
    fast = va_end;
  /* its code through its own addresses: out of the data cache, not stale
     in the instruction cache */
  mx_dcache_flush_all();
  mx_icache_invalidate_all();

  struct park_slot *q = rec_new();
  if (!q)
    return side_fail(-1, path, "no park record", pin, run);
  int proc = ksched_proc_new();
  if (!dir[0])
    mx__fio_dir_of(path, dir);
  ptab_start(proc, parent > 0 ? parent : exec_service_proc(), path, dir);
  ptab_state(proc, MX_PROC_BESIDE);
  if (front_first)
    ptab_bg(proc, 2); /* a run in front: its main waits for the front (kproc_main) */
  ptab_core(proc, phys, phys + (fast - LOW), phys + (va_end - LOW));
  ptab_build_id(proc, note_build_id);
  q->proc = proc, q->beside = 1, q->tid = 0, q->shell = 0, q->service = 0;
  q->pad_closes = pads_closed();
  q->asid = asid_new(); /* none of the front's or the list's */
  q->core_off = phys - LOW, q->core_end = va_end, q->core_phys = phys, q->frames_hi = phys;
  q->core_slots = 0, q->core_fast = fast, q->split = 0, q->split_due = 0;
  q->core_pin = pin, q->core_pin_bytes = run;
  q->space = 0;
  q->waiter = 0, q->child = 0;
  {
    u32 l = (u32)strlen(path);
    if (l >= sizeof q->path)
      l = sizeof q->path - 1;
    memcpy(q->path, path, l);
    q->path[l] = 0;
  }
  end_state_initial(q->state, text_lo, text_hi);
  end_side_new(q->end_rec, proc);
  /* its arguments and its main thread's first stack (until its start sets
     the one it was linked with; the front's user_stack may be in use): a
     place of its own while it lives, not its record, which goes when it
     is given the front, maybe before its start has read them (k97 on the
     PS2 jumped to the next record's state) */
  static struct {
    int proc;
    struct mx_loader_args l;
    u8 stack[2048] __attribute__((aligned(16)));
  } start[8];
  u32 k = 0;
  while (k < 8 && start[k].proc > 0 && ptab_alive(start[k].proc))
    k++;
  if (k == 8) {
    ptab_end(proc, -1);
    rec_free(q->blk);
    return side_fail(-1, path, "no start block", pin, run);
  }
  start[k].proc = proc;
  struct mx_loader_args *l = &start[k].l;
  memset(l, 0, sizeof *l);
  l->args = a;
  for (int i = 0; i < a.argc; i++) /* into its own copy */
    l->args.argv[i] = l->args.payload + (a.argv[i] - a.payload);
  l->pid = vm ? MX_LOADER_MAGIC : (u32)(uintptr_t)&start[k].proc;
  l->ret_magic = MX_LOADER_RET;
  l->ret = mxlink_return;
  l->launch_magic = MX_LOADER_LAUNCH;
  l->launch = mxlink_launch;
  u32 swap_bytes = 0;
  l->swap = kswap_path(&swap_bytes);
  l->kernel_magic = MX_KERNEL_MAGIC;
  l->kernel = &kernel;
  q->largs = *l;
  q->on = 1;
  struct thread_param tp = {0};
  tp.func = (void *)(uintptr_t)eh.entry;
  tp.stack = start[k].stack;
  tp.stack_size = sizeof start[k].stack;
  tp.initial_priority = USER_PRIO;
  int tid = mx_bios_create_thread(&tp);
  if (tid < 0) {
    ptab_end(proc, -1);
    rec_free(q->blk);
    return side_fail(-1, path, "cannot create its thread", pin, run);
  }
  ksched_set_proc(tid, proc);
  q->tid = tid;
  /* a side from here: on top of the list, its record on (kproc.c) */
  int was = mx_di();
  kproc_side_new(q->side_rec, proc, q->state, q->asid, q->core_off, va_end);
  parks[npark] = q;
  npark++;
  mx_irq_restore(was);
  con_debug("  its core at physical %08x-%08x, ASID %u: interrupt part %u KiB, fast part %u KiB",
          phys, phys + run, q->asid, (fast - LOW) >> 10, (va_end - fast) >> 10);
  con_debug("  %u KiB loaded beside, process %d", bytes >> 10, proc);
  kperf_exec(proc, q->asid, path); /* the host's profiler run (host:mxperf.txt) */
  if (mx_bios_start_thread(tid, l) < 0) {
    con_log(CON_RED, "%s: cannot start its thread", path);
    mx_bios_delete_thread(tid);
    exec_side_ended(proc); /* its record out, its core back */
    ptab_end(proc, -1);
    return -1;
  }
  return proc;
}
