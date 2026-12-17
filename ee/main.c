/* mxlink's start: the network configuration, the IOP reset and ps2link's
   IOP modules (the network, the host: file system, the tty), then the
   command thread; the status screen meanwhile.

   As ps2link, mxlink starts twice: the first time (booted from a memory
   card, or started by ps2link or another loader) it reads the settings
   (settings.c: the network's address among them) with the IOP as the
   loader left it, keeps them and
   starts itself again by ExecPS2, which
   resets the EE kernel: the loader's threads and interrupt handlers are
   gone. A reset command from the host (mxlink_restart) does the same
   ExecPS2. */

#include <stdarg.h>
#include <mx/bios.h>
#include <mx/cpu.h>
#include <mx/sifdma.h>
#include <mx/debug.h>
#include <mx/gs.h>
#include <mx/hw/regs.h>
#include <mx/iop.h>
#include <mx/kernel.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/proc.h>
#include <mx/thread.h>
#include <mx/timer.h>

#include "ksched.h"
#include <mx/setting.h>
#include <mx/notify.h>

#include <mx/loader.h>
#include "kreplace.h"
#include "mxlink.h"

/* What survives ExecPS2: .bss is cleared and .data set back (hook.S), so a
   start finds every variable as linked, the libraries' too. */
#define KEPT __attribute__((section(".kept")))

/* the configuration for ps2ip ("ip\0mask\0gw\0"), and the path mxlink was
   booted from */
#define CONF_MAX 64
static char if_conf[CONF_MAX] KEPT;
static u32 if_conf_len KEPT = 0;
static char boot_path[256] KEPT;
static u32 restarts KEPT = 0;
/* the program's return (mxlink_return): its path and exit status, and the
   IOP's highest module id after mxlink's modules (a higher one after the
   program: it loaded modules, the IOP is reset) */
static char last_path[256] KEPT;
static u32 returned KEPT = 0;
static s32 last_status KEPT = 0;
static s32 iop_last KEPT = 0;
static u32 returns KEPT = 0; /* programs returned so far */
/* mx_loader_launch: the program to start after the restart */
static s32 launch_argc KEPT = 0;
static u32 launch_len KEPT = 0;
static char launch_args[256] KEPT = {0};
static char launch_swap[64] KEPT = {0};
static char launch_dir[MX_FIO_CWD_MAX] KEPT = {0}; /* its working directory (version 40) */
static s32 launch_cleanup KEPT = 0; /* the program before it ended */
/* the next return goes to the text screen, not to the shell: after a host's
   program, and after the shell ended itself (it may crash at each start) */
static s32 no_shell KEPT = 0;
/* the service started, not yet one (mx_proc_service); given up when it
   ended before that, until the next reset: not started again and again */
static s32 service_try KEPT = 0, service_off KEPT = 0;
/* the BIOS's threads for the next program: one not built for kernel version
   10, which calls the BIOS's thread and semaphore syscalls itself (exec.c
   restarts mxlink so, and back after it) */
/* the relaunched program is the shell (exec_shell_next again after the restart) */
static s32 launch_shell KEPT = 0;
/* a program has ended and waits for the command thread (program_ended) */
static volatile int ending;

/* The crash of the program that ended as return number crash_return: kept
   over the restart, for the screen and the shell (mx_crash_last). */
static struct mx_crash crash KEPT = {0};
static char crash_note[MX_CRASH_NOTE] KEPT = {0};
static u32 crash_return KEPT = 0;

#define DEFAULT_IP "192.168.1.10"
#define DEFAULT_NETMASK "255.255.255.0"
#define DEFAULT_GW "192.168.1.0"

/* The IOP modules are files of the kernel's directory (make: $(OUT)/MXOS), in
   the order they load: the directory of the path it was started by
   (argv[0]: mxboot's mc0:/MXOS/MXKERNEL.ELF, mc1:/..., a one-shot's), the
   settings and the shell there too. For a kernel started from host: (tried
   from the PC), or without chime.irx there, MODULE_DIR (make
   MODULE_DIR=...). They are read to the
   programs' memory above the kernel's, free whenever the IOP is set up. */
#ifndef MODULE_DIR
#define MODULE_DIR "mc0:/MXOS/"
#endif
static char module_dir[32] KEPT;
static int cleanup_gone KEPT; /* the process a launch in its place ended (iop_cleanup) */
/* the SIF's software registers over a restart, once the BIOS's table is not
   used (kirq_bios_leave) */
extern u32 *mx__sif_sysregs_kept;
static u32 sysregs_kept[32] KEPT;
static const char *shell_path(void);
static int storage_wanted(const char *module); /* kernel version 47 */
#define MODULE_MEM ((u8 *)0x01000000)
enum {
  M_CHIME, M_MXNET = 4, M_MXIO = 14, M_MXSOCK = 15, M_USBD = 16, M_MXPAD = 17, M_MXATA = 24, M_MXSWAP = 25
};
static const char *const module_names[] = {
    "chime", "poweroff",
    /* the network: maxsdk's drivers and stack (libs/maxsdk/docs/iop-drivers.md),
       and mxfast, the fast path for host: files and the console (the tty) */
    "mxdev9", "mxeth", "mxnet", "mxfast",
    "ioptrap", "ps2link", "sio2man", "mxmc", "mcserv", "padman",
    /* maxsdk's sound (<mx/snd.h>; iop/sound/mxsnd), on libsd: programs bind
       to it and load nothing */
    "libsd", "mxsnd",
    /* not on an older card: files then go through FILEIO, and there are no sockets */
    "mxio", "mxsock",
    /* not on an older card: no USB pads (mxpad, on usbd: libs/maxsdk/docs/pad-bt-plan.md) */
    "usbd", "mxpad",
    /* the storage drivers (kernel version 26: the kernel's, programs load
       none): bdm and its FAT file system, then USB drives, the SIO2's
       (version 68: sio2hub, one lock for the SIO2 beside sio2man; MX4SIO on
       it, and MMCE's file system, mmceman) and the HDD; mxio watches them
       come and go (dev.c) */
    "bdm", "bdmfs_fatfs", "mxumass", "sio2hub", "mx4sio_bd", "mmceman", "mxata",
    /* the swap file on the IOP (kernel version 49; maxsdk's iop/vm/mxswap):
       used with the setting swap.iop */
    "mxswap",
};
#define OPTIONAL(i) ((i) >= M_MXIO)
_Static_assert(sizeof module_names / sizeof module_names[0] == M_MXSWAP + 1, "M_* and module_names");
#define NMODULES (sizeof module_names / sizeof module_names[0])
static struct {
  const u8 *start;
  u32 size;
} modules[NMODULES];

/* the screen's rows */
#define ROW_TITLE 0
#define ROW_NET 2
#define ROW_HOST 3
#define ROW_MEM 4
#define ROW_STATE 6
#define ROW_LAST 7
#define ROW_HELP 9

static int state = ST_BOOT;
static int chime; /* iop/chime.c's start result, 0: it did not run */

int status_get(void) { return state; }

/* the IOP's status record (iop/cmdHandler.c), which answers ps2client's
   status: over its RPC server, so not while a program runs (it has the SIF
   replies): set before it starts and when mxlink is ready again */
#define NPM_SID 0x014d704eu
#define NPM_STATUS 2
static struct {
  u32 state, returns;
  s32 last_status;
  char path[256];
  u32 pad; /* a multiple of 16 bytes */
} iop_status MX_DMA_LINES;

static struct mx_sif_client npm;
static void iop_status_send(u32 st) {
  static u32 answer[4] MX_DMA_LINES;
  if (!mx_sif_bound(&npm) && mx_sif_bind_tries(&npm, NPM_SID, 3) < 0)
    return;
  iop_status.state = st;
  iop_status.returns = returns;
  iop_status.last_status = last_status;
  memcpy(iop_status.path, last_path, sizeof iop_status.path);
  mx_sif_call(&npm, NPM_STATUS, &iop_status, sizeof iop_status, (void *)MX_UNCACHED(answer), 0);
}

static void counts_report(const u32 *n, const char *what, int log);
void status_state(int st, const char *what) {
  state = st;
#ifdef MXLINK_READY_END
  /* make READY_END=1 (PCSX2): the start is done, ready for a host: the run's end */
  if (st == ST_READY) {
    mx_printf("mxkernel: ready\n");
    counts_report(ksys_kernel_counts(), "the kernel's own BIOS syscalls since its boot", 0);
    mx_printf("@@PS2TEST_END@@ status=0\n");
  }
#endif
  if (st == ST_READY)
    iop_status_send(1);
  else if (st == ST_RUNNING)
    iop_status_send(2);
  else if (st == ST_MENU)
    iop_status_send(3);
  else if (st == ST_FREE)
    iop_status_send(4);
  switch (st) {
  case ST_BOOT:
    con_line(ROW_STATE, CON_YELLOW, "State:  starting - %s", what);
    break;
  case ST_READY:
    con_line(ROW_STATE, CON_GREEN, "State:  ready");
    break;
  case ST_FREE:
    con_line(ROW_STATE, CON_GREEN, "State:  ready, programs beside");
    break;
  case ST_RUNNING:
    con_line(ROW_STATE, CON_CYAN, "State:  running %s", what);
    break;
  case ST_MENU:
    con_line(ROW_STATE, CON_CYAN, "State:  menu %s", what);
    break;
  }
}

/* "ip mask gw" (spaces, CR, LF between) into if_conf */
static void parse_conf(char *buf) {
  u32 n = 0;
  if_conf_len = 0;
  for (char *s = buf; *s && n < 3;) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
      s++;
    if (!*s)
      break;
    char *w = s;
    while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n')
      s++;
    u32 len = (u32)(s - w);
    if (len > 15 || if_conf_len + len + 1 > CONF_MAX)
      break;
    memcpy(if_conf + if_conf_len, w, len);
    if_conf[if_conf_len + len] = 0;
    if_conf_len += len + 1;
    n++;
  }
  if (n == 3)
    return;
  /* incomplete: the defaults */
  if_conf_len = 0;
  const char *def[3] = {DEFAULT_IP, DEFAULT_NETMASK, DEFAULT_GW};
  for (int i = 0; i < 3; i++) {
    u32 len = strlen(def[i]) + 1;
    memcpy(if_conf + if_conf_len, def[i], len);
    if_conf_len += len;
  }
}

/* the network's address from the settings (net.ip, net.mask, net.gw;
   settings.c imports IPCONFIG.DAT once), the defaults without them */
static void read_conf(void) {
  char buf[CONF_MAX];
  u32 n = 0;
  static const char *const keys[3] = {"net.ip", "net.mask", "net.gw"};
  for (int k = 0; k < 3; k++) {
    int l = ksetting_get(keys[k], buf + n, sizeof buf - n - 1);
    if (l <= 0)
      break;
    n += (u32)l;
    buf[n++] = ' ';
  }
  buf[n] = 0;
  parse_conf(buf);
}

/* The start's output: the serial port only, as the IOP a program left may not
   answer, and the screen comes first (maxsdk's debug.c) */
const int mx__debug_start_sinks = MX_SINK_SIO;
/* maxsdk's start.c: the kernel's own fatal end (the VM's, in a program's
   thread) prints no end marker, mxlink does when the program is back */
const int mx__kernel_self = 1;

/* The BIOS syscalls the program that ended made from its own code (mx OS
   plan step 2h-3; kirq.c, ksys.S), by number (an i-call's negative), with
   their counts, a few to a line: on the screen's log, or (log 0: before the
   screen, the emu build) the debug output. */
static void counts_report(const u32 *n, const char *what, int log) {
  char line[84];
  u32 len = 0, total = 0;
  for (int i = 0; i < 256; i++)
    total += n[i];
  if (log)
    con_debug("  %s: %u%s", what, total, total ? ", by number:" : "");
  else
    mx_printf("mxkernel:   %s: %u%s\n", what, total, total ? ", by number:" : "");
  for (int i = 0; i < 256; i++) {
    if (!n[i])
      continue;
    if (len > 60) {
      if (log)
        con_debug("  %s", line);
      else
        mx_printf("mxkernel:   %s\n", line);
      len = 0;
    }
    len += (u32)mx_snprintf(line + len, sizeof line - len, "%s%s%02x x%u", len ? ", " : "",
                            i > 0x80 ? "-" : "", i > 0x80 ? 256 - i : i, n[i]); /* 0x80: GetGsDxDyOffset */
  }
  if (len) {
    if (log)
      con_debug("  %s", line);
    else
      mx_printf("mxkernel:   %s\n", line);
  }
}

#ifdef IRQPROF
static void irq_prof_report(void) {
  extern u32 kirq_prof_n, kirq_prof_cycles, kirq_prof_handler, kirq_prof_switch, kirq_prof_switches;
  u32 n = kirq_prof_n ? kirq_prof_n : 1;
  mx_printf("mxkernel: IRQPROF %u interrupts: %u cycles each in kirq, of them %u in handlers; %u switches "
            "(%u cycles each)\n",
            kirq_prof_n, kirq_prof_cycles / n, kirq_prof_handler / n, kirq_prof_switches,
            kirq_prof_switches ? kirq_prof_switch / kirq_prof_switches : 0);
  extern u32 kirq_prof_hn[], kirq_prof_hcyc[], kirq_prof_hsw[];
  extern int kirq_prof_hinfo(int, int *, int *, int *, void **), kirq_prof_nhandlers(void);
  for (int i = 1; i <= kirq_prof_nhandlers(); i++) {
    int line, ch, proc;
    void *fn;
    if (!kirq_prof_hinfo(i, &line, &ch, &proc, &fn))
      continue;
    mx_printf("mxkernel: IRQPROF handler %d: %s %d proc %d fn %p: %u calls, %u cycles each, %u switched\n", i,
              line ? "DMAC" : "INTC", ch, proc, fn, kirq_prof_hn[i], kirq_prof_hcyc[i] / kirq_prof_hn[i],
              kirq_prof_hsw[i]);
    kirq_prof_hn[i] = kirq_prof_hcyc[i] = kirq_prof_hsw[i] = 0;
  }
  kirq_prof_n = kirq_prof_cycles = kirq_prof_handler = kirq_prof_switch = kirq_prof_switches = 0;
}
#endif
static void bios_calls_report(int log) {
  counts_report(ksys_watch_end(), "BIOS syscalls", log);
  /* the calls that waited for the IOP while it ran (any process's), to the host */
  {
    int mx__sif_by_line(u32 i, char *buf, u32 size);
    char line[112];
    for (u32 i = 0; mx__sif_by_line(i, line, sizeof line); i++)
      if (log)
        con_debug("  %s", line);
      else
        mx_printf("mxkernel:   %s\n", line);
  }
  /* the kernel's own (step 2h-4): the debug output only */
  counts_report(ksys_kernel_counts(), "the kernel's own BIOS syscalls since its boot", 0);
}

