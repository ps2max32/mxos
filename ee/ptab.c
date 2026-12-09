/* The kernel's table of processes (mx OS plan, step 4a): one entry for each
   program the kernel started, with its state (in front, waiting for the one
   it started, beside it), whether it is the service, the process that
   started it, and once it ended its exit status. Kept over the kernel's own
   restart. What the kernel keeps of a process that is not in front is one
   record in its memory (exec.c's list: its park slot, end.c's and kproc.c's
   parts, its copy of the kernel's state; mx OS plan step 9, part 1). */

#include <mx/bios.h>
#include <mx/cpu.h>
#include <mx/proc.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/vm.h>

#include "ksched.h"
#include "mxlink.h"

#define KEPT __attribute__((section(".kept")))
#define PTAB_N 8

struct ptab {
  u8 used, state; /* MX_PROC_*, 0: ended */
  u8 service, shell;
  int proc, parent, status;
  int waiter; /* a thread in mx_proc_wait for it (kernel version 61), 0: none */
  u8 done;    /* ended and the kernel is done with it (ptab_wait_wake) */
  /* ended (state 0), a zombie as Linux's (step 9, part 3) until its status is
     no longer asked for: its parent had it (mx_proc_wait), ended, or was
     told by an event (as a Linux parent that ignores SIGCHLD: its entry may
     then go to a new start when the table is full) */
  u8 told, reaped;
  u8 top; /* started by the kernel or the host (its parent 0 then), not by a program */
  u8 bg;  /* started in the background: gives the front back before its main (kernel version 59) */
  u32 seq; /* the order of starts: the oldest ended entry is used again first */
  u32 core_lo, core_hi;
  u32 fast_lo; /* its core's fast part: fast_lo to core_hi */
  u32 space; /* its VM's address space (vm.c's number), 0: none of its own */
  char name[48];
  char cwd[MX_FIO_CWD_MAX]; /* its working directory (kernel version 40) */
  u8 split; /* its core's fast part is pages of its space (exec.c's core_split) */
  u8 build_id[20]; /* its ELF's .note.gnu.build-id (kernel version 54) */
};
static struct ptab tab[PTAB_N] KEPT;
static u32 seq KEPT;

static struct ptab *find(int proc) {
  for (int i = 0; proc > 0 && i < PTAB_N; i++)
    if (tab[i].used && tab[i].proc == proc)
      return &tab[i];
  return 0;
}

/* the working directory of proc 0 (a program before the kernel's threads)
   and of the kernel's own threads */
static char cwd0[MX_FIO_CWD_MAX];

/* a program's start: its process (1-255), the one that started it (0: the
   kernel or the host), its path, its working directory */
/* an entry a start may take: unused, else the oldest that ended and whose
   status is not asked for (reaped first, then told), 0 if none */
static int free_entry(const struct ptab *t) { return !t->used; }
static struct ptab *entry_for_start(void) {
  struct ptab *e = 0;
  for (int i = 0; !e && i < PTAB_N; i++)
    if (free_entry(&tab[i]))
      e = &tab[i];
  for (int pass = 0; pass < 2 && !e; pass++)
    for (int i = 0; i < PTAB_N; i++) {
      struct ptab *t = &tab[i];
      if (t->used && !t->state && (pass ? t->told : t->reaped) && (!e || t->seq < e->seq))
        e = t;
    }
  return e;
}
/* is there room for a start (exec.c asks before it loads a program; as
   Linux's fork fails with EAGAIN) */
int ptab_room(void) { return entry_for_start() != 0; }
/* ksched.c: the number of a zombie whose status may be asked for is not
   given to a new process (a living one's is taken by its threads; the entry
   of one that a restart ended without its end is used again by the next with
   its number, as the service after the restart) */
int ptab_id_taken(int proc) {
  struct ptab *e = find(proc);
  return e && !e->state && !e->reaped && !e->told;
}

/* the exit status of the last process the kernel or the host started: a
   run's status when the run ends (the end marker), also when a process it
   left (an orphan, the kernel's child now) ended after it, as a shell's $?
   is the program's, not its children's */
static int top_status KEPT;
int ptab_top_status(void) { return top_status; }