static void restart(void) __attribute__((noreturn));
static void restart(void) {
  extern char mxlink_start[];
  restarts++;
  mx_debug_flush();
  mx_dcache_flush_all();
  /* ExecPS2 drops the handlers but leaves the channel on: a command from the
     host now would end in the kernel's "DMAC(5) Handler does not exist" and
     its break. cmd_init turns it on again. */
  kirq_sif0_off();
  kvm_restart(); /* the kernel's VM (4e): made again by the start */
  /* the first start's ExecPS2: the BIOS's vectors again (until main turns
     the kernel's on again, an interrupt must not find the kernel's entry
     with its state half reset); the kernel's own restart keeps its vectors
     and tables (2h-4e-1), interrupts off until its start-up turns them on,
     and its interrupt entry sends them to the BIOS's handlers until
     ksched_init */
  mx_di();
  if (kirq_is_on())
    kirq_keep();
  else
    kirq_off();
  mx__sif_dma_give(); /* the BIOS's SIF1 ring again, for whoever runs next */
  {
    /* mx OS plan 2h-4c, and since 2h-4e-2 the first start too (the loader,
       mxboot or PCSX2, started the kernel by ExecPS2 itself, so it has no
       threads or handlers of the loader's to shed): the kernel starts itself again:
       mxlink_start puts .data back, crt0 clears .bss and sets the stack, on
       the BIOS thread it runs on (its threads and semaphores are its own:
       none of the BIOS's to drop). In user mode, interrupts off, as
       ExecPS2 starts it; .kept stays. */
    static char *argv_kept[1] KEPT;
    argv_kept[0] = boot_path;
#ifdef KTRACE
    if (restarts == 1)
      MX_R64(MX_GS_BGCOLOR) = 0xffffff;
#endif
    mx_dcache_flush_all();
    mx_icache_invalidate_all();
    register u32 a0 __asm__("$4") = 1;
    register char **a1 __asm__("$5") = argv_kept;
    __asm__ volatile(".set push\n.set noreorder\njr %2\nnop\n.set pop"
                     :
                     : "r"(a0), "r"(a1), "r"(mxlink_start)
                     : "memory");
    __builtin_unreachable();
  }
}

void mxlink_restart(void) {
  exec_kill();
  ptab_end_all(-1);
  iop_last = 0; /* ps2link.irx gave up host: for this reset: never kept */
  no_shell = 0;
  service_off = 0;
  crash_return = 0;
  restart();
}

u32 exec_returns(void) { return returns; }
const char *status_program(void) { return last_path; }
s32 exec_last_status(void) { return last_status; }

void exec_started(const char *path) {
  u32 n = strlen(path);
  if (n >= sizeof last_path)
    n = sizeof last_path - 1;
  memcpy(last_path, path, n);
  last_path[n] = 0;
}

/* A program's way back (<mx/loader.h>: maxsdk's mx_exit calls it): runs in
   the program, so only this file's .data and a BIOS call. The restart's
   ExecPS2 drops the program's threads, semaphores and handlers. */
/* step 4c: a process beside the one in front that ended (its mx_exit or a
   crash in one of its threads): the command thread takes it away alone */
static volatile int side_ending;
static void front_back_wake(void);
static void after_program(void);
static void screen(void);
static char *parked_top(void);
int side_end_pending(void) { return side_ending; }
/* a process's end to its parent's event port (kernel version 15; since 55,
   mx OS plan step 9, part 2: by the parent's id, whatever it does now, and
   for an end beside too; a parent that ended before it gave it to its own) */
void end_told(int proc, int status) {
  int par = proc > 0 ? ptab_parent(proc) : 0;
  if (par > 0 && ptab_alive(par)) {
    struct mx_event e = {MX_EVENT_END, proc, status, 0};
    if (kmsg_post(par, &e, sizeof e) >= 0)
      ptab_told(proc); /* it has the status: the entry may go when the table is full */
  }
}
static int sound_stop(u32 proc);
void side_end_now(void) {
  int proc = side_ending;
  sound_stop((u32)proc); /* before its memory is another's */
  int service = exec_side_ended(proc);
  int status = 0;
  ptab_status(proc, &status);
  con_log(status ? CON_RED : CON_GREY, "process %d beside%s ended, exit status %d; the one in front goes on",
          proc, service > 0 ? " (the service)" : "", status);
  kosd_proc_end(proc); /* its notice's picture was its memory */
  end_told(proc, status);
  exec_proc_done(proc);
  ptab_wait_wake(proc);
  front_back_wake(); /* a spawn's starter that waits: the child is gone (as program_ended's) */
  side_ending = 0;
  /* kernel version 61: the front free and none beside goes on (the host's
     program ended beside after its child): the end of the run */
  if (service <= 0 && !exec_running() && !exec_beside_others() && !launch_argc && !ending) {
    returned = 1;
    returns++;
    last_status = (u32)status;
    if (exec_park_service())
      kswap_host_end();
    if (!con_shown()) { /* none is left to take the screen (the manager was the last) */
      con_init();
      screen();
    }
    after_program();
  }
}

/* step 4d (proc_front): the command thread switches; the caller sleeps
   until then (paused with the front when it is the front: back once it is in
   front again). Each request has its number; after each switch every
   waiting caller is woken and looks whether its own is done (one woken
   while its process was paused, or whose wake-up was taken by a later
   request, slept on: the home button's game never came back). */
#define FRONT_WAITERS 8
static volatile int front_want;
static int front_kill;              /* a kill's status + 1 (kproc_front_kill) */
static int front_home;              /* the home button's process (kproc_front_home) */
static int front_keep;              /* the one in front goes on beside (kproc_front_give) */
static int front_free;              /* only while the front is free (a claim of it, version 61) */
/* the front free (kernel version 61): the kernel's text screen until one
   claims it or is given it */
static volatile int free_show;
static volatile int service_up; /* the boot's service gave the front up (kproc_main) */
static volatile int boot_next = -1; /* proc_service's answer; -1: not started yet */
static int service_asked, boot_launch;
static void screen(void);
static volatile u32 front_seq, front_done; /* requests given, done */
static int front_res[FRONT_WAITERS];       /* by request number */
static int front_tid[FRONT_WAITERS];       /* the callers waiting */
int front_pending(void) { return front_want; }
/* kernel version 61: proc in front while the front is free (none in front:
   the one in front ended or gave it up), as at the end of its child */
/* version 63: a spawn's caller asleep until its front is back (launch) */
static volatile int front_back_tid;
static void front_back_wake(void) {
  int t = front_back_tid;
  if (t > 0)
    mx_bios_wakeup_thread(t);
}
static int front_from_free(int id) {
  if (exec_running() || ending || launch_argc || exec_park_top(id) < 0)
    return -1;
  memcpy(last_path, parked_top(), sizeof last_path);
  exec_unpark(0, 0);
  front_back_wake();
  return 0;
}
void front_now(void) {
  int id = front_want;
  int r = !exec_running() ? front_from_free(id) : front_free ? -1 : exec_front_switch(id, last_path, front_keep);
  if (r != 0)
    con_log(CON_GREY, "front to %d (home from %d, kill %d): %d (running %d, free %d)", id, front_home, front_kill, r,
            exec_running(), front_free);
  if (r == 0) {
    status_state(exec_in_shell() ? ST_MENU : ST_RUNNING, last_path);
    front_back_wake();
  }
  /* a kill of a paused one: in front now, it ends as by mx_proc_kill (the
     caller, paused by the switch, is in front again after its end) */
  if (r == 0 && front_kill)
    r = kproc_kill(id, front_kill - 1);
  /* the home button: the shell told once it is in front (before, it ran
     beside and its mx_proc_front found the game still in front) */
  if (r == 0 && front_home) {
    home_hold(); /* the shell's buttons: none until the home button is let go */
    struct mx_event e = {MX_EVENT_HOME, front_home, 0, 0};
    kmsg_post(id, &e, sizeof e);
  }
  front_kill = 0, front_home = 0, front_keep = 0, front_free = 0;
  front_res[front_seq % FRONT_WAITERS] = r;
  front_done = front_seq;
  front_want = 0;
  for (int i = 0; i < FRONT_WAITERS; i++)
    if (front_tid[i])
      mx_bios_wakeup_thread(front_tid[i]);
}
static int front_request(int id, int kill, int home, int keep, int free) {
  int me = mx_bios_get_thread_id(), slot = -1;
  if (id <= 0 || me == cmd_thread_id())
    return -1;
  for (;;) { /* one at a time, and a place to wait */
    int was = mx_di();
    for (int i = 0; slot < 0 && i < FRONT_WAITERS; i++)
      if (!front_tid[i])
        slot = i;
    if (!front_want && slot >= 0) {
      front_tid[slot] = me;
      front_kill = kill, front_home = home, front_keep = keep, front_free = free;
      u32 my = ++front_seq;
      front_want = id;
      mx_irq_restore(was);
      cmd_wake();
      while ((s32)(front_done - my) < 0)
        mx_bios_sleep_thread();
      int r = front_res[my % FRONT_WAITERS];
      front_tid[slot] = 0;
      return r;
    }
    slot = -1;
    mx_irq_restore(was);
    mx_sleep_us(1000);
  }
}
int kproc_front(int id) {
  if (id > 0 && id == end_proc_front())
    return 0;
  return front_request(id, 0, 0, 1, 0); /* the caller beside it (version 61) */
}
/* kernel version 58 (mx OS plan step 9, part 3b): the caller, the one in
   front, gives the front to id (one that waits, is paused or runs beside, not
   the service) and goes on beside it, as Linux's DRM master given up */
int kproc_front_give(int id) {
  int me = ksched_thread_proc(mx_bios_get_thread_id());
  if (id <= 0 || me <= 0 || me != end_proc_front() || id == me)
    return -1;
  return front_request(id, 0, 0, 1, 0);
}
/* <mx/kernel.h>'s proc_shell (version 25): is the caller the shell (in
   front, or beside the one in front) */
/* INIT.ELF (kernel version 46): the kernel's directory's, started once at the
   first start before the service and the shell; its mx_setting_set calls
   are for this boot only (settings.c). 0 not started yet, 1 running, 2 done */
static u32 init_state KEPT;
static char init_path[48] KEPT;
static int init_there(void) {
#ifdef MXLINK_EMU
  return 0;
#else
  if (!exec_resident() || !module_dir[0])
    return 0;
  mx_snprintf(init_path, sizeof init_path, "%sINIT.ELF", module_dir);
  int fd = mx_fio_open(init_path, MX_FIO_RDONLY);
  if (fd < 0)
    return 0;
  mx_fio_close(fd);
  return 1;
#endif
}
int kproc_init(void) {
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  return init_state == 1 && me > 0 && me == end_proc_front();
}

int kproc_shell(void) {
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  if (me <= 0)
    return 0;
  return me == end_proc_front() ? exec_in_shell() : exec_shell_parked() == me;
}
/* Kernel version 33 (mx OS plan step 5a): the graphics are the process in
   front's. The frame code of a process beside it waits here, asleep, until
   its process is in front (the one in front ended, or mx_proc_front or the
   home button brought it there). A paused process's threads are held, so
   only one beside comes here. */
/* Kernel version 61 (mx OS plan step 9, part 3c1): while the front is free
   it claims it (as a program that opens the screen when no one has it); a
   service does not (it never draws). Version 63 (part 3c3): without a
   manager also from an ancestor in front (a spawned game from its shell, as
   a job takes its shell's terminal); with one it waits until given. */
static int manager(void);
static int front_ancestor(int me) {
  int front = exec_running() ? end_proc_front() : 0;
  for (int p = ptab_parent(me), n = 0; front > 0 && p > 0 && n < 16; p = ptab_parent(p), n++)
    if (p == front)
      return 1;
  return 0;
}
void kproc_front_wait(void) {
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  if (me <= 0 || me == exec_service_proc())
    return;
  while (!(exec_running() && me == end_proc_front()) && (end_proc_front() > 0 || exec_proc_parked(me))) {
    if (!exec_running() && kproc_front_claim() == 0)
      return;
    if (!manager() && front_ancestor(me) && front_request(me, 0, 0, 1, 0) == 0)
      return;
    mx_sleep_us(20000);
  }
}
/* step 4d: the home button in process from (home.c, in its thread): the
   shell in front, told by an event (MX_EVENT_HOME) */
/* version 48: is the caller's process in front */
int kproc_in_front(void) {
  int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
  return me <= 0 || end_proc_front() <= 0 || me == end_proc_front();
}
int kproc_front_home(int shell, int from) {
  return from > 0 ? front_request(shell, 0, from, 0, 0) : -1;
}
/* step 4d: mx_proc_kill of a process that waits or is paused: in front
   first (the command thread), then ended there */
int kproc_front_kill(int id, int status) {
  if (id <= 0 || id == ksched_thread_proc(mx_bios_get_thread_id()) || !exec_proc_parked(id) ||
      !ptab_waiting(id))
    return -1;
  return front_request(id, (status & 0xFF) + 1, 0, 1, 0); /* the caller beside (version 61) */
}

void mxlink_return(int status) {
  {
    int me = ksched_active() ? ksched_thread_proc(mx_bios_get_thread_id()) : 0;
    if (me > 0 && me != end_proc_front() && kproc_is_side(me) &&
        mx_bios_get_thread_id() != cmd_thread_id()) {
      ptab_end(me, status);
      while (side_ending) /* one at a time */
        mx_sleep_us(1000);
      side_ending = me;
      cmd_wake();
      for (;;)
        mx_bios_sleep_thread();
    }
  }
  if (exec_in_shell())
    no_shell = 1;
  returned = 1;
  returns++;
  last_status = status;
  ptab_end(end_proc_front(), status);
  /* a libmxk program from the resident mxlink: the command thread ends it,
     without the restart (end.c); this thread waits for that. Only one that
     showed the kernel its interrupt handlers (table version 8): an older
     libmxk's would stay with the BIOS, in the next program's memory. */
  if (exec_on_libmxk() && exec_resident() && end_possible() && end_tables_known() &&
      mx_bios_get_thread_id() != cmd_thread_id()) {
    ending = 1;
    cmd_wake();
    for (;;)
      mx_bios_sleep_thread();
  }
  restart();
}

int end_pending(void) { return ending; }

/* start.c: no BIOS thread or heap set-up after the kernel's own restart
   (2h-4e-1) */
int mx__kernel_kept(void) {
  if (kirq_kept())
    return 1;
  /* started by another kernel without the BIOS (kreplace.h): this one's
     vectors, what that one had read from the BIOS, and its path */
  struct kreplace_handoff *h = kirq_take_over();
  if (!h)
    return 0;
  extern struct mx_args mx__kernel_args;
  kvideo_handoff(h, 1);
  memcpy(sysregs_kept, h->sysregs, sizeof sysregs_kept);
  h->path[sizeof h->path - 1] = 0;
  mx__kernel_args.argc = 1;
  mx__kernel_args.argv[0] = h->path;
  return 1;
}
/* start.c, at the first start: the kernel's vectors before its exception
   handlers are set (they go into its tables), no SetupHeap (2h-4e-2) */
void mx__kernel_early(void) { kirq_on(); }

/* exception.c, after the report of a crash: one of a program the kernel
   started ends that program as its own mx_exit(255) would (the kernel's
   mx_exit has no way back: the BIOS's Exit, a reset, when PCSX2 started the
   kernel) */
void mx__crash_end(int status) {
  if (exec_running())
    mxlink_return(status);
}

/* exception.c: an exception as it comes in (nth 1: in the report of the
   first). Kept over a restart and logged with a hang's report (hang_log): the
   report itself may never reach the host. The instruction there as the CPU's
   data side sees it and as it is in memory: not the same, or the same and
   good, says whose fault it was (the caches, or the code). */
#define NSEEN 4
static struct crash_seen {
  u32 epc, cause, badvaddr, status, ra, sp, asid, core_off, tid, nth, word[3], mem[3];
} seen[NSEEN] KEPT = {{0}};
static u32 nseen KEPT = 0;
void mx__crash_seen(const struct mx_crash *x, int nth) {
  /* the one before had its report: only those with a fault in it stay */
  if (!nth && nseen && nseen <= NSEEN && !seen[nseen - 1].nth)
    nseen--;
  if (nseen >= NSEEN)
    return;
  struct crash_seen *c = &seen[nseen++];
  memset(c, 0, sizeof *c);
  c->epc = x->epc, c->cause = x->cause, c->badvaddr = x->badvaddr, c->status = x->status;
  c->ra = x->ra, c->sp = x->sp;
  c->asid = mx__asid, c->core_off = mx__core_off, c->nth = (u32)nth;
  c->tid = ksched_active() ? (u32)mx_bios_get_thread_id() : 0;
  if (c->epc < MX_CORE_LO + 4 || c->epc >= MX_KERNEL_HI - 8 || (c->epc & 3))
    return;
  for (u32 i = 0; i < 3; i++) {
    const u32 *at = (const u32 *)(uintptr_t)(c->epc - 4 + 4 * i);
    c->mem[i] = *(const volatile u32 *)MX_UNCACHED(at);
    if (x->code != 2) /* else the address itself is what is not there */
      c->word[i] = *(const volatile u32 *)at;
  }
}
static void seen_log(void) {
  if (nseen && !seen[nseen - 1].nth)
    nseen--; /* its report came */
  for (u32 i = 0; i < nseen; i++) {
    const struct crash_seen *c = &seen[i];
    con_log(CON_RED, "%s: thread %u epc %08x cause %08x address %08x status %08x", c->nth ? "fault in its report" : "exception",
            c->tid, c->epc, c->cause, c->badvaddr, c->status);
    con_log(CON_RED, "  ra %08x sp %08x asid %u core off %08x", c->ra, c->sp, c->asid, c->core_off);
    con_log(CON_RED, "  code %08x %08x %08x in memory %08x %08x %08x", c->word[0], c->word[1], c->word[2], c->mem[0],
            c->mem[1], c->mem[2]);
  }
  nseen = 0;
}

/* In the report of exception.c, on the kernel's stack. */
void mx__crash_kept(struct mx_crash *c) {
  const char *const *np = exec_note();
  const char *note = np && *np ? *np : c->note;
  if (note && ((u32)(uintptr_t)note < MX_CORE_LO || (u32)(uintptr_t)note >= MX_KERNEL_HI))
    note = 0; /* not in core */
  u32 n = 0;
  for (; note && note[n] && n < sizeof crash_note - 1; n++)
    crash_note[n] = note[n];
  crash_note[n] = 0;
  c->note = n ? crash_note : 0;
  crash = *c;
  crash_return = returns + 1;
  /* on the screen at once: the report after this goes to the host, through
     the SIF, which may be what is broken */
  con_line(ROW_LAST + 1, CON_RED, "Crash:  %s at %08x, address %08x, ra %08x", c->what, c->epc,
           c->badvaddr, c->ra);
  mx__fio_crash();
}

/* What a hang left behind, for the host: lines kept over the restart (a
   host's reset of a program that hangs) and logged when the host starts its next program
   (exec.c). Not logged at once: the log's host copy goes through the SIF,
   which may be what is stuck. */