void ptab_start(int proc, int parent, const char *path, const char *cwd) {
  if (proc == 0)
    memcpy(cwd0, cwd, MX_FIO_CWD_MAX);
  if (proc <= 0)
    return;
  struct ptab *e = find(proc); /* a number used again (after a restart) */
  if (!e)
    e = entry_for_start();
  if (!e)
    return; /* exec.c asked ptab_room first */
  memset(e, 0, sizeof *e);
  e->used = 1, e->state = MX_PROC_FRONT;
  e->proc = proc, e->parent = parent;
  e->top = parent <= 0;
  e->seq = ++seq;
  u32 n = (u32)strlen(path), max = sizeof e->name - 1;
  if (n > max)
    path += n - max, n = max; /* its end: the file's name */
  memcpy(e->name, path, n);
  memcpy(e->cwd, cwd, MX_FIO_CWD_MAX);
}

/* proc's working directory, "" for none (the kernel's threads: cwd0) */
static char *cwd_of(int proc) {
  struct ptab *e = find(proc);
  return e ? e->cwd : cwd0;
}
const char *ptab_cwd(int proc) { return cwd_of(proc); }
void ptab_cwd_set(int proc, const char *dir) {
  char *d = cwd_of(proc);
  u32 n = (u32)strlen(dir);
  if (n >= MX_FIO_CWD_MAX)
    return;
  memcpy(d, dir, n + 1);
}

/* maxsdk's file server client (src/base/sif.c), in the caller's thread:
   its process's directory */
const char *mx__fio_cwd(void) { return cwd_of(ksched_thread_proc(mx_bios_get_thread_id())); }
void mx__fio_cwd_set(const char *dir) { ptab_cwd_set(ksched_thread_proc(mx_bios_get_thread_id()), dir); }

void ptab_core(int proc, u32 lo, u32 fast, u32 hi) {
  struct ptab *e = find(proc);
  if (e)
    e->core_lo = lo, e->fast_lo = fast, e->core_hi = hi;
}
void ptab_build_id(int proc, const u8 *id) {
  struct ptab *e = find(proc);
  if (e)
    memcpy(e->build_id, id, sizeof e->build_id);
}
/* for the profiler's file (kperf.c): its core's addresses, its build-id,
   its path */
void ptab_perf(int proc, u32 *core_lo, u32 *core_hi, u32 *fast_lo, u8 *id, char *path, u32 room) {
  struct ptab *e = find(proc);
  *core_lo = *core_hi = *fast_lo = 0;
  memset(id, 0, 20);
  path[0] = 0;
  if (!e)
    return;
  if (e->core_hi > e->core_lo) {
    *core_lo = 0x00100000u;
    *core_hi = 0x00100000u + (e->core_hi - e->core_lo);
    *fast_lo = 0x00100000u + (e->fast_lo - e->core_lo);
  }
  memcpy(id, e->build_id, 20);
  u32 n = (u32)strlen(e->name);
  const char *s = n >= room ? e->name + (n - room + 1) : e->name;
  memcpy(path, s, strlen(s) + 1);
}
void ptab_split(int proc, int split) {
  struct ptab *e = find(proc);
  if (e)
    e->split = (u8)split;
}
void ptab_space(int proc, u32 space) {
  struct ptab *e = find(proc);
  if (e)
    e->space = space;
}
/* the space of that number gone: no process has it any more */
void ptab_space_gone(u32 space) {
  for (int i = 0; space && i < PTAB_N; i++)
    if (tab[i].used && tab[i].space == space)
      tab[i].space = 0;
}
/* for the log: "proc:space" of each process with a space, into buf */
void ptab_spaces_text(char *buf, u32 size) {
  u32 n = 0;
  buf[0] = 0;
  for (int i = 0; i < PTAB_N && n + 12 < size; i++)
    if (tab[i].used && tab[i].space)
      n += (u32)mx_snprintf(buf + n, size - n, " %d:%u%s", tab[i].proc, tab[i].space, tab[i].state ? "" : "(gone)");
}
/* its space's number (0: none), interrupts off (kproc.c's switch of threads) */
u32 ptab_space_id(int proc) {
  struct ptab *e = find(proc);
  return e ? e->space : 0;
}

/* <mx/proc.h>'s mx_proc_memory (kernel version 37; fast: 38): the kernel
   first, then the processes as ptab_list. */