#define HANG_LINES 40
static char hang_kept[HANG_LINES][112] KEPT = {{0}};
static u32 hang_n KEPT = 0;
void hang_note(const char *line) {
#ifdef MXLINK_EMU
  mx_printf("mxkernel: %s\n", line); /* PCSX2: no host link to keep it for */
#endif
  if (hang_n < HANG_LINES)
    mx_snprintf(hang_kept[hang_n++], sizeof hang_kept[0], "%s", line);
}
/* the threads as they are, at the host's reset while a program runs */
void hang_threads(void) {
  char line[112];
  /* the front: who is there, a switch asked or under way, who waits for it */
  mx_snprintf(line, sizeof line, "front: proc %d (running %d) shell parked %d manager %d; asked %d (seq %u done %u) waiters",
              end_proc_front(), exec_running(), exec_shell_parked(), kproc_manager(), front_want, front_seq,
              front_done);
  for (int i = 0; i < FRONT_WAITERS; i++)
    if (front_tid[i]) {
      u32 n = (u32)strlen(line);
      mx_snprintf(line + n, sizeof line - n, " %d", front_tid[i]);
    }
  hang_note(line);
  for (int i = 1; i < 64; i++)
    if (ksched_describe(i, line, sizeof line))
      hang_note(line);
  /* the SIF: what came in last, who sleeps on what */
  int mx__sif_dbg_line(u32 i, char *buf, u32 size);
  for (u32 i = 0;; i++) {
    int r = mx__sif_dbg_line(i, line, sizeof line);
    if (!r)
      break;
    if (r > 0)
      hang_note(line);
  }
  /* the VM's last exception and the TLB: a miss that comes again and again */
  extern u32 mx__vm_dbg_last[12];
  u32 mx__vm_dbg_slot(u32 i);
  u32 mx__vm_dbg_refills(void);
  void tlb_dump_entry(u32 i, u32 o[4]);
  const u32 *d = mx__vm_dbg_last;
  u32 bad, hi, epc;
  __asm__ volatile("mfc0 %0, $8\n\tmfc0 %1, $10\n\tmfc0 %2, $14" : "=&r"(bad), "=&r"(hi), "=&r"(epc));
  mx_snprintf(line, sizeof line, "VM last: va %08x epc %08x cause %08x x%u page %u lo %08x fl/fr/pin %08x slot %u",
              d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
  hang_note(line);
  mx_snprintf(line, sizeof line, "  space %u asid %u status %08x npages %u refills %u; now BadVAddr %08x EntryHi %08x "
              "EPC %08x asid %u", d[8], d[9], d[10], d[11], mx__vm_dbg_refills(), bad, hi, epc, (u32)mx__asid);
  hang_note(line);
  {
    extern u32 ksched_dbg_wait[6];
    const u32 *t = ksched_dbg_wait;
    if (t[5]) {
      mx_snprintf(line, sizeof line, "waits inside a handler: %u; first: handler id %u (proc %u, %u) thread %u sema %d",
                  t[5], t[0], t[1], t[4], t[2], (int)t[3]);
      hang_note(line);
    }
  }
  {
    extern u32 mx__vm_dbg_stale[1 + 4 * 6];
    const u32 *t = mx__vm_dbg_stale;
    mx_snprintf(line, sizeof line, "VM stale entries %u; first: kind %u page %u entry %u held %u space %u at %u",
                t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
    hang_note(line);
  }
  for (u32 i = 0; i < 48; i++) {
    u32 o[4];
    tlb_dump_entry(i, o);
    if ((!((o[2] | o[3]) & 2) || (o[2] & o[3] & 1)) && !mx__vm_dbg_slot(i))
      continue; /* not valid or global (the BIOS's, a core), and not the VM's */
    mx_snprintf(line, sizeof line, "TLB %2u: pm %05x hi %08x lo %08x %08x page+1 %u", i, o[0] >> 12, o[1], o[2],
                o[3], mx__vm_dbg_slot(i));
    hang_note(line);
  }
}
void hang_log(void) {
  /* the last program's crash (its report to the host may be lost) and the
     VM's pool, for the host's log */
  if (crash_return && crash_return == returns)
    con_log(CON_RED, "last crash: %s at %08x, address %08x, ra %08x, sp %08x, trace %08x %08x %08x %08x",
            crash.what ? crash.what : "?", crash.epc, crash.badvaddr, crash.ra, crash.sp, crash.trace[0],
            crash.trace[1], crash.trace[2], crash.trace[3]);
  {
    extern u32 ksched_dbg_none[6];
    static u32 none_shown KEPT = 0;
    const u32 *t = ksched_dbg_none;
    if (t[0] != none_shown)
      con_log(CON_RED, "no thread to run (%u times): idle %08x cur %08x sema/id %08x idle epc %08x ra %08x", t[0],
              t[1], t[2], t[3], t[4], t[5]);
    none_shown = t[0];
  }
  if (mx_vm_active()) {
    struct mx_vm_stats v;
    mx_vm_stats(&v);
    u32 mx__vm_moves(void);
    extern u32 mx__vm_core_refills;
    con_log(CON_GREY, "VM pool: %u frames, %u free, %u pinned, %u moved, %u core refills beside",
            v.frames, v.free_frames, v.pinned_frames, mx__vm_moves(), mx__vm_core_refills);
    /* who holds them (mx OS plan step 6): the kernel, then each process */
    static struct mx_proc_mem pm[9];
    int n = ptab_memory(pm, 9);
    for (int i = 0; i < n && i < 9; i++) {
      char name[24] = "the kernel";
      if (pm[i].id)
        ptab_name(pm[i].id, name, sizeof name);
      u32 runs = pm[i].id ? kproc_side_runs(pm[i].id) : ~0u;
      con_log(CON_GREY, "  %s: core %u (fast %u) pinned %u paged %u frames%s", name, pm[i].core, pm[i].fast,
              pm[i].pinned, pm[i].paged, !pm[i].id ? "" : pm[i].state == MX_PROC_FRONT ? "" : "  (not in front)");
      if (runs != ~0u)
        con_log(CON_GREY, "    beside: ran %u times", runs);
    }
  }
  {
    extern u32 ksched_dbg_wait[6];
    static u32 shown KEPT = 0;
    const u32 *t = ksched_dbg_wait;
    if (t[5] != shown)
      con_log(CON_YELLOW, "waits inside a handler: %u; first: handler id %u (proc %u, %u) thread %u sema %d",
              t[5], t[0], t[1], t[4], t[2], (int)t[3]);
    shown = t[5];
  }
  seen_log();
  if (!hang_n)
    return;
  con_log(CON_YELLOW, "before the restart (a reset while a program ran):");
  for (u32 i = 0; i < hang_n && i < HANG_LINES; i++)
    con_log(CON_YELLOW, "  %s", hang_kept[i]);
  hang_n = 0;
}

#ifdef KWATCH
/* make KWATCH=1 (a test build): dev.c's vblank hook found the command
   thread woken and not come for 5 s; this thread (priority 2) puts the
   console on and writes the threads, the front and the SIF on the TV, a
   line a row from the top, then makes the background green. */
static int kwatch_sema = -1;
static u8 kwatch_stack[8192] __attribute__((aligned(16)));
void kwatch_fire(void) {
  if (kwatch_sema >= 0)
    mx_bios_isignal_sema(kwatch_sema);
}
static u32 kwatch_row;
static char kwatch_kept[80][128]; /* also to the host, every 3 s (the TV may be unreadable) */
static void kwatch_line(u32 rgb, const char *fmt, ...) {
  char *buf = kwatch_kept[kwatch_row < 80 ? kwatch_row : 79];
  va_list ap;
  va_start(ap, fmt);
  mx_vsnprintf(buf, sizeof kwatch_kept[0], fmt, ap);
  va_end(ap);
  con_text(0, kwatch_row++, rgb, buf);
}
static void kwatch_thread(void *arg) {
  (void)arg;
  mx_bios_wait_sema(kwatch_sema);
  con_init();
  char line[128];
  kwatch_line(CON_RED, "KWATCH: command thread not back for 5 s; returns %u restarts %u", returns, restarts);
  kwatch_line(CON_YELLOW, "front: proc %d (running %d) shell parked %d manager %d; asked %d (seq %u done %u)",
              end_proc_front(), exec_running(), exec_shell_parked(), kproc_manager(), front_want, front_seq,
              front_done);
  for (int i = 1; i < 64; i++)
    if (ksched_describe(i, line, sizeof line))
      kwatch_line(CON_WHITE, "%s", line);
  int mx__sif_dbg_line(u32 i, char *buf, u32 size);
  for (u32 i = 0;; i++) {
    if (i >= 1 && i <= 6)
      continue; /* the older received packets: no room */
    int r = mx__sif_dbg_line(i, line, sizeof line);
    if (!r)
      break;
    if (r > 0)
      kwatch_line(CON_CYAN, "%s", line);
  }
  extern u32 mx__vm_dbg_last[12];
  const u32 *d = mx__vm_dbg_last;
  kwatch_line(CON_GREY, "VM last: va %08x epc %08x cause %08x x%u page %u", d[0], d[1], d[2], d[3], d[4]);
  MX_R64(MX_GS_BGCOLOR) = 0x00ff00; /* green: written */
  for (u32 round = 0;; round++) {
    for (u32 i = 0; i < kwatch_row && i < 80; i++)
      mx_printf("KW%u %s\n", round, kwatch_kept[i]);
    mx_sleep_us(3000000);
  }
}
static void kwatch_start(void) {
  extern char _gp[];
  struct {
    s32 count, max_count, init_count, wait_threads;
    u32 attr, option;
  } sp = {0, 1, 0, 0, 0, 0};
  kwatch_sema = mx_bios_create_sema(&sp);
  struct {
    int status;
    void *func, *stack;
    int stack_size;
    void *gp;
    int initial_priority, current_priority;
    u32 attr, option;
  } tp = {0, (void *)kwatch_thread, kwatch_stack, sizeof kwatch_stack, _gp, 2, 0, 0, 0};
  int tid = mx_bios_create_thread(&tp);
  if (tid >= 0)
    mx_bios_start_thread(tid, 0);
}
#endif

/* sif.c: a SIF wait of over 3 s (1 the send, 2 the answer). On the screen
   and kept for the host (hang_note): the log's host copy would go through
   the SIF that is stuck. */
void mx__sif_stuck(int where) {
  extern u32 mx__sif_stuck_detail[8];
  extern u32 mx__sif_rx_log[8][2], mx__sif_rx_n, mx__sif_rx_count, mx__sif_rx_empty, mx__sif_rx_running;
  const u32 *x = mx__sif_stuck_detail;
  con_line(ROW_LAST + 1, CON_YELLOW, "SIF stuck %s: client %05x fno %x pkt %u busy %04x d/s/sema %x tid %d",
           where == 1 ? "send" : "answer", x[0] & 0xFFFFF, x[2], x[3], x[4], x[5], (int)x[6]);
  char line[2][96];
  mx_snprintf(line[0], sizeof line[0], "SIF stuck %s: client %05x server %x fno %x pkt %u busy %04x d/s/sema %x",
              where == 1 ? "send" : "answer", x[0] & 0xFFFFF, x[1], x[2], x[3], x[4], x[5]);
  hang_note(line[0]);
  mx_snprintf(line[0], sizeof line[0], "  tid %d, deferred/given up %08x", (int)x[6], x[7]);
  hang_note(line[0]);
  for (int r = 0; r < 2; r++) {
    u32 n = 0;
    if (r == 0)
      n = (u32)mx_snprintf(line[r], sizeof line[r], "rx %u empty %u run %u:", mx__sif_rx_count, mx__sif_rx_empty,
                           mx__sif_rx_running);
    for (int k = 0; k < 4; k++) {
      u32 i = r * 4 + k, at = (mx__sif_rx_n - 8 + i) % 8; /* oldest first */
      const u32 *l = mx__sif_rx_log[at];
      n += (u32)mx_snprintf(line[r] + n, sizeof line[r] - n, " %06x/%05x", l[0], l[1] & 0xFFFFF);
    }
    con_line(ROW_LAST + 2 + r, CON_YELLOW, "%s", line[r]);
    hang_note(line[r]);
  }
#ifdef MXLINK_EMU
  hang_threads(); /* PCSX2: the rest at once */
#endif
}

int mxlink_crash(struct mx_crash *c) {
  if (!crash_return || crash_return != returns)
    return 0;
  *c = crash;
  return 1;
}

/* the path of the last program that waits for one it started (step 2c) or
   runs beside it: in its record (exec.c, its own memory since step 4d) */
static char *parked_top(void) { return exec_park_path(); }

/* in a service's thread: the program in launch_args started in front by the
   command thread, waited for: its process, -1 if it did not start */

/* the program in front when a service has none of its own: the shell, or on
   PCSX2 host:mxload.txt's; 0: none */
static u32 default_args(char *to, u32 max, int *argc);

int mx__fio_join(const char *dir, const char *path, char *out, u32 room);

/* in the caller's thread: path in its working directory, in out */
static int caller_path(const char *path, char *out, u32 room) {
  return mx__fio_join(ptab_cwd(ksched_thread_proc(mx_bios_get_thread_id())), path, out, room);
}

/* the next start beside is a run in front (kernel version 67): set and read
   by the starting thread within launch */
static int run_in_front;
static int launch(int argc, const char *args, u32 args_len, const char *swap, int beside,
                  const char *dir) {
  /* only the one in front starts a program in front (a service has its own
     way, below). One beside whose program in front has ended (its child:
     gone from the process list at once, ptab_end) while the kernel still
     cleans up after it waits until it is in front again, then starts (as
     Linux's fork right after a child's exit). Before anything here is
     written: a start from beside went into that cleanup (exec_park took the
     ended one's state for its own), and the PS2 hung (k96_ends zombie). */
  if (mx_bios_get_thread_id() != cmd_thread_id()) {
    int me = ksched_thread_proc(mx_bios_get_thread_id());
    for (int w = 0; w < 5000 && me > 0 && me != end_proc_front() && exec_proc_parked(me) &&
                    (ending || (exec_running() && end_proc_front() > 0 && !ptab_alive(end_proc_front())));
         w++)
      mx_sleep_us(1000);
    /* kernel version 61: with the front free, one beside claims it first */
    /* kernel version 64: the front free whoever it was last (end_proc_front
       keeps the one that gave it up: a service without a shell to end,
       its start refused) */
    int claimed = 0;
    if (me > 0 && !exec_running())
      claimed = kproc_front_claim() == 0 ? 1 : -1;
    if (me > 0 && (me != end_proc_front() || !exec_running())) {
      /* the reason in the log (shown while the front is free) */
      con_log(CON_RED, "a start by process %d refused: not in front (in front %d%s; claim %d; ending %d)", me,
              end_proc_front(), exec_running() ? "" : ", the front free", claimed, (int)ending);
      return -1;
    }
  }
  /* kernel version 61: a start that waits for the program's end (mxlink_launch,
     mxlink_launch_beside) is a spawn and a wait: the caller goes on beside,
     as every starter */
  if (beside < 2 && mx_bios_get_thread_id() != cmd_thread_id()) {
    run_in_front = 1; /* its main once it is in front (kproc_main) */
    int child = launch(argc, args, args_len, swap, 2, dir);
    run_in_front = 0; /* also when it was refused before its start */
    int st = -1;
    /* version 63: started beside as every spawn, then given the front (a
       start that waits for its end is a run in front, as system()) */
    if (child > 0)
      kproc_front_give(child);
    if (child > 0 && kproc_wait(child, &st, 0) != 1)
      st = -1;
    /* back in front, as these calls promise, when the front is free */
    if (!exec_running() || ksched_thread_proc(mx_bios_get_thread_id()) == end_proc_front())
      kproc_front_claim();
    return st;
  }
  u32 n = swap ? strlen(swap) : 0;
  if (n >= sizeof launch_swap)
    n = 0;
  memcpy(launch_swap, swap ? swap : "", n);
  launch_swap[n] = 0;
  /* kernel version 40: its ELF's path in the caller's working directory (as
     Linux's execve), and its directory: dir in the caller's, else the
     caller's (a service's start: the ELF's) */
  if (args_len > sizeof launch_args)
    args_len = sizeof launch_args;
  u32 n0 = 0;
  while (n0 < args_len && args[n0])
    n0++;
  if (n0 >= args_len || caller_path(args, launch_args, sizeof launch_args) < 0) {
    con_log(CON_RED, "a start refused: its path (%u of %u bytes) in the caller's directory", n0, args_len);
    return -1;
  }
  u32 p0 = (u32)strlen(launch_args) + 1;
  if (p0 + args_len - n0 - 1 > sizeof launch_args) {
    con_log(CON_RED, "a start refused: its arguments too long (%u bytes)", args_len);
    return -1;
  }
  memcpy(launch_args + p0, args + n0 + 1, args_len - n0 - 1);
  args_len = p0 + args_len - n0 - 1;
  launch_len = args_len;
  if (dir) {
    if (caller_path(dir, launch_dir, sizeof launch_dir - 1) < 0) {
      con_log(CON_RED, "a start refused: its directory %s", dir);
      return -1;
    }
    u32 d = (u32)strlen(launch_dir);
    if (d && launch_dir[d - 1] != '/' && launch_dir[d - 1] != ':')
      launch_dir[d] = '/', launch_dir[d + 1] = 0;
  } else if (exec_service_caller()) {
    /* a service starts programs for others (the host's, the shell): in
       their ELF's directory */
    launch_dir[0] = 0;
  } else {
    const char *c = ptab_cwd(ksched_thread_proc(mx_bios_get_thread_id()));
    u32 d = (u32)strlen(c);
    memcpy(launch_dir, c, d < sizeof launch_dir ? d + 1 : 1);
    if (d >= sizeof launch_dir)
      launch_dir[0] = 0;
  }
  exec_dir(launch_dir);
  /* a service's start (kernel version 62: the ordinary way, the free front
     claimed above) is a host's run: the text screen after it (version 20),
     its swap file on host: (mxlink's app: host:mxswap.txt) */
  if (exec_service_caller()) {
    no_shell = 1;
    if (!strncmp(launch_swap, "host:", 5))
      kswap_host(launch_swap);
  }
  /* kernel version 67: a spawn is started beside and stays there; the
     caller stays in front all along (its handlers too: a shell's beam
     racing strips went on no more while the other was loaded in front) */
  if (beside == 2 && mx_bios_get_thread_id() != cmd_thread_id()) {
    /* the modules loaded so far (the shell's USB drivers) stay: the
       caller's end later keeps the IOP when none came after this (as the
       park's way below); without it a shell's end restarted the kernel and
       the host link with it */
    if (iop_last)
      iop_last = mx_iop_last_module();
    exec_swap(launch_swap[0] ? launch_swap : 0);
    exec_parent(ksched_thread_proc(mx_bios_get_thread_id()));
    int front_first = run_in_front;
    run_in_front = 0;
    return cmd_launch_side(argc, launch_args, launch_len, front_first);
  }
  /* a program with its core at a run of its own and without VM waits for
     the other, in its own thread (not the command thread's takeover) */
  if (mx_bios_get_thread_id() != cmd_thread_id() && exec_park(beside != 0) == 0) {
    memcpy(parked_top(), last_path, sizeof last_path);
    pads_close();
    /* the modules this one loaded (the shell's USB drivers) stay for it: the
       other's end keeps the IOP when that loaded none of its own; else its
       reset and the restart ended this one too */
    if (iop_last)
      iop_last = mx_iop_last_module();
    exec_swap(launch_swap[0] ? launch_swap : 0);
    exec_park_wait_set();
    exec_parent(ksched_thread_proc(mx_bios_get_thread_id()));
    /* kernel version 63 (mx OS plan step 9, part 3c3): a spawn never gives
       the front: the program runs beside from its main (as proc_spawn_bg's)
       and claims the front when it opens the screen (front_wait) */
    if (beside == 2)
      exec_bg(1);
    cmd_launch(argc, launch_args, launch_len);
    if (beside == 2) {
      /* spawn: back once it runs, with its process; -1 if it did not start
         (exec_unpark(-1): this one is in front again) */
      int child;
      while (!(child = exec_park_child()) && !exec_park_done())
        mx_bios_sleep_thread();
      exec_bg(0);
      exec_park_wait_clear(); /* its end wakes only whoever waits for it */
      /* version 63: back once the front is this one's again (the program
         gives it back before its main, kproc_main), so that a give or a
         start right after this one finds it in front. Asleep until the
         command thread has made that switch (front_back_wake): a thread that
         woke every millisecond while its process was switched in and out
         left the scheduler a thread without a context (k46_spawnloop) */
      int me = ksched_thread_proc(mx_bios_get_thread_id());
      front_back_tid = mx_bios_get_thread_id();
      while (child && !exec_park_done() && ptab_alive(child) && !(exec_running() && end_proc_front() == me))
        mx_bios_sleep_thread();
      front_back_tid = 0;
      return child && !exec_park_done() ? child : -1;
    }
    while (!exec_park_done()) {
      /* not beside it: this program's memory is not mapped while the other
         runs, so this thread must not run (exec_unpark releases it) */
      if (!beside)
        ksched_hold_self_unless(exec_park_done_flag());
      mx_bios_sleep_thread();
    }
    return exec_park_status();
  }
  if (beside)
    return -1;
  /* in its place: its VM ends here (libmxk leaves it to the kernel, which
     may keep it for a program that waits, phase 3a) */
  mx__vm_shutdown();
  mx__vm_swap_close();
  launch_argc = argc;
  launch_cleanup = 1;
  cleanup_gone = end_proc_front();
  restart();
}

int mxlink_launch(int argc, const char *args, u32 args_len, const char *swap) {
  return launch(argc, args, args_len, swap, 0, 0);
}
/* step 2e-2: the caller's other threads go on beside the other (kproc.c) */
int mxlink_launch_beside(int argc, const char *args, u32 args_len, const char *swap) {
  return launch(argc, args, args_len, swap, 1, 0);
}
/* step 2e-3 (kernel version 14): as launch_beside, the caller back at once
   with the other's process */
int kproc_spawn(int argc, const char *args, u32 args_len, const char *swap) {
  return launch(argc, args, args_len, swap, 2, 0);
}
/* kernel version 40: in the directory dir */
int kproc_spawn_in(const char *dir, int argc, const char *args, u32 args_len, const char *swap) {
  return launch(argc, args, args_len, swap, 2, dir);
}
/* kernel version 59 (mx OS plan step 9, part 3b2): a start in the
   background. Started in front as by spawn, the program gives the front back
   to the caller before its main (kproc_main: the caller's picture stays, the
   display is not turned off), and runs beside it. The caller is back at once
   with its process, as from spawn, and in front again soon after. */
int kproc_spawn_bg(const char *dir, int argc, const char *args, u32 args_len, const char *swap) {
  exec_bg(1);
  int r = launch(argc, args, args_len, swap, 2, dir && dir[0] ? dir : 0);
  exec_bg(0);
  return r;
}
/* The front's manager (kernel version 60, mx OS plan step 9, part 3b3): one
   process at a time decides who is in front, as Linux's logind and
   compositor; the role ends with it. Without one an ancestor of the one in
   front may claim it (a shell from its game). Since version 61 (part 3c1)
   the end of the one in front leaves the front free (no front history): any
   process may claim it then, as a program opens the screen when no one has
   it. */
static int front_mgr;
static int manager(void) { return front_mgr > 0 && ptab_alive(front_mgr) ? front_mgr : 0; }
int kproc_manager(void) { return manager(); }
static int caller_proc(void) { return ksched_thread_proc(mx_bios_get_thread_id()); }
int kproc_front_manager(void) {
  int me = caller_proc(), m = manager();
  if (me <= 0 || (m && m != me))
    return -1;
  front_mgr = me;
  return 0;
}
/* the manager: the front to id; the one in front goes on beside */
int kproc_front_take(int id) {
  int me = caller_proc();
  if (me <= 0 || me != manager() || id <= 0)
    return -1;
  if (id == end_proc_front())
    return 0;
  return front_request(id, 0, 0, 1, 0);
}
/* the front to the caller: when it is free (version 61), the manager, or
   without one an ancestor of the one in front; the one in front goes on
   beside */
int kproc_front_claim(void) {
  int me = caller_proc(), front = end_proc_front();
  if (me <= 0)
    return -1;
  if (me == front && exec_running())
    return 0;
  if (!exec_running())
    return front_request(me, 0, 0, 1, 1);
  int m = manager(), may = m == me;
  for (int p = front > 0 ? ptab_parent(front) : 0, n = 0; !m && p > 0 && n < 16; p = ptab_parent(p), n++)
    if (p == me)
      may = 1;
  return may ? front_request(me, 0, 0, 1, 0) : -1;
}
/* the one in front gives the front up: to the manager, without one (kernel
   version 61) the front is free (the kernel's text screen until one claims
   it); it goes on beside */
int kproc_front_release(void) {
  int me = caller_proc();
  if (me <= 0 || me != end_proc_front() || !exec_running() ||
      mx_bios_get_thread_id() == cmd_thread_id())
    return -1;
  int to = manager();
  if (to && to != me)
    return front_request(to, 0, 0, 1, 0);
  /* in its own thread, as a start beside does (launch) */
  if (exec_park(1) < 0)
    return -1;
  exec_park_released();
  memcpy(parked_top(), last_path, sizeof last_path);
  pads_close();
  free_show = 1;
  cmd_wake();
  return 0;
}
/* kernel version 65: none in front. With a manager it chooses who comes:
   the display off until that one's first picture (no console between a
   game and the shell); without one the console, as Linux's fbcon while no
   process has the screen. */
static void free_screen(void) {
  if (manager()) {
    con_hide();
    home_display_off();
    return;
  }
  con_init();
  screen();
}
/* the command thread: the front was given up, none in front */
int free_pending(void) { return free_show; }
void free_now(void) {
  free_show = 0;
  if (exec_running())
    return;
  free_screen();
  status_state(exec_beside_others() ? ST_FREE : ST_READY, 0);
  mx_debug_flush();
  mx_debug_sinks(MX_SINK_SIO | MX_SINK_TTY); /* none in front: the kernel's log to the host again */
  if (service_up) {
    /* the service runs beside: the program in front that comes next (the
       shell), as proc_service started it before version 62 */
    service_up = 0;
    int argc = 0;
    launch_len = default_args(launch_args, sizeof launch_args, &argc);
    exec_dir(0); /* the shell: in its ELF's directory */
    if (!argc) {
      boot_next = 0;
      return;
    }
    exec_swap(0);
    boot_launch = 1;
    cmd_launch(argc, launch_args, launch_len);
  }
}

/* libmxk before main (kernel version 59): one started in the background
   gives the front to its starter now */
void kproc_main(void) {
  int me = ksched_thread_proc(mx_bios_get_thread_id());
  int how = me > 0 ? ptab_bg_take(me) : 0;
  if (!how)
    return;
  /* kernel version 67: a run in front (its starter waits for its end, as
     system()): started beside, its main once its starter gave it the front
     (at most 5 s) */
  if (how == 2) {
    for (int w = 0; w < 5000 && me != end_proc_front() && ptab_alive(me); w++)
      mx_sleep_us(1000);
    return;
  }
  int par = ptab_parent(me);
  if (par > 0 && kproc_front_give(par) < 0)
    con_log(CON_RED, "process %d: the front not given back to %d", me, par);
  /* the kernel's own (the boot's service, version 62): the front free, and
     the boot goes on (free_now: the shell, on PCSX2 host:mxload.txt's) */
  if (par <= 0) {
    if (ptab_is_service(me))
      service_up = 1, service_try = 0;
    if (kproc_front_release() < 0)
      con_log(CON_RED, "process %d: the front not given up", me);
  }
}

/* proc_service (kernel version 18; since 62 information only: the kernel
   starts a service in the background, and the boot goes on by itself): for
   a service, once, the process the boot started after it (the shell, on
   PCSX2 host:mxload.txt's), 0 none; -1 for another caller or again. */
int kproc_service(void) {
  if (!exec_service_caller() || service_asked)
    return -1;
  service_asked = 1;
  /* still in front (its libmxk did not give the front up before its main):
     now, and the boot goes on */
  int me = ksched_thread_proc(mx_bios_get_thread_id());
  if (me == end_proc_front() && exec_running()) {
    ptab_bg_take(me);
    service_up = 1, service_try = 0;
    kproc_front_release();
  }
  while (boot_next < 0)
    mx_sleep_us(10000);
  return boot_next;
}
/* cmd.c: the boot's program after the service started (its process) or did
   not (0) */
void boot_started(int proc) {
  if (boot_launch)
    boot_next = proc > 0 ? proc : 0, boot_launch = 0;
}

/* proc_kill: the program in front ended by another process as if it had
   called mx_exit(status), without the restart (which would end the caller
   too): -1 when that cannot be */

int kproc_kill(int id, int status) {
  /* one beside, the service too (mx OS plan step 9, part 2): it ends alone,
     as when it ends itself there (mxlink_return) */
  if (id > 0 && id != end_proc_front() && kproc_is_side(id)) {
    if (id == ksched_thread_proc(mx_bios_get_thread_id()) ||
        mx_bios_get_thread_id() == cmd_thread_id() || !ptab_alive(id))
      return -1;
    ptab_end(id, status & 0xFF);
    while (side_ending) /* one at a time */
      mx_sleep_us(1000);
    side_ending = id;
    cmd_wake();
    return 0;
  }
  /* one that waits or is paused (step 4d): in front first */
  if (id > 0 && id != end_proc_front() && exec_proc_parked(id) &&
      mx_bios_get_thread_id() != cmd_thread_id())
    return kproc_front_kill(id, status);
  if (id <= 0 || id != end_proc_front() || id == ksched_thread_proc(mx_bios_get_thread_id()) ||
      !exec_running() || !exec_on_libmxk() || !exec_resident() || !end_possible() ||
      !end_tables_known() || ending)
    return -1;
  returned = 1;
  returns++;
  last_status = (u32)status & 0xFF;
  ptab_end(id, (int)last_status);
  /* kernel version 20: a service (the host link) ended it: the text screen
     after it, not the shell, until the next reset */
  if (exec_service_caller())
    no_shell = 1;
  ending = 1;
  cmd_wake();
  return 0;
}

void mxlink_takeover(int argc, const char *args, u32 args_len) {
  exec_kill();
  no_shell = 1;
  mxlink_launch(argc, args, args_len, 0); /* from the command thread: the restart */
  __builtin_unreachable();
}

void mxlink_host_run(void) { no_shell = 1; }

static int module_open(u32 i) {
  char path[48];
  u32 n = strlen(module_dir), l = strlen(module_names[i]);
  memcpy(path, module_dir, n);
  memcpy(path + n, module_names[i], l);
  memcpy(path + n + l, ".irx", 5);
  return mx_fio_open(path, MX_FIO_RDONLY);
}

/* Can the card be read now? The first access takes the card a while. The
   bundle has no module files in its directory, which its boot waited for
   (bundle_settings). */
static int card_ready(void) {
#ifdef MXOS_BUNDLE
  return 1;
#endif
  u32 timeouts = mx__sif_timeouts;
  for (int i = 0; i < 20; i++) {
    int fd = module_open(0);
    if (fd >= 0) {
      mx_fio_close(fd);
      return 1;
    }
    /* an IOP that did not answer (the limit of read_modules): not 20 times */
    if (mx__sif_timeouts != timeouts)
      return 0;
    mx_delay_us(100000);
  }
  return 0;
}

#ifndef MXOS_BUNDLE
/* the IOP reset, with the ROM's card drivers: 0 when it reads the card */
static int rom_card(void) {
  return mx_iop_reset("") < 0 || mx_iop_load_module("rom0:SIO2MAN") < 0 ||
                 mx_iop_load_module("rom0:MCMAN") < 0 || mx_iop_load_module("rom0:MCSERV") < 0 ||
                 !card_ready()
             ? -1
             : 0;
}
#endif

#ifdef MXOS_BUNDLE
void kvideo_setting(void);
int ksetting_get(const char *key, char *value, u32 room);
int ksetting_set(const char *key, const char *value);
static void read_conf(void);
/* The settings again from the kernel's directory once its own drivers read
   it: a loader resets the IOP before it starts a program (wLaunchELF), so
   the first start's read through the loader's IOP found no USB drive. The
   stick is waited for (at most 15 s); without a SETTINGS.DAT the release's
   own: DHCP, 1080i, the shell in MXSHELL/, the system folder the one above
   the kernel's. Before the video and the network are set up. */
static void bundle_settings(void) {
  char dir[sizeof module_dir];
  u32 n = (u32)strlen(module_dir);
  memcpy(dir, module_dir, n + 1);
  if (n > 1 && dir[n - 1] == '/' && dir[n - 2] != ':')
    dir[n - 1] = 0;
  int found = 0;
  for (int i = 0; i < 150 && !found; i++) {
    int fd = mx_fio_dopen(dir);
    if (fd >= 0) {
      mx_fio_dclose(fd);
      found = 1;
    } else
      mx_delay_us(100000);
  }
  if (!found)
    con_log(CON_RED, "%s: not there (no USB drive?)", dir);
  settings_load(module_dir);
  read_conf();
  char v[MX_SETTING_VALUE];
  if (ksetting_get("system.root", v, sizeof v) <= 0) {
    /* usb0:/PS2MAX/MXOS/ -> usb0:/PS2MAX */
    u32 k = n > 0 ? n - 1 : 0;
    while (k && module_dir[k - 1] != '/' && module_dir[k - 1] != ':')
      k--;
    if (k > 1 && module_dir[k - 1] == '/' && module_dir[k - 2] != ':')
      k--;
    if (k && k < sizeof v) {
      memcpy(v, module_dir, k);
      v[k] = 0;
      ksetting_set("system.root", v);
    }
  }
  static const char *const defaults[][2] = {
      {"shell.path", "MXSHELL/MXSHELL.ELF"}, {"net.mode", "dhcp"},
      {"video.mode", "1080i"},               {"video.out", "component"},
      {"video.confirm", "1080i component"},
  };
  for (u32 i = 0; i < sizeof defaults / sizeof defaults[0]; i++)
    if (ksetting_get(defaults[i][0], v, sizeof v) <= 0)
      ksetting_set(defaults[i][0], defaults[i][1]);
  kvideo_setting();
}

/* make bundle (a USB release, started by a loader): the modules are in the
   kernel's ELF, a segment of their own below the kernel (the Makefile's
   bundle.S), loaded by the loader with the kernel and read here once, at
   the boot: the VM takes that memory after it. No IOP reset after that
   (the USB drivers are loaded once): an IOP that has to be set up again
   stops the kernel with a message. */
struct bundle_mod {
  const char *name;
  const u8 *start;
  u32 size;
};
extern const struct bundle_mod mx_bundle[];
static int bundle_read KEPT;
static int read_all(void) {
  if (bundle_read) {
    con_log(CON_RED, "the IOP's modules are loaded once in this release: it cannot be set up again");
    con_log(CON_RED, "switch the console off and on");
    return -1;
  }
  for (u32 i = 0; i < NMODULES; i++) {
    modules[i].size = 0;
    for (const struct bundle_mod *b = mx_bundle; b->name; b++)
      if (!strcmp(b->name, module_names[i]))
        modules[i].start = b->start, modules[i].size = b->size;
    if (!modules[i].size && !OPTIONAL(i)) {
      con_log(CON_RED, "IOP module %s: not in this kernel", module_names[i]);
      return -1;
    }
  }
  bundle_read = 1;
  return 0;
}
static int read_modules(void) {
  status_state(ST_BOOT, "IOP modules");
  return read_all();
}
#else
static int read_all(void) {
  u8 *to = MODULE_MEM;
  for (u32 i = 0; i < NMODULES; i++) {
    int fd = module_open(i), size = fd < 0 ? -1 : mx_fio_lseek(fd, 0, MX_FIO_SEEK_END);
    if (OPTIONAL(i) && fd < 0) {
      modules[i].size = 0;
      continue;
    }
    if (size <= 0 || mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET) != 0 ||
        mx_fio_read(fd, to, (u32)size) != size) {
      con_log(CON_RED, "IOP module %s%s.irx: cannot read it", module_dir, module_names[i]);
      if (fd >= 0)
        mx_fio_close(fd);
      return -1;
    }
    mx_fio_close(fd);
    modules[i].start = to;
    modules[i].size = (u32)size;
    to += ((u32)size + 63) & ~63u;
  }
  return 0;
}

/* All modules to memory: with the IOP as it is if that reads the card (the
   boot loader's, mxlink's), else, or when that fails (a program ended in the
   middle of a card call: the shell, ended by the host link), after a reset
   with the ROM's drivers. */
static int read_modules(void) {
  status_state(ST_BOOT, "IOP modules: reading");
  /* the IOP as it was may not take anything any more (a program's module
     left it so: the restart hung here with SIF1 busy for good): each call
     of this try waits at most a second */
  u32 timeouts = mx__sif_timeouts;
  mx__sif_wait_tid = mx_bios_get_thread_id();
  mx__sif_wait_limit = MX_EE_HZ;
  int kept = mx_sif_init() >= 0 && card_ready();
  int ok = kept && read_all() == 0;
  mx__sif_wait_limit = 0;
  if (mx__sif_timeouts != timeouts) {
    con_log(CON_GREY, "the IOP as it was did not answer: reset with the ROM's card drivers");
    kept = 0, ok = 0;
  }
  if (ok)
    return 0;
  if (kept)
    con_log(CON_GREY, "the IOP as it was: reset with the ROM's card drivers");
  if (rom_card() < 0) {
    con_log(CON_RED, "no IOP modules: cannot read %s", module_dir);
    return -1;
  }
  return read_all();
}
#endif

static int load(u32 i, const char *args, u32 args_len) {
  int res = 0;
  int id = mx_iop_load_module_buffer(modules[i].start, modules[i].size, args, args_len, &res);
  if (id < 0 || (res & 3) == 1 /* NO_RESIDENT_END: it did not stay */) {
    con_log(CON_RED, "IOP module %s: %d (%d)", module_names[i], id, res);
    return -1;
  }
  return 0;
}

/* After a program: the IOP as mxlink left it (ps2link.irx there, no module
   loaded since)? Then it stays, and the network with it: no reset. */
static int iop_kept(void) {
  if (!returned || !iop_last || mx_sif_init() < 0)
    return 0;
  struct mx_iop_module m;
#ifdef MXLINK_EMU
  (void)m; /* PCSX2's IOP: no ps2link */
  return mx_iop_last_module() == iop_last;
#else
  return mx_iop_last_module() == iop_last && mx_iop_find_module("ps2link", &m) > 0;
#endif
}

/* What a program leaves on the IOP when it ends, so the next finds the IOP as
   it was. A program that crashed or was stopped did none of this itself. */
#define PAD_SID 0x8000010Fu
#define PAD_CLOSE 0x8000010D
#define MXSND_SID 0x4D58534Eu /* libs/maxsdk/common/include/mxsnd.h */
#define MXSND_STOP 3
#define MXSND_ALL 0xFFFFFFFFu
static struct mx_sif_client pad_rpc, snd_rpc;
static s32 rpc_cmd[32] MX_DMA_LINES, rpc_res[32] MX_DMA_LINES;

/* mxsnd stays for the next program: its status writes into the program's
   memory stop, and its voices and stream are silenced, when the sound is
   process proc's (MXSND_ALL: whose ever). 0: there is no mxsnd. */
static int sound_stop(u32 proc) {
  if (mx_sif_bind_tries(&snd_rpc, MXSND_SID, 2) < 0 || !snd_rpc.server)
    return 0;
  volatile s32 *a = MX_UNCACHED(rpc_cmd);
  a[0] = (s32)proc, a[1] = a[2] = a[3] = 0;
  mx_sif_call(&snd_rpc, MXSND_STOP, (void *)a, 16, (void *)MX_UNCACHED(rpc_res), 4);
  return 1;
}
/* at the end of the program in front: not the one beside it, whose sound
   goes on. After a restart every program is gone. Without mxsnd, the chime's
   quiet mode stops the voices. */
static void sound_off(void) {
  int proc = end_proc_front(), dropped = end_proc_dropped();
  if (sound_stop(proc > 0 ? (u32)proc : MXSND_ALL)) {
    if (dropped > 0)
      sound_stop((u32)dropped);
    return;
  }
  int fd = module_open(M_CHIME), size = fd < 0 ? -1 : mx_fio_lseek(fd, 0, MX_FIO_SEEK_END);
  /* the programs' memory is the VM's from the boot (4e): pinned frames */
  u8 *buf = size > 0 && kvm_on() ? mx__vm_frames_take_aligned((u32)size, 64) : MODULE_MEM;
  if (size > 0 && buf && mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET) == 0 &&
      mx_fio_read(fd, buf, (u32)size) == size)
    mx_iop_load_module_buffer(buf, (u32)size, "-q", 3, &chime);
  if (buf && buf != MODULE_MEM)
    mx__vm_frames_give(buf, (u32)size);
  if (fd >= 0)
    mx_fio_close(fd);
}