void mx__vm_frames_of(u32 space, const u32 *skip, u32 nskip, u32 *pinned, u32 *paged);
int ptab_memory(struct mx_proc_mem *m, int max) {
  static struct mx_proc_info info[PTAB_N];
  static u32 cores[2 * PTAB_N];
  int np = ptab_list(info, PTAB_N), n = 0;
  if (np > PTAB_N)
    np = PTAB_N;
  u32 ncores = 0;
  for (int i = 0; i < np; i++) {
    struct ptab *e = find(info[i].id);
    if (e && e->core_hi > e->core_lo)
      cores[2 * ncores] = e->core_lo, cores[2 * ncores + 1] = e->core_hi, ncores++;
  }
  struct mx_vm_stats v;
  mx_vm_stats(&v);
  u32 others = 0, kp = 0, kg = 0;
  if (max > 0) {
    memset(&m[0], 0, sizeof m[0]);
    m[0].core = (MX_KERNEL_HI - MX_KERNEL_LO) / MX_VM_PAGE;
    mx__vm_frames_of(0, cores, ncores, &kp, &kg);
    m[0].paged = kg;
    n = 1;
  }
  for (int i = 0; i < np; i++) {
    struct ptab *e = find(info[i].id);
    /* a core split into pages: its interrupt part only; the rest is paged */
    u32 core = e ? ((e->split ? e->fast_lo : e->core_hi) - e->core_lo) / MX_VM_PAGE : 0;
    u32 pinned = 0, paged = 0;
    if (e && e->space)
      mx__vm_frames_of(e->space, cores, ncores, &pinned, &paged);
    others += core + pinned;
    if (n < max) {
      m[n].id = info[i].id, m[n].state = info[i].state, m[n].flags = info[i].flags;
      m[n].core = core, m[n].pinned = pinned, m[n].paged = paged;
      m[n].fast = e && !e->split && e->core_hi > e->fast_lo ? (e->core_hi - e->fast_lo) / MX_VM_PAGE : 0;
      n++;
    }
  }
  if (max > 0)
    m[0].pinned = v.pinned_frames > others ? v.pinned_frames - others : 0;
  return np + 1;
}

void ptab_state(int proc, int state) {
  struct ptab *e = find(proc);
  if (e && e->state)
    e->state = (u8)state;
}
int ptab_is_service(int proc) {
  struct ptab *e = find(proc);
  return e && e->service;
}
void ptab_service(int proc) {
  struct ptab *e = find(proc);
  if (e)
    e->service = 1;
}
int ptab_is_shell(int proc) {
  struct ptab *e = find(proc);
  return e && e->shell;
}
/* kernel version 26: the process the kernel started as its shell */
void ptab_shell(int proc) {
  struct ptab *e = find(proc);
  if (e)
    e->shell = 1;
}
/* its end: its children's parent is its own from now (mx OS plan step 9,
   part 2: their end goes there) */
void ptab_end(int proc, int status) {
  struct ptab *e = find(proc);
  if (!e || !e->state)
    return;
  e->state = 0, e->status = status, e->done = 0;
  e->reaped = e->parent <= 0; /* the kernel's or the host's: nobody asks */
  if (e->top)
    top_status = status;
  for (int i = 0; i < PTAB_N; i++)
    if (tab[i].used && tab[i].parent == proc) {
      if (tab[i].state)
        tab[i].parent = e->parent;
      else
        tab[i].reaped = 1; /* a zombie of it: no one asks for it now */
    }
}
/* its parent was told of its end (an event), or had its status */
void ptab_told(int proc) {
  struct ptab *e = find(proc);
  if (e && !e->state)
    e->told = 1;
}
void ptab_reap(int proc) {
  struct ptab *e = find(proc);
  if (e && !e->state)
    e->reaped = 1;
}
/* started in the background (kernel version 59): set at its start, taken
   (read and cleared) before its main; 2 (kernel version 67): a run in front
   (mx_loader_launch*, the host's runs), whose main waits for the front */
void ptab_bg(int proc, int bg) {
  struct ptab *e = find(proc);
  if (e && e->state)
    e->bg = (u8)bg;
}
int ptab_bg_take(int proc) {
  struct ptab *e = find(proc);
  int bg = e && e->state ? e->bg : 0;
  if (e)
    e->bg = 0;
  return bg;
}
/* has proc not ended */
int ptab_alive(int proc) {
  struct ptab *e = find(proc);
  return e && e->state;
}
/* the front history (step 9, part 2): who was in front when proc came there */
/* kernel version 61: a thread waits for proc's end (kproc_wait); its end,
   once the kernel is done with it (the command thread), wakes it */