extern void mx__fio_cleanup(int (*keep)(int fd), const u8 *live);
/* the sockets a program left open: common/include/mxsock.h's MXSOCK_CLOSE_ALL.
   Not through <mx/net.h>, whose buffers do not fit here */
#define MXSOCK_SID 0x4D58534B
#define MXSOCK_CLOSE_ALL 11
static struct mx_sif_client sock_rpc;
static s32 sock_io[16] __attribute__((aligned(64)));
/* but those of the processes in live (kernel version 51; 0-terminated) */
static void close_sockets(const u8 *live) {
  if (mx_sif_bind_tries(&sock_rpc, MXSOCK_SID, 2) == 0 && sock_rpc.server) {
    volatile s32 *a = MX_UNCACHED(sock_io);
    volatile u8 *l = (volatile u8 *)(a + 1);
    a[0] = 1;
    for (int i = 0; i < 16; i++)
      l[i] = live[i];
    mx_sif_call(&sock_rpc, MXSOCK_CLOSE_ALL, (void *)a, 32, MX_UNCACHED(sock_io + 8), 16);
  }
}
/* A server of the IOP that does not answer while this cleans up: the calls
   give up after a second (mx__sif_wait_limit), and the IOP is reset */
static u32 timeouts_before;
static int iop_silent(void) { return mx__sif_timeouts != timeouts_before; }

int mx__vm_uses_fd(int fd);
static void iop_cleanup(void) {
  /* descriptors 0-2 are the tty's; the VM's (its swap file, the ELF and
     mapped files of the programs that go on: a service, one that waits)
     stay */
  /* and those of the processes that go on (kernel version 50, sockets 51):
     a parent that waits for its child keeps its files and sockets; not the
     one a launch in its place ended */
  u8 live[16];
  ptab_live(live, sizeof live, cleanup_gone);
  cleanup_gone = 0;
  mx__fio_cleanup(mx__vm_uses_fd, live);
  if (iop_silent())
    return;
  close_sockets(live);
  if (iop_silent())
    return;
  pads_close();
  if (!iop_silent())
    sound_off();
}

/* an open port goes on writing the pad's state to EE memory; the USB and
   Bluetooth pads' motors stop */
static u32 pad_closes; /* pads_close's, since the boot */
u32 pads_closed(void) { return pad_closes; }
void pads_close(void) {
  pad_ports_closed();
  pad_closes++;
  pad_rumble_off();
  if (mx_sif_bind_tries(&pad_rpc, PAD_SID, 2) == 0 && pad_rpc.server) {
    for (int port = 0; port < 2; port++) {
      volatile s32 *c = MX_UNCACHED(rpc_cmd);
      c[0] = PAD_CLOSE;
      c[1] = port;
      c[2] = 0;
      c[3] = 1;
      mx_sif_call(&pad_rpc, 1, (void *)c, sizeof rpc_cmd, (void *)MX_UNCACHED(rpc_res),
                  sizeof rpc_res);
    }
  }
}

/* iop_cleanup with the limit: 0, or -1 when the IOP did not answer */
static int iop_cleanup_checked(void) {
  timeouts_before = mx__sif_timeouts;
  /* this thread's calls only: a program beside goes on with its own */
  mx__sif_wait_tid = mx_bios_get_thread_id();
  mx__sif_wait_limit = MX_EE_HZ;
  iop_cleanup();
  mx__sif_wait_limit = 0;
  if (!iop_silent())
    return 0;
  con_log(CON_RED, "the IOP did not answer: reset");
  return -1;
}

/* the IOP was reset at this start: its devices come again (root_again) */
static int iop_was_reset;
static int boot_iop(void) {
  /* what the program loaded is there for the next one, and from now on */
  if (launch_argc || launch_cleanup) {
    if (mx_sif_init() < 0)
      return -1;
    if (launch_cleanup && iop_cleanup_checked() < 0) {
      launch_cleanup = 0;
      goto reset;
    }
    launch_cleanup = 0;
    iop_last = mx_iop_last_module();
    return 0;
  }
  if (iop_kept() && iop_cleanup_checked() == 0)
    return 0;
reset:
  iop_was_reset = 1;
  if (returned)
    con_log(CON_GREY, "the program changed the IOP: reset");
  if (read_modules() < 0)
    return -1;
  status_state(ST_BOOT, "IOP reset");
  if (mx_iop_reset("") < 0) {
    con_log(CON_RED, "the IOP did not come back from its reset");
    return -1;
  }
  mx_iop_patch_lmb();
  mx_iop_patch_prefix_check();
  /* every program that made sound loaded a module, so it gets here */
  if (mx_iop_load_module_buffer(modules[M_CHIME].start, modules[M_CHIME].size, 0, 0, &chime) < 0 ||
      (chime & 3) != 1)
    con_log(CON_RED, "the chime did not run: a program's sound may go on");
  status_state(ST_BOOT, "IOP modules");
  for (u32 i = M_CHIME + 1; i < NMODULES; i++) {
    if (!modules[i].size)
      continue;
    /* the storage drivers as the settings say (kernel version 47):
       storage.usb and storage.ata on unless "off", storage.mx4sio off
       unless "on" (MX4SIO shares slot 2 with a memory card and keeps looking
       for its SD card there, so mcman no longer finds one); the driver of
       system.root's device always */
    if (!storage_wanted(module_names[i]))
      continue;
    int stack = i == M_MXNET;
    if (load(i, stack ? if_conf : 0, stack ? if_conf_len : 0) < 0) {
      if (i >= M_USBD)
        continue; /* no USB pads, nothing more: the boot goes on */
      return -1;
    }
  }
  iop_last = mx_iop_last_module();
  return 0;
}

/* make SHOT=1, for tests on PCSX2 (no network there): where the start
   stops, the screen to host:mxlink.tga and the test end marker */
static void stopped(void) {
#ifdef MXLINK_SHOT
  mx_gs_save_tga(0, "host:mxkernel.tga");
  mx_printf("@@PS2TEST_END@@ status=0\n");
#endif
  for (;;)
    mx_bios_sleep_thread();
}

/* ---- the system folder (kernel version 47) ------------------------------

   system.root names the folder MXOS's files are in (usb0:/PS2MAX,
   ata0:/PS2MAX, mx4sio0:/PS2MAX, mmce1:/PS2MAX, ...): shell.path and swap.path without a
   device are in it. At the boot, after the IOP's drivers, the kernel waits
   for it (at most ROOT_WAIT seconds, asleep: the device watch's tick, twice
   a second, looks again), then attaches the swap file, then starts INIT.ELF,
   the service and the shell. Without the setting the first device with a
   PS2MAX folder is it, for this boot (the shell keeps it by setting it).
   Not found in time: an urgent notification, and the boot goes on (INIT.ELF
   and the service on the card); once it comes the swap file is attached and
   the shell started. */
#define ROOT_WAIT 15
static void after_program(void);
enum { ROOT_NOT_YET, ROOT_WAITING, ROOT_READY, ROOT_MISSING };
static u32 root_state KEPT, root_t0 KEPT;
/* the folder was there before this start's IOP reset: found again quietly */
static u32 root_quiet KEPT;
static int root_note KEPT;
static char root_dir[MX_SETTING_VALUE] KEPT; /* the folder, without its last '/'; "" none */

static int has_device(const char *p) {
  for (; *p && *p != '/'; p++)
    if (*p == ':')
      return 1;
  return 0;
}
/* a path of the settings: with its device as it is, else in the system
   folder; "" when there is none */
static const char *in_root(const char *rel, char *to, u32 room) {
  if (has_device(rel))
    mx_snprintf(to, room, "%s", rel);
  else if (root_dir[0])
    mx_snprintf(to, room, "%s/%s", root_dir, rel[0] == '/' ? rel + 1 : rel);
  else
    to[0] = 0;
  return to;
}
static int setting_off(const char *key) {
  char v[8];
  return ksetting_get(key, v, sizeof v) > 0 && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no"));
}
/* the device of system.root ("usb", "ata", "mx4sio", "mmce"): its driver always */
static int root_device_is(const char *dev) {
  char v[MX_SETTING_VALUE];
  return ksetting_get("system.root", v, sizeof v) > 0 && !strncmp(v, dev, strlen(dev));
}
static int storage_wanted(const char *module) {
  if (!strcmp(module, "mxumass"))
    return !setting_off("storage.usb") || root_device_is("usb");
  if (!strcmp(module, "mxata"))
    return !setting_off("storage.ata") || root_device_is("ata");
  if (!strcmp(module, "mx4sio_bd"))
    return ksetting_on("storage.mx4sio") || root_device_is("mx4sio");
  if (!strcmp(module, "mmceman"))
    return !setting_off("storage.mmce") || root_device_is("mmce");
  if (!strcmp(module, "sio2hub")) /* the lock of the two above */
    return storage_wanted("mx4sio_bd") || storage_wanted("mmceman");
  return 1;
}
static int folder_there(const char *dir) {
  char dev[16];
  u32 n = 0;
  while (dir[n] && dir[n] != ':' && n + 2 < sizeof dev)
    dev[n] = dir[n], n++;
  if (dir[n] != ':')
    return 0;
  dev[n] = ':', dev[n + 1] = 0;
  if (strcmp(dev, "host:") && !dev_present(dev))
    return 0;
  int d = mx_fio_dopen(dir);
  if (d < 0)
    return 0;
  mx_fio_dclose(d);
  return 1;
}
/* 1 the setting's folder is there, 2 one found without the setting, 0 none */
static int root_find(void) {
  char v[MX_SETTING_VALUE];
  if (ksetting_get("system.root", v, sizeof v) > 0) {
    u32 l = (u32)strlen(v);
    while (l > 1 && v[l - 1] == '/' && v[l - 2] != ':')
      v[--l] = 0;
    if (!folder_there(v))
      return 0;
    memcpy(root_dir, v, l + 1);
    return 1;
  }
  static const char *const where[] = {"usb0:/PS2MAX", "ata0:/PS2MAX", "mx4sio0:/PS2MAX", "mmce1:/PS2MAX",
                                      "mmce0:/PS2MAX"};
  for (u32 i = 0; i < sizeof where / sizeof where[0]; i++)
    if (folder_there(where[i])) {
      mx_snprintf(root_dir, sizeof root_dir, "%s", where[i]);
      return 2;
    }
  return 0;
}
static void root_found(int how) {
  root_state = ROOT_READY;
  if (root_note)
    knotify_resolve(root_note);
  root_note = 0;
  char text[MX_NOTIFY_TEXT];
  if (root_quiet) {
    root_quiet = 0;
    con_log(CON_GREY, "system folder: %s again (%u s)", root_dir, kseconds() - root_t0);
    return;
  }
  if (how == 2) {
    ksetting_set_boot("system.root", root_dir); /* programs read it: this boot only */
    mx_snprintf(text, sizeof text,
                "%s: MXOS uses it for this boot. Choose it as the system folder in Settings > Storage "
                "to keep it.", root_dir);
    knotify_add(MX_NOTIFY_DEVICE, 0, MX_NOTIFY_ACTION_STORAGE, "", "System folder found", text);
  } else
    knotify_add(MX_NOTIFY_DEVICE, 0, MX_NOTIFY_ACTION_STORAGE, "", "System folder ready", root_dir);
  con_log(CON_GREEN, "system folder: %s%s (%u s)", root_dir, how == 2 ? ", found" : "",
          kseconds() - root_t0);
}
/* after_program: may the next program start? 1 the folder is there or its
   time is over, 0 it waits (kroot_tick goes on) */
static int root_wait(void) {
  if (root_state == ROOT_READY || root_state == ROOT_MISSING)
    return 1;
  if (root_state == ROOT_NOT_YET) {
    root_state = ROOT_WAITING;
    root_t0 = kseconds();
  }
  if (kseconds() < root_t0)
    root_t0 = kseconds(); /* the kernel's restart (a host's program) started its clock again */
  int how = root_find();
  if (how) {
    root_found(how);
    kswap_boot();
    return 1;
  }
  if (kseconds() - root_t0 >= ROOT_WAIT) {
    root_state = ROOT_MISSING, root_quiet = 0;
    char v[MX_SETTING_VALUE], text[MX_NOTIFY_TEXT];
    if (ksetting_get("system.root", v, sizeof v) > 0)
      mx_snprintf(text, sizeof text, "%s is not there: no shell and no swap file until it comes. "
                  "Connect its device, or choose another in Settings > Storage.", v);
    else
      mx_snprintf(text, sizeof text, "No device has a PS2MAX folder: no shell and no swap file "
                  "until one comes.");
    root_note = knotify_add(MX_NOTIFY_DEVICE, 1, MX_NOTIFY_ACTION_STORAGE, "", "No system folder", text);
    con_log(CON_RED, "system folder: not there after %u s", ROOT_WAIT);
    kswap_boot();
    return 1;
  }
  status_state(ST_BOOT, "waiting for the system folder");
  return 0;
}
/* dev.c, twice a second and at each device change: the folder waited for,
   or come after its time */
static int launch_pending(void) { return launch_argc != 0; }
void kroot_tick(void) {
  if (root_state == ROOT_WAITING) {
    if (exec_running() || launch_pending())
      return; /* a host's program: after_program asks again at its end */
    if (root_wait())
      after_program();
  } else if (root_state == ROOT_MISSING) {
    int how = root_find();
    if (!how)
      return;
    root_found(how);
    kswap_reload();
    if (!exec_running() && !launch_pending())
      after_program(); /* the shell, now that its folder is there */
  }
}

/* Is there a shell to start? Not after a host's program (no_shell), nor on
   mxlink-high, which offers programs no way back. */
static int shell_there(void) {
  if (no_shell || !exec_resident() || !card_ready() || !shell_path()[0])
    return 0;
  int fd = mx_fio_open(shell_path(), MX_FIO_RDONLY);
  if (fd < 0)
    return 0;
  mx_fio_close(fd);
  return 1;
}

/* the network's line: the stack's address (DHCP's too), before it is
   known the one mxnet started with */
void screen_net(void) {
  u32 a[3];
  int dhcp;
  char t[3][16];
  if (knet_addr(&a[0], &a[1], &a[2], &dhcp)) {
    for (int i = 0; i < 3; i++)
      mx_snprintf(t[i], sizeof t[i], "%u.%u.%u.%u", a[i] & 255, a[i] >> 8 & 255, a[i] >> 16 & 255,
                  a[i] >> 24);
    con_line(ROW_NET, CON_WHITE, "Net:    %s  mask %s  gw %s%s", t[0], t[1], t[2],
             dhcp == 2 ? "  (DHCP)" : dhcp == 1 ? "  (DHCP: asking)" : "");
    con_line(ROW_HELP, CON_GREY, "ps2client -h %s execee host:<elf> [args]", t[0]);
    return;
  }
  const char *ip = if_conf, *mask = ip + strlen(ip) + 1, *gw = mask + strlen(mask) + 1;
  con_line(ROW_NET, CON_WHITE, "Net:    %s  mask %s  gw %s", ip, mask, gw);
  con_line(ROW_HELP, CON_GREY, "ps2client -h %s execee host:<elf> [args]", ip);
}