void ptab_wait_set(int proc, int tid) {
  struct ptab *e = find(proc);
  if (e)
    e->waiter = tid;
}
void ptab_wait_wake(int proc) {
  struct ptab *e = find(proc);
  if (e)
    e->done = 1;
  if (e && e->waiter) {
    int t = e->waiter;
    e->waiter = 0;
    mx_bios_wakeup_thread(t);
  }
}

/* the host's reset: every process ends (the service and the shell start
   again with new entries); the table outlives the restart, so a program
   left in front would block the host link's commands */
void ptab_end_all(int status) {
  for (int i = 0; i < PTAB_N; i++)
    if (tab[i].used) {
      if (tab[i].state)
        tab[i].state = 0, tab[i].status = status;
      tab[i].reaped = 1, tab[i].done = 1, tab[i].waiter = 0;
    }
}

/* its file's name (without the path), "" for none: a notification's source */
void ptab_name(int proc, char *to, u32 room) {
  struct ptab *e = find(proc);
  to[0] = 0;
  if (!e || !room)
    return;
  const char *n = e->name;
  for (const char *p = e->name; *p; p++)
    if (*p == '/' || *p == ':')
      n = p + 1;
  u32 l = (u32)strlen(n);
  if (l >= room)
    l = room - 1;
  memcpy(to, n, l);
  to[l] = 0;
}

/* the processes that have not ended (kernel version 50: their files stay
   when another program ends), but not, up to max; 0 ends the list */
void ptab_live(u8 *ids, int max, int but) {
  int n = 0;
  for (int i = 0; i < PTAB_N && n < max - 1; i++)
    if (tab[i].used && tab[i].state && tab[i].proc != but && tab[i].proc > 0 && tab[i].proc < 256)
      ids[n++] = (u8)tab[i].proc;
  ids[n] = 0;
}

/* 1: proc ended, its status in *status; 0: it runs; -1: not known */
int ptab_status(int proc, int *status) {
  struct ptab *e = find(proc);
  if (!e)
    return -1;
  if (e->state)
    return 0;
  if (status)
    *status = e->status;
  return 1;
}
/* ended, and the kernel is done with it: 1; still ending or running: 0 */
int ptab_done(int proc) {
  struct ptab *e = find(proc);
  return !e || (!e->state && e->done);
}
int ptab_waiting(int proc) {
  struct ptab *e = find(proc);
  return e && e->state == MX_PROC_WAITING;
}
int ptab_parent(int proc) {
  struct ptab *e = find(proc);
  return e ? e->parent : -1;
}

/* <mx/proc.h>'s list: the one in front first, then the others, the last
   started first */
/* taken at once, with interrupts off (kernel version 66: the caller may run
   while the command thread changes the front; between the two passes a
   process that went from front to beside was in neither), then copied out
   with them on (the caller's buffer may be VM that is not resident) */
static int list_take(struct mx_proc_info *p, int max);
int ptab_list(struct mx_proc_info *p, int max) {
  struct mx_proc_info took[PTAB_N]; /* the caller's stack: core */
  int was = mx_di();
  int n = list_take(took, PTAB_N);
  mx_irq_restore(was);
  for (int i = 0; i < n && i < max && i < PTAB_N; i++)
    p[i] = took[i];
  return n;
}
static int list_take(struct mx_proc_info *p, int max) {
  int n = 0;
  for (int pass = 0; pass < 2; pass++) {
    u32 below = ~0u;
    for (;;) {
      struct ptab *e = 0;
      for (int i = 0; i < PTAB_N; i++) {
        struct ptab *t = &tab[i];
        if (!t->used || !t->state || (t->state == MX_PROC_FRONT) != (pass == 0) || t->seq >= below)
          continue;
        if (!e || t->seq > e->seq)
          e = t;
      }
      if (!e)
        break;
      below = e->seq;
      if (n < max) {
        struct mx_proc_info *i = &p[n];
        memset(i, 0, sizeof *i);
        i->id = (u8)e->proc, i->state = e->state;
        i->flags = (u16)((e->shell ? MX_PROC_SHELL : 0) | (e->service ? MX_PROC_SERVICE : 0));
        i->core_lo = e->core_lo, i->core_hi = e->core_hi;
        u32 l = (u32)strlen(e->name), room = sizeof i->name - 1;
        memcpy(i->name, e->name + (l > room ? l - room : 0), l > room ? room : l); /* its end: the name */
        i->parent = e->parent;
      }
      n++;
    }
  }
  return n;
}