/* kvideo.c: a new video mode while the console is what the TV shows */
void screen_again(void) {
  con_init();
  screen();
}

static void screen(void) {
  con_line(ROW_TITLE, CON_WHITE, "mx kernel %d", MX_KERNEL_VERSION);
  screen_net();
  con_line(ROW_HOST, CON_WHITE, "Boot:   %s%s", boot_path, restarts > 1 ? "  (restarted)" : "");
  u32 self_start, self_end;
  exec_self(&self_start, &self_end);
  con_line(ROW_MEM, CON_WHITE, "Memory: kernel %08x-%08x, programs 00100000-%08x",
           self_start, self_end, MX_KERNEL_LO);
  if (last_path[0])
    con_line(ROW_LAST, last_status ? CON_RED : CON_WHITE, "Last:   %s, exit status %d", last_path,
             (int)last_status);
  if (crash_return && crash_return == returns)
    con_line(ROW_LAST + 1, CON_RED, "Crash:  %s at %08x, address %08x, ra %08x", crash.what,
             crash.epc, crash.badvaddr, crash.ra);
}

#ifdef MXLINK_EMU
/* a file of words (a path and its arguments): its words one after the
   other, each with its 0, in to; their number (0: none, or no file) */
static int read_words(const char *path, char *to, u32 max, u32 *len) {
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  int n = fd < 0 ? -1 : mx_fio_read(fd, to, max - 1);
  if (fd >= 0)
    mx_fio_close(fd);
  int words = 0;
  u32 l = 0;
  for (int i = 0; i < n;) {
    while (i < n && to[i] <= ' ')
      i++;
    if (i == n)
      break;
    while (i < n && to[i] > ' ')
      to[l++] = to[i++];
    to[l++] = 0;
    words++;
  }
  *len = l;
  return words;
}
#endif

/* mx OS plan 4e: the shell is a role of the settings, not a path of the
   kernel's: shell.path (settings.c imports SHELL.CFG once), in the system
   folder when it names no device (kernel version 47); without it no shell */
static char shell_cfg[MX_SETTING_VALUE];
static const char *shell_path(void) {
  char v[MX_SETTING_VALUE];
  if (ksetting_get("shell.path", v, sizeof v) <= 0)
    shell_cfg[0] = 0;
  else
    in_root(v, shell_cfg, sizeof shell_cfg);
  return shell_cfg;
}
/* shell.args (kernel version 46): its words, split at spaces ("..." keeps
   spaces), each with its 0, into to from *len (at most max): how many */
static int shell_words(char *to, u32 *len, u32 max) {
  char v[MX_SETTING_VALUE];
  int n = ksetting_get("shell.args", v, sizeof v), words = 0;
  u32 l = *len;
  for (int i = 0; i < n;) {
    while (i < n && v[i] == ' ')
      i++;
    if (i >= n)
      break;
    int q = v[i] == '"';
    i += q;
    while (i < n && (q ? v[i] != '"' : v[i] != ' ') && l + 1 < max)
      to[l++] = v[i++];
    i += q && i < n;
    if (l + 1 >= max)
      break;
    to[l++] = 0;
    words++;
  }
  *len = l;
  return words;
}

/* mx OS plan 3c: the one swap file of MXOS programs: swap.path and
   swap.size (MiB, 64 by default) in the settings (settings.c imports
   SWAP.CFG once). A program without a swap file of its launch's gets it (in
   place of the one it asks for). Kernel version 47: swap.path in the system
   folder when it names no device, SWAP.SWP there without the setting,
   "none" for none. */
static char swap_path[MX_SETTING_VALUE];
const char *kswap_path(u32 *bytes) {
  char v[16];
  u32 mib = 0;
  if (ksetting_get("swap.size", v, sizeof v) > 0)
    for (const char *p = v; *p >= '0' && *p <= '9'; p++)
      mib = mib * 10 + (u32)(*p - '0');
  if (bytes)
    *bytes = (mib ? mib : 64) << 20;
  char sp[MX_SETTING_VALUE];
  if (ksetting_get("swap.path", sp, sizeof sp) <= 0)
    strcpy(sp, "SWAP.SWP");
  if (!strcmp(sp, "none"))
    return 0;
  in_root(sp, swap_path, sizeof swap_path);
  return swap_path[0] ? swap_path : 0;
}
/* mx_swap_set (swap.c, kernel version 26): the setting written ("" none) */
int kswap_path_set(const char *path, u32 mib) {
  char v[16];
  mx_snprintf(v, sizeof v, "%u", mib);
  if (ksetting_set("swap.path", *path ? path : "none") < 0 || ksetting_set("swap.size", *path ? v : "") < 0)
    return -1;
  con_log(CON_GREY, "swap: %s, %u MiB", *path ? path : "none", mib);
  return 0;
}

/* the service started at the boot (kernel version 18): the setting
   service (settings.c imports SERVICES.CFG once), a path and its arguments
   between spaces; it calls mx_proc_service, and the program in front that
   comes next starts. A path without a device is in the kernel's own
   directory (kernel version 68: MXLINK.ELF, from whichever card or slot) */
static char service_args[sizeof module_dir + MX_SETTING_VALUE + 1];
static u32 service_len;
static int service_argc = -1; /* -1: not read yet */
static int service_there(void) {
  if (service_argc < 0) {
    service_argc = 0;
#ifndef MXLINK_EMU
    if (!exec_resident() || !card_ready())
      return 0; /* its program is on the card */
#endif
    char v[MX_SETTING_VALUE];
    int n = ksetting_get("service", v, sizeof v);
    u32 l = 0;
    for (int i = 0; i < n;) {
      while (i < n && v[i] <= ' ')
        i++;
      if (i == n)
        break;
      if (!service_argc) {
        int dev = 0;
        for (int j = i; j < n && v[j] > ' ' && v[j] != '/' && !dev; j++)
          dev = v[j] == ':';
        for (const char *d = module_dir; !dev && *d;)
          service_args[l++] = *d++;
      }
      while (i < n && v[i] > ' ')
        service_args[l++] = v[i++];
      service_args[l++] = 0;
      service_argc++;
    }
    service_len = l;
  }
  return service_argc > 0;
}

#ifdef MXLINK_EMU
static char emu_args[256];
static u32 emu_len;
static int emu_argc;
#endif

static u32 default_args(char *to, u32 max, int *argc) {
#ifdef MXLINK_EMU
  if (emu_len <= max && emu_argc) {
    if (!strcmp(emu_args, shell_path()))
      exec_shell_next(); /* as the shell, as on the PS2 */
    memcpy(to, emu_args, emu_len);
    *argc = emu_argc;
    return emu_len;
  }
#else
  const char *sh = shell_path();
  u32 sn = (u32)strlen(sh) + 1;
  if (shell_there() && sn <= max) {
    memcpy(to, sh, sn);
    exec_shell_next();
    *argc = 1 + shell_words(to, &sn, max);
    return sn;
  }
#endif
  *argc = 0;
  return 0;
}

#ifdef MXLINK_EMU
/* The network on PCSX2 (its DEV9 with Ethernet on: the test runner's
   PCSX2_NET=sockets, which puts the network's modules beside the kernel):
   maxsdk's drivers and stack as on the PS2, without mxfast (host: is
   PCSX2's own). net.mode is dhcp unless a test run's settings say otherwise.
   Loaded once: a restart after a program finds mxsock there. Without
   host:mxsock.irx there is no network, as before. */
static void emu_net(void) {
  static const char *const names[] = {"mxdev9", "mxeth", "mxnet", "mxsock"};
  struct mx_iop_module m;
  char path[32];
  if (mx_sif_init() < 0)
    return;
  if (mx_iop_find_module("mxsock", &m) <= 0) {
    int fd = mx_fio_open("host:mxsock.irx", MX_FIO_RDONLY);
    if (fd < 0)
      return;
    mx_fio_close(fd);
    for (u32 i = 0; i < sizeof names / sizeof names[0]; i++) {
      mx_snprintf(path, sizeof path, "host:%s.irx", names[i]);
      int id = mx_iop_load_module(path);
      if (id < 0) {
        mx_printf("mxkernel: %s: %d, no network\n", path, id);
        return;
      }
    }
    mx_printf("mxkernel: the network's modules loaded\n");
  }
  char v[MX_SETTING_VALUE];
  if (ksetting_get("net.mode", v, sizeof v) <= 0)
    ksetting_set("net.mode", "dhcp");
  knet_start();
  knet_report();
}

/* The IOP as PCSX2 starts it, and the program from host:mxload.txt: its path
   and arguments, in words. The program's end marker ends the run. */
static void emu_main(void) {
  static char args[256];
  if (returned) {
    mx_printf("mxkernel: %s returned, exit status %d\n", last_path, (int)last_status);
    bios_calls_report(0);
    mx_printf("@@PS2TEST_END@@ status=%d\n", ptab_top_status());
    stopped();
  }
  restarts = 1;
  /* the kernel's threads, as main gives them */
  kirq_on();
  if (kirq_bios_gone())
    mx__sif_sysregs_kept = sysregs_kept;
  mx__sif_dma_take(); /* SIF1 through maxsdk's ring, not the BIOS's */
  kvideo_init();      /* the video modes without SetGsCrt */
  ksched_init();
  kmsg_init();
  klog_init();
  mx__timer_init();
  mx__fio_lock_init(); /* every process's threads use the file server */
  /* after the kernel's threads, as in main: a vblank handler the screen
     adds before them is the BIOS's, which the kernel's interrupt entry
     never calls (its hooks, the SIF waits' timeouts, never ran) */
  con_init();
  u32 len = 0;
  int words = mx_sif_init() < 0 ? 0 : read_words("host:mxload.txt", args, sizeof args, &len);
  /* a program's mx_loader_launch: that one next, after the restart, as main's
     after_program does */
  if (launch_argc && mx_sif_init() == 0) {
    words = launch_argc, len = launch_len;
    memcpy(args, launch_args, len < sizeof args ? len : sizeof args);
    launch_argc = 0, launch_cleanup = 0;
    exec_dir(launch_dir);
  }
  /* with a service, none is fine (below, once the settings say): the front
     free after it, as a PS2 without a shell (the host link's test-stop
     starts the next) */
#ifdef SWAP_IOP_TEST
  /* the test build of the swap file on the IOP: mxswap.irx beside the program */
  if (!returned)
    mx_printf("mxkernel: host:mxswap.irx: %d\n", mx_iop_load_module("host:mxswap.irx"));
#endif
  settings_load(""); /* host:settings.dat, a test run's host:*.txt over it */
  emu_net();
  iop_last = mx_iop_last_module(); /* iop_kept: the IOP as PCSX2 started it */
  con_init();        /* again: in the settings' video mode (kernel version 31) */
  /* mx OS plan 4e: the VM at the boot, as main's (not with PCSX2's
     recompiler, which raises no TLB misses) */
  if (kvm_boot() < 0)
    mx_printf("mxkernel: no VM at the boot: programs placed as before\n");
  dev_start(); /* no mxio on PCSX2's IOP: no devices watched */
  /* the system folder (kernel version 47): host:'s at once, none without
     the setting; then the swap file */
  if (root_state == ROOT_NOT_YET) {
    root_state = ROOT_READY, root_dir[0] = 0;
    char v[MX_SETTING_VALUE] = "";
    if (ksetting_get("system.root", v, sizeof v) > 0 && root_find() == 1)
      mx_printf("mxkernel: system folder %s\n", root_dir);
    else if (v[0])
      mx_printf("mxkernel: system folder %s not there\n", v);
  }
  kswap_boot();
  if (!words && !service_there()) {
    mx_printf("mxkernel: no host:mxload.txt\n");
    stopped();
  }
  /* started by the command thread, as on the PS2: the end without a
     restart, and programs that start others (launch, launch_beside) */
  if (cmd_init() < 0) {
    mx_printf("mxkernel: the command thread did not start\n");
    stopped();
  }
  /* with a service (host:services.txt), host:mxload.txt's program comes
     after it, in front, once it runs beside (kernel version 62: free_now) */
  if (service_there()) {
    memcpy(emu_args, args, len);
    emu_len = len, emu_argc = words;
    service_try = 1, boot_next = -1, service_asked = 0;
    exec_bg(1);
    exec_service_next();
    cmd_launch(service_argc, service_args, service_len);
    mx_bios_exit_delete_thread();
  }
  /* the shell's path (make emu MODULE_DIR=host:): started as the shell, as
     on the PS2 (the home button brings it in front) */
  if (!strcmp(args, shell_path()))
    exec_shell_next();
  cmd_launch(words, args, len);
  mx_bios_exit_delete_thread();
}
#endif

static void after_program(void);

/* make KTRACE=1: the kernel's start as colours on the screen (BGCOLOR with
   both read circuits off, as mxboot's), for a console where it does not
   come up: the colour that stays is the last step done. First start: red
   kirq_on, green the SIF ring, blue the video, yellow the threads, magenta
   the rest, cyan the configuration, white the restart; after the restart
   the same steps dark (dark red .. orange), grey before the console. */
#ifdef KTRACE
#define KT(first, again) \
  (MX_R64(MX_GS_PMODE) = (1u << 7) | (1u << 5) | (1u << 2), MX_R64(MX_GS_BGCOLOR) = restarts ? (again) : (first))
#else
#define KT(first, again) ((void)0)
#endif

/* the owner of the files a thread opens (mxio, kernel version 50): its
   process, 0 for the kernel's own (iop_cleanup) */
extern int (*mx__fio_proc)(void);
static int fio_proc(void) {
  int p = kproc_self();
  return p > 0 && p < 256 ? p : 0;
}

int main(int argc, char **argv) {
  mx__fio_proc = fio_proc;
  tlb_restore();
  /* PCSX2's TLB ignores the ASID: the kernel's way round it (kproc.c), in the
     PS2 build too when it runs there */
  tlb_emu = tlb_ignores_asid();
#ifdef MXLINK_EMU
  emu_main();
#endif
  /* the kernel's interrupt entry and threads (mx OS plan, step 2d): every
     program is an MXOS one (2h-2) */
  kirq_on();
  KT(0x0000ff, 0x000080);
  if (kirq_bios_gone())
    mx__sif_sysregs_kept = sysregs_kept;
  mx__sif_dma_take(); /* SIF1 through maxsdk's ring, not the BIOS's */
  KT(0x00ff00, 0x008000);
  kvideo_init();      /* the video modes without SetGsCrt */
  KT(0xff0000, 0x800000);
  ksched_init();
  KT(0x00ffff, 0x0080ff);
  kmsg_init();
  klog_init();
  mx__timer_init();
  mx__fio_lock_init(); /* every process's threads use the file server */
  KT(0xff00ff, 0x808080);
  if (!restarts) {
    /* the first start: the loader's IOP, its threads and handlers. Its
       configuration read through the kernel's own threads and SIF ring
       (2h-4e-2: no BIOS calls after the first kirq_on but the poke's
       bootstrap); the restart keeps the vectors (kirq_keep), so the start
       after it makes none either */
    u32 n = argc > 0 && argv[0] ? strlen(argv[0]) : 0;
    if (n >= sizeof boot_path)
      n = 0;
    memcpy(boot_path, n ? argv[0] : "", n);
    boot_path[n] = 0;
    /* the kernel's directory: argv[0]'s up to its last '/' or ':'; not
       host: (a kernel tried from the PC: its files on the card, not what
       happens to be in the PC's directory) */
    while (n && boot_path[n - 1] != '/' && boot_path[n - 1] != ':')
      n--;
    if (!n || n >= sizeof module_dir || !strncmp(boot_path, "host", 4))
      n = 0;
    memcpy(module_dir, boot_path, n);
    module_dir[n] = 0;
#ifdef MXOS_BUNDLE
    if (!n) /* its modules are its own: the directory is only its settings' */
#else
    if (!n || !card_ready())
#endif
      strcpy(module_dir, MODULE_DIR);
    /* the settings (kernel version 27) through the loader's IOP, which
       reads the kernel's directory */
    settings_load(module_dir);
    read_conf();
    root_state = ROOT_NOT_YET, root_note = 0, root_dir[0] = 0, root_quiet = 0; /* kernel version 47 */
    KT(0xffff00, 0);
    /* mx OS plan step 4a, part 2: on a console whose video the kernel sets
       itself, the BIOS is not used from here (elsewhere, PCSX2 too, its
       SetGsCrt is). make KBIOS_GONE=1: its memory filled too, for the test
       of what still touches it (2: as without; 3: only the fill) */
#ifndef KBIOS_GONE
#define KBIOS_GONE 2
#endif
    if (kvideo_known()) {
      if (KBIOS_GONE != 3)
        mx__sif_sysregs_kept = sysregs_kept;
      kirq_bios_leave(KBIOS_GONE);
    }
    restart();
  }
  con_init();
  screen();
  kirq_report();
  kvideo_report();
  status_state(ST_BOOT, "IOP");
  mx_debug_sinks(MX_SINK_SIO);
  if (boot_iop() < 0) {
    status_state(ST_BOOT, "failed");
    stopped();
  }
  /* after a restart with the IOP reset (a host's reset, a program that
     changed the IOP) the folder's device comes again: waited for as at the
     boot, else the shell on it is not found (kernel version 66) */
  if (iop_was_reset && root_state == ROOT_READY && root_dir[0] && strncmp(root_dir, "host:", 5))
    root_state = ROOT_NOT_YET, root_quiet = 1;
#ifdef MXOS_BUNDLE
  /* the loader's name of a USB drive (mass:, mass0:) is usb0: with the
     kernel's drivers (bdm) */
  if (!strncmp(module_dir, "mass", 4)) {
    u32 c = 4;
    while (module_dir[c] && module_dir[c] != ':')
      c++;
    char d[sizeof module_dir];
    u32 rest = (u32)strlen(module_dir + c);
    /* wLaunchELF's argv[0] is mass:PS2MAX/...: the drive's root needs its '/' */
    int slash = module_dir[c] && module_dir[c + 1] != '/';
    if (module_dir[c] && rest + 5 + (u32)slash <= sizeof d) {
      memcpy(d, "usb0:", 5);
      if (slash)
        d[5] = '/';
      memcpy(d + 5 + slash, module_dir + c + 1, rest);
      memcpy(module_dir, d, rest + 5 + (u32)slash);
      con_log(CON_GREY, "its directory: %s", module_dir);
    }
  }
  bundle_settings();
#endif
  pad_usb_start();
  /* mx OS plan 4e: the VM, the kernel's from its boot; the devices
     watched; the swap file attached when its device is there */
  if (kvm_boot() < 0)
    con_log(CON_YELLOW, "no VM at the boot: programs placed as before");
  dev_start();
  ktime_boot(); /* the clock, through mxio (kernel version 29) */
  knet_start(); /* the network's state, through mxsock (kernel version 30) */
  /* the swap file once the system folder is there (root_wait); after a
     restart at once */
  if (root_state == ROOT_READY || root_state == ROOT_MISSING)
    kswap_boot();
  /* the tty is up (mxfast): the debug output to ps2client too */
  mx_debug_sinks(MX_SINK_SIO | MX_SINK_TTY);
  knet_report();
#ifdef KWATCH
  kwatch_start();
#endif
  if (cmd_init() < 0) {
    con_log(CON_RED, "the command thread did not start");
    stopped();
  }
  after_program();
  /* the main thread ends; the command thread serves */
  mx_bios_exit_delete_thread();
  return 0;
}

/* What follows a program's end, after the restart (main) or without it
   (program_ended): the screen's log, the end marker, the next program or the
   shell. */
static void after_program(void) {
  if (chime)
    con_debug("sound reset: %d voices were on, auto DMA %d; blip envelope %04x",
            chime >> 2 & 63, chime >> 8 & 3, chime >> 12 & 0xFFFF);
  if (returned) {
    con_log(last_status ? CON_RED : CON_GREEN, "%s returned, exit status %d", last_path,
            (int)last_status);
    bios_calls_report(1);
#ifdef IRQPROF
    irq_prof_report();
#endif
  }
  if (returned && crash_return == returns && crash.note)
    con_log(CON_RED, "%s", crash.note);
  /* A run ends here, however the program ended: not every way out prints the
     marker. Before mxlink says it is ready, so that it cannot end the next run. */
  /* not for INIT.ELF (kernel version 47): a console that connects later is
     sent the boot's lines, and its marker ended the host's next run there */
  if (returned && !launch_argc && !exec_park_service() && init_state != 1)
    mx_printf("@@PS2TEST_END@@ status=%d\n", ptab_top_status());
  int came_back = (int)returned;
  returned = 0;
  if (service_try && came_back) {
    con_log(CON_RED, "the service %s ended before it became one: not started again", last_path);
    service_off = 1;
  }
  service_try = 0;
  /* the shell crashed, also before its first line (in its start): the text
     screen until the next reset, not the shell again and again */
  if (came_back && crash_return == returns && !strcmp(last_path, shell_path()) && !no_shell) {
    con_log(CON_RED, "the shell %s crashed: not started again until a reset", shell_path());
    no_shell = 1;
  }
  con_log(CON_GREEN, "mx kernel %d ready", MX_KERNEL_VERSION);
  if (init_state == 1 && came_back) {
    /* INIT.ELF ended: its swap settings now; the service and the shell
       below read theirs when they start */
    init_state = 2;
    kswap_reload();
  }
  /* kernel version 47: nothing of the card's or the system folder's before
     the folder is there or its time is over (kroot_tick comes back here) */
  if (!launch_argc && !root_wait())
    return;
  if (init_state == 0 && !launch_argc) {
    init_state = 2;
    if (!no_shell && init_there()) {
      init_state = 1;
      con_log(CON_GREY, "init: %s", init_path);
      cmd_launch(1, init_path, (u32)strlen(init_path) + 1);
      return;
    }
  }
  if (launch_argc) {
    int argc = launch_argc;
    launch_argc = 0;
    exec_swap(launch_swap[0] ? launch_swap : 0);
    exec_dir(launch_dir);
    if (launch_shell)
      exec_shell_next();
    launch_shell = 0;
    cmd_launch(argc, launch_args, launch_len);
  } else if (!exec_parked() && !service_off && service_there()) {
    /* the service, in the background (kernel version 62): once it runs
       beside the shell comes (kproc_main, free_now) */
    service_try = 1, boot_next = -1, service_asked = 0;
    exec_bg(1);
    exec_service_next();
    cmd_launch(service_argc, service_args, service_len);
  } else if (shell_there() && !exec_shell_parked()) {
    /* it is told what came back: argv[1] the program, argv[2] its status */
    static char args[256];
    u32 n = (u32)strlen(shell_path()) + 1;
    memcpy(args, shell_path(), n);
    /* shell.args (kernel version 46): its words after the path */
    int argc = 1 + shell_words(args, &n, sizeof args);
    int m = 0;
    if (came_back && n + strlen(last_path) + 16 < sizeof args) {
      memcpy(args + n, last_path, strlen(last_path) + 1);
      n += strlen(last_path) + 1;
      m = mx_snprintf(args + n, 16, "%d", (int)last_status);
      n += (u32)m + 1;
    }
    exec_shell_next();
    cmd_launch(argc + (m ? 2 : 0), args, n);
  } else {
    status_state(ST_READY, 0);
  }
}

/* The end of a libmxk program, in the command thread: what the restart's
   ExecPS2 and main's start did, the IOP kept. A program that changed the IOP,
   or an IOP that does not answer, gets the restart after all. */
/* The kernel's own clients whose semaphore went with the program's (made
   while it ran: npm's, when its first status went out with the program's
   start): made again at their next call. Right after semas_off, before a
   new semaphore can take the same id. */
void end_kernel_clients(void) {
  for (int i = 0; i < 4; i++)
    mx__sif_client_check(i == 0 ? &npm : i == 1 ? &pad_rpc : i == 2 ? &snd_rpc : &sock_rpc);
}

void program_ended(void) {
  ending = 0;
  int ended = end_proc_front();
  end_cleanup();
  u32 vu = end_vu_busy();
  if (vu)
    con_log(CON_RED, "a VU still runs after the program's end: VPU_STAT %08x", vu);
  /* the VM of a program that waits or runs beside goes on (phase 3a): its
     entries again over the BIOS's, before an interrupt (the VM's vblank)
     reaches its tables */
  int was = mx_di();
  tlb_restore();
  if (exec_vm_kept())
    mx__vm_tlb_again();
  mx_irq_restore(was);
  kirq_on();
  /* kernel version 62: the shell ended by the service ends as any program
     (its restart lost those beside, the service among them) */
  kperf_end(end_proc_front()); /* a profiled program's samples (kperf.c) */
  if (!iop_kept() || iop_cleanup_checked() < 0)
    restart();
  u32 threads_left, semas_left, calls_left;
  end_counts(&threads_left, &semas_left, &calls_left);
  end_reset_state();
  exec_ended();
  /* kernel version 65: the console as Linux's fbcon, only while no process
     has the screen: not set up here (a GS reset and the mode written again,
     its picture between the program and the shell). The log is kept as
     text; it is drawn below when none comes to the front. */
  con_hide();
  u32 threads, semas;
  end_ended(&threads, &semas);
  extern u32 mx__vm_core_refills;
  con_debug("ended without a restart: %u threads, %u semaphores (%u core refills beside)", threads,
          semas, mx__vm_core_refills);
  {
    u32 mx__vm_live_freed(void);
    static u32 live_seen;
    u32 mx__vm_spaces_used(u32 *bits), bits;
    u32 used = mx__vm_spaces_used(&bits);
    char who[96];
    void ptab_spaces_text(char *buf, u32 size);
    ptab_spaces_text(who, sizeof who);
    con_debug("  address spaces in use: %u (%02x); processes:%s", used, bits, who);
    if (mx__vm_live_freed() != live_seen) { /* kernel version 67: must not happen (exec.c's kvm_space_drop) */
      live_seen = mx__vm_live_freed();
      con_log(CON_RED, "VM: %u spaces freed while live", live_seen);
    }
    /* maxsdk's sif.c: a call sent past a server's turn (one call per server)
       whose answer had not come within 2 s: a turn that leaked */
    extern u32 mx__sif_overtaken, mx__sif_overtaken_last[4];
    static u32 over_seen;
    if (mx__sif_overtaken != over_seen) {
      over_seen = mx__sif_overtaken;
      const u32 *l = mx__sif_overtaken_last;
      con_log(CON_RED, "SIF: %u calls sent past a busy server; the last: server %08x, client %08x, function %u, %u ms in flight",
              over_seen, l[0], l[1], l[2], l[3]);
    }
  }
  {
    /* what woke those beside while it was in front (mx OS plan step 6) */
    static struct mx_proc_mem pm[9];
    int n = ptab_memory(pm, 9);
    for (int i = 1; i < n && i < 9; i++) {
      u32 runs = kproc_side_runs(pm[i].id);
      char name[24];
      ptab_name(pm[i].id, name, sizeof name);
      if (runs != ~0u)
        con_debug("  %s beside: ran %u times, core %u pinned %u paged %u frames", name, runs, pm[i].core,
                pm[i].pinned, pm[i].paged);
    }
  }
  u32 n_intc, n_dmac;
  kirq_counts(&n_intc, &n_dmac);
  con_debug("the kernel first at %u INTC and %u DMAC interrupts (%u others to the BIOS)",
          n_intc, n_dmac, kirq_bios_count());
  if (threads_left || semas_left || calls_left)
    con_log(CON_RED, "the end left %u threads, %u semaphores, %u IOP calls, %u RPC packets",
            threads_left, semas_left, calls_left & 0xFF, calls_left >> 8);
  /* the front is free (kernel version 61, mx OS plan step 9, part 3c1: no
     front history): those beside go on, the one that started it is told,
     and one of them claims the front when it draws again (kproc_front_wait)
     or the manager gives it */
  exec_front_ended(ended, (int)last_status);
  kosd_proc_end(ended); /* its notice's picture was its memory */
  end_told(ended, (int)last_status);
  exec_proc_done(ended);
  ptab_wait_wake(ended);
  /* a spawn's starter asleep until its front is back (launch): it looks
     again, as the child is gone. With a manager the front stays free after
     the end, no switch wakes it: the shell (the manager) that started a
     game's setup= converter slept on until something else switched */
  front_back_wake();
  /* without a manager its starter, when it is still there, has the front
     again (as a shell has the terminal after its job): a shell that sets up
     its graphics again (its interrupts are the front's) before its next
     frame waited for them beside it, its screen black. Until the manager
     decides (mx OS plan step 9, part 3c3). */
  {
    int par = ptab_parent(ended);
    static char gone[sizeof last_path];
    memcpy(gone, last_path, sizeof gone);
    /* (its display off until its first picture: exec_unpark's home_video_again) */
    if (!manager() && par > 0 && !ptab_is_service(par) && exec_proc_parked(par) && front_from_free(par) == 0) {
      con_log(last_status ? CON_RED : CON_GREEN, "%s returned, exit status %d: back to %s", gone,
              (int)last_status, last_path);
      status_state(exec_in_shell() ? ST_MENU : ST_RUNNING, last_path);
      mx_debug_flush();
      mx_debug_sinks(MX_SINK_SIO | MX_SINK_TTY); /* a libmxk program's */
      return;
    }
  }
  if (exec_beside_others()) {
    /* the manager chooses who comes (the shell takes the front back): the
       display off until that one's first picture; without one the console */
    free_screen();
    con_log(last_status ? CON_RED : CON_GREEN, "%s returned, exit status %d; the front is free", last_path,
            (int)last_status);
    status_state(ST_FREE, 0); /* not the run's end: they run on */
    mx_debug_flush();
    mx_debug_sinks(MX_SINK_SIO | MX_SINK_TTY); /* a libmxk program's */
    return;
  }
  if (exec_park_service())
    kswap_host_end(); /* MXOS's swap file again after a host's run on its own */
  con_init(); /* none beside, none in front: the console */
  screen();
  after_program();
}
