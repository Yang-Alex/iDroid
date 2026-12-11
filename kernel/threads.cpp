// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "darwin.h"
#include "log.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"
#include "shm.h"


namespace idroid::threads {

Registration g_reg;

namespace {

long futex(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return futex_call(addr, op, val, ts);
}

struct Worker;
struct Start {
  GuestRegs regs;
  uint32_t port;
  uint32_t kevent_flags = 0;  // workqueue start: registers are built on the new thread
  Worker* worker = nullptr;
};
void park_until_request(Worker* w);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);

void* host_thread_main(void* arg) {
  Start s = *static_cast<Start*>(arg);
  delete static_cast<Start*>(arg);
  ThreadHost* th = thread_prepare();
  th->thread_port = s.port;
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // XNU writes the thread's port into its TSD slot along with the TSD base.
  auto set_port_slot = [&](const GuestRegs& r) {
    *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = s.port;
  };
  if (s.worker) {
    // A new workqueue thread: build its upcall here, where waiting is allowed.
    bool first = true;
    while (!wq_start_regs(s.worker, s.kevent_flags, &s.regs)) {
      park_until_request(s.worker);
      first = false;
      s.kevent_flags = 0;
    }
    (void)first;
  }
  th->tsd = s.regs.x18;
  set_port_slot(s.regs);
  idroid_enter_guest_regs(&s.regs.x[0]);
}

// ---- workqueue ------------------------------------------------------------------

constexpr uint64_t kWqStackSize = 512 * 1024;
constexpr uint64_t kPthreadTOffset = 12 * 1024;

struct Request {
  uint32_t upcall_flags;  // priority and overcommit bits; KEVENT for event delivery
  uint64_t wl_id = 0;     // WORKLOOP: the workloop to serve
};
constexpr uint32_t kFlagWorkloop = 0x00400000;  // WQ_FLAG_THREAD_WORKLOOP
constexpr uint32_t kFlagKevent = 0x00080000;
constexpr uint32_t kFlagManager = 0x00100000;  // WQ_FLAG_THREAD_EVENT_MANAGER
constexpr uint64_t kKeventListLen = 16, kKevSize = 72, kKeventDataSize = 32 * 1024;
std::atomic<bool> g_kevent_requested[2];  // [0] normal, [1] manager
std::atomic<bool> g_manager_busy{false};  // one event manager thread at a time

struct Worker {
  uint64_t stack_base;  // guard page at stack_base
  uint32_t port;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool constrained = false;  // counted in g_constrained while it runs its request
};

Lock g_wq_lock;
Worker* g_idle = nullptr;
constexpr int kMaxWorkers = 4096;
Worker* g_workers[kMaxWorkers];
int g_nworkers = 0;

// XNU's admission: constrained requests (neither overcommit nor event delivery) run on
// at most wq_max_constrained_threads (WORKQUEUE_MAXTHREADS / 8) threads, blocked ones
// included; the rest wait until one of those threads returns. Without the bound a work
// item that keeps re-queueing itself while others block starts a thread each time.
constexpr int kMaxConstrained = 64;
constexpr int kMaxThreads = 512;  // WORKQUEUE_MAXTHREADS
int g_constrained = 0;
constexpr int kMaxPending = 1024;
Request g_pending[kMaxPending];
int g_npending = 0;

bool is_constrained(const Request& rq) {
  return !(rq.upcall_flags & (0x00010000 /*OVERCOMMIT*/ | kFlagKevent | kFlagWorkloop | kFlagManager));
}

uint32_t upcall_from_priority(uint64_t pp) {
  uint32_t qos_bits = static_cast<uint32_t>((pp >> 8) & 0x3fff);
  uint32_t qos = qos_bits ? static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1 : 4;  // default
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | (qos & 0xfff);
  if (pp & 0x80000000ull) f |= 0x00010000;  // OVERCOMMIT
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  if (pp & 0x08000000ull) f |= 0x01000000;  // _PTHREAD_PRIORITY_COOPERATIVE_FLAG -> WQ_FLAG_THREAD_COOPERATIVE
  return f;
}

// Registers for entering _pthread_wqthread on a worker's stack. For a KEVENT upcall the
// events go below the pthread_t, their message data below them (xnu's layout), and
// `changes` (from THREAD_KEVENT_RETURN) are applied first. Returns false when a KEVENT
// upcall finds nothing to deliver.
bool wq_regs(const Worker& w, uint32_t flags, bool reuse, GuestRegs* out, uint64_t changes = 0,
             int nchanges = 0) {
  uint64_t self = w.stack_base + kWqStackSize + vm::kPage + kPthreadTOffset;
  GuestRegs r{};
  r.pc = g_reg.wqthread;
  r.x[0] = self;
  r.x[1] = w.port;
  r.x[2] = w.stack_base + vm::kPage;  // stack bottom (above the guard)
  r.x[3] = 0;
  r.x[5] = 0;
  r.sp = self & ~15ull;
  if (flags & kFlagWorkloop) {
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize - 16;
    uint64_t left = 0;
    uint64_t id = w.serving_wl ? w.serving_wl : w.req.wl_id;
    int n = kevent::workloop_collect(id, changes, nchanges, list, data, kKeventDataSize, &left,
                                     reuse && w.serving_wl == id, w.port);
    if (n <= 0) {
      const_cast<Worker&>(w).serving_wl = 0;
      return false;
    }
    const_cast<Worker&>(w).serving_wl = id;
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (flags & kFlagKevent) {
    bool manager = flags & kFlagManager;
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize;
    uint64_t left = 0;
    int n;
    if (manager) {
      // The event manager is exclusive: the thread that holds it (serving_wl == ~0)
      // keeps it until a collection finds nothing; others deliver nothing.
      if (w.serving_wl != ~0ull) {
        bool expected = false;
        if (!g_manager_busy.compare_exchange_strong(expected, true)) {
          // The busy manager rescans when it finishes; this request is spent (left set,
          // it would swallow every later manager request).
          g_kevent_requested[1].store(false);
          return false;
        }
      }
      const_cast<Worker&>(w).serving_wl = ~0ull;  // marks the manager thread
      g_kevent_requested[1].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, true);
      if (n <= 0) {
        const_cast<Worker&>(w).serving_wl = 0;
        g_manager_busy.store(false);
        if (kevent::workq_pending(true)) kevent_request(true);
        return false;
      }
    } else {
      g_kevent_requested[0].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, false);
      if (kevent::workq_pending(false)) kevent_request(false);
      if (n <= 0) return false;
    }
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (nchanges) {
    kevent::workq_apply(changes, nchanges);
  }
  r.x[4] = flags | 0x00200000 /*TSD_BASE_SET*/ | (reuse ? 0x00020000 /*REUSE*/ : 0);
  r.x18 = self + g_reg.tsd_offset;
  *out = r;
  return true;
}

Worker* new_worker() {
  uint64_t size = kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size;
  uint64_t base = 0x170000000ull;
  if (g_nworkers >= kMaxWorkers) return nullptr;
  if (vm::map_anon(&base, size, 0, 1 /*ANYWHERE*/, 3) != 0) return nullptr;
  vm::protect(base, vm::kPage, 0);  // guard
  auto* w = new Worker;
  w->stack_base = base;
  w->port = ipc::kobject_port(mig::Kobj::kThread, 0);
  g_workers[g_nworkers++] = w;
  return w;
}

// Called with g_wq_lock held: hands the request to an idle worker or starts one.
void start_worker(const Request& rq) {
  bool constrained = is_constrained(rq);
  if (constrained && g_constrained >= kMaxConstrained) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    else logf("ikernel: workqueue: constrained request dropped (queue full)");
    return;
  }
  if (!g_idle && g_nworkers - (g_idle ? 1 : 0) >= kMaxThreads) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    return;
  }
  if (constrained) ++g_constrained;
  if (Worker* w = g_idle) {
    g_idle = w->next_idle;
    w->constrained = constrained;
    w->req = rq;
    w->wake.store(1, std::memory_order_release);
    futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
    return;
  }
  Worker* w = new_worker();
  if (!w) {
    if (constrained) --g_constrained;
    logf("ikernel: workqueue: no worker available");
    return;
  }
  auto* s = new Start{{}, w->port};
  s->kevent_flags = rq.upcall_flags;
  s->worker = w;
  w->constrained = constrained;
  w->req = rq;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  if (create_host_thread(&t, &attr, host_thread_main, s) != 0) logf("ikernel: workqueue: thread failed");
  pthread_attr_destroy(&attr);
  ILOG(kTrap, "  workq: new worker port %#x flags %#x", w->port, rq.upcall_flags);
}

Worker* worker_of(uint32_t port) {
  Hold h(g_wq_lock);
  for (int i = 0; i < g_nworkers; ++i)
    if (g_workers[i]->port == port) return g_workers[i];
  return nullptr;
}

// Blocks until start_worker hands this worker a request (w->req).
void park_until_request(Worker* w) {
  {
    Hold h(g_wq_lock);
    if (w->constrained) {
      --g_constrained;
      w->constrained = false;
    }
    // A waiting request this thread may run: take it instead of parking.
    for (int i = 0; i < g_npending; ++i) {
      bool c = is_constrained(g_pending[i]);
      if (c && g_constrained >= kMaxConstrained) continue;
      w->req = g_pending[i];
      for (int k = i + 1; k < g_npending; ++k) g_pending[k - 1] = g_pending[k];
      --g_npending;
      if (c) ++g_constrained;
      w->constrained = c;
      return;
    }
    w->wake.store(0);
    w->next_idle = g_idle;
    g_idle = w;
  }
  while (w->wake.load(std::memory_order_acquire) == 0) futex(&w->wake, FUTEX_WAIT_PRIVATE, 0);
}

bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r) {
  if (!flags) flags = w->req.upcall_flags;
  return wq_regs(*w, flags, false, r);
}

void restart(trap::Ctx& c, const GuestRegs& r) {
  auto& m = c.uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0;
  for (int i = 0; i < 8; ++i) m.regs[i] = r.x[i];
  m.regs[18] = r.x18;
  m.sp = r.sp;
  m.pc = r.pc;
  c.th->tsd = r.x18;
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = c.th->thread_port;
}

// WQOPS_THREAD_RETURN / THREAD_KEVENT_RETURN: apply returned changes, deliver more
// events at once if there are some, else park until a request arrives and restart
// _pthread_wqthread with REUSE by rewriting the saved context.
void park_worker(trap::Ctx& c, uint64_t changes, int nchanges, bool kevent_thread, bool workloop = false) {
  Worker* w = worker_of(c.th->thread_port);
  if (!w) fatal("workqueue: unknown worker %#x", c.th->thread_port);
  GuestRegs r;
  if (workloop) {
    // Same workloop again if it still has work (its changes applied first).
    if (wq_regs(*w, w->req.upcall_flags | kFlagWorkloop | kFlagKevent, true, &r, changes, nchanges)) {
      restart(c, r);
      return;
    }
    w->serving_wl = 0;
    while (true) {
      park_until_request(w);
      if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
    }
    restart(c, r);
    return;
  }
  if (kevent_thread && wq_regs(*w, w->req.upcall_flags | kFlagKevent, true, &r, changes, nchanges)) {
    // more events of the same kind: deliver at once
    restart(c, r);
    return;
  }
  if (!kevent_thread && nchanges) {
    GuestRegs ignored;
    wq_regs(*w, 0, true, &ignored, changes, nchanges);
  }
  while (true) {
    park_until_request(w);
    if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
  }
  restart(c, r);
}

// ---- semaphores ------------------------------------------------------------------

struct Sem {
  std::atomic<uint32_t> seq;
  uint64_t generation;
  int64_t count;
  uint32_t port, pins, head, tail;
  int32_t owner;
  bool used, active, senders, lifo;
  uint32_t operations[ipc::kMaxTasks];
};
constexpr int kMaxSems = 8192;
constexpr int kMaxSemWaits = 32768;
struct SemWait {
  uint64_t handle;
  uint32_t prev, next;
  int32_t task, pid;
  bool used, queued, granted;
};
struct SemTable {
  shm::Lock lock;
  uint64_t generation;
  uint32_t next_sem, next_wait;
  int32_t task_pid[ipc::kMaxTasks];
  Sem sems[kMaxSems];
  SemWait waits[kMaxSemWaits];
};
SemTable* g_sem;

Sem* semaphore_object(uint64_t handle) { // shared semaphore lock held
  uint32_t index = handle & (kMaxSems - 1);
  if (!g_sem || !index) return nullptr;
  Sem& s = g_sem->sems[index];
  return s.used && s.generation == (handle >> 13) ? &s : nullptr;
}
void unlink_sem_wait(Sem& s, uint32_t index) {
  SemWait& w = g_sem->waits[index];
  if (!w.queued) return;
  if (w.prev) g_sem->waits[w.prev].next = w.next; else s.head = w.next;
  if (w.next) g_sem->waits[w.next].prev = w.prev; else s.tail = w.prev;
  w.prev = w.next = 0; w.queued = false;
}
bool retire_sem(Sem& s) {
  if (s.senders || s.pins) return false;
  s.active = s.used = false;
  return true;
}
void sem_unpin(uint64_t handle, int task, int pid, uint32_t waiting = 0) {
  uint32_t port = 0;
  {
    shm::Hold h(g_sem->lock);
    Sem* s = semaphore_object(handle);
    if (!s || g_sem->task_pid[task] != pid || !s->operations[task]) return;
    if (waiting) {
      SemWait& w = g_sem->waits[waiting];
      if (w.used && w.handle == handle && w.task == task && w.pid == pid) {
        unlink_sem_wait(*s, waiting); w.used = false;
      }
    }
    --s->operations[task]; --s->pins;
    if (retire_sem(*s)) port = s->port;
  }
  // Never acquire IPC while holding the shared semaphore lock.
  if (port) ipc::semaphore_reclaim(port, handle);
}
int64_t sem_now_ns() {
  timespec now{}; clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

}  // namespace

void workloop_request(uint64_t id, int32_t qos) {
  // Called with the kevent lock held; one request per idle workloop (it is marked as
  // being served when a thread collects it).
  uint32_t q = 4;
  uint32_t qos_bits = static_cast<uint32_t>((static_cast<uint32_t>(qos) >> 8) & 0x3fff);
  if (qos_bits) q = static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  Hold h(g_wq_lock);
  Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop, id};
  start_worker(rq);
}

void reset_after_fork() {
  new (&g_wq_lock) Lock();
  g_idle = nullptr;
  g_nworkers = 0;
  g_constrained = 0;
  g_npending = 0;
  g_kevent_requested[0].store(false);
  g_kevent_requested[1].store(false);
  threads_retired_reset();
}

void kill_others() {
  ILOG(kMissing, "execve: other threads of the old image are not stopped");
}

void kevent_request(bool manager) {
  if (manager && g_manager_busy.load()) return;  // the busy manager collects on return
  bool expected = false;
  if (!g_kevent_requested[manager].compare_exchange_strong(expected, true)) return;
  ILOG(kTrap, "  workq: kevent request%s", manager ? " (manager)" : "");
  Hold h(g_wq_lock);
  // The manager thread carries no QoS; a kevent thread runs at default QoS (4).
  start_worker(Request{manager ? (0x00040000 | kFlagKevent | kFlagManager)
                               : (0x00040000 | 0x00004000 | 4 | kFlagKevent)});
}

void spawn(const GuestRegs& r, uint32_t port) {
  auto* s = new Start{r, port};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  create_host_thread(&t, &attr, host_thread_main, s);
  pthread_attr_destroy(&attr);
}

// bsdthread_create(func, func_arg, stack, pthread, flags)
trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[4]);
  if (!(flags & 0x01000000)) return trap::Sys::fail(darwin::EINVAL_);  // PTHREAD_START_CUSTOM
  flags &= ~0x20000000u;                                               // SUSPENDED
  flags |= 0x10000000;                                                 // TSD_BASE_SET
  uint32_t port = ipc::kobject_port(mig::Kobj::kThread, 0);
  GuestRegs r{};
  r.pc = g_reg.thread_start;
  r.x[0] = a[3];  // pthread_t
  r.x[1] = port;
  r.x[2] = a[0];  // func
  r.x[3] = a[1];  // arg
  r.x[4] = a[2];  // stack
  r.x[5] = flags;
  r.sp = a[2];
  r.x18 = a[3] + g_reg.tsd_offset;
  // The port is in the new thread's TSD before the call returns: pthread_join reads it
  // to tell a running thread from an exited one.
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = port;
  spawn(r, port);
  ILOG(kTrap, "  bsdthread_create: port %#x pthread %#llx sig %#llx flags %#x", port,
       (unsigned long long)a[3], (unsigned long long)*reinterpret_cast<uint64_t*>(a[3]), flags);
  return trap::Sys::ok(a[3]);
}

// bsdthread_terminate(stackaddr, size, kthport, sem)
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a) {
  if (a[0] && a[1]) vm::deallocate(a[0], a[1]);
  if (a[3]) threads::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  // The thread is gone: so is its port, and the right libpthread kept for it (a[2]) is
  // released, as XNU does here.
  if (a[2]) {
    ipc::kobject_destroy(static_cast<uint32_t>(a[2]));
    ipc::port_deallocate(static_cast<uint32_t>(a[2]));
  }
  if (gettid() == getpid()) {
    // The main thread (dispatch_main): a host leader that exits turns the process into
    // a zombie in /proc while its threads run on. Park it instead.
    while (true) pause();
  }
  thread_retire();
  pthread_exit(nullptr);
}

// workq_kernreturn(options, item, affinity, prio)
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a) {
  uint32_t op = static_cast<uint32_t>(a[0]);
  switch (op) {
    case 0x020:  // WQOPS_QUEUE_REQTHREADS(n = a[2], priority = a[3])
    case 0x030: {
      int n = static_cast<int>(a[2]);
      Request rq{upcall_from_priority(a[3])};
      Hold h(g_wq_lock);
      for (int i = 0; i < n; ++i) start_worker(rq);
      return trap::Sys::ok();
    }
    case 0x004:  // WQOPS_THREAD_RETURN: park; never returns to the caller
      park_worker(c, 0, 0, false);
      return trap::Sys::ok(c.x()[0], c.x()[1]);  // keeps the new x0/x1
    case 0x100:  // WQOPS_THREAD_WORKLOOP_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), false, true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x040:  // WQOPS_THREAD_KEVENT_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x010:  // QUEUE_NEWSPISUPP
    case 0x080:  // SET_EVENT_MANAGER_PRIORITY
    case 0x400:  // SETUP_DISPATCH
      return trap::Sys::ok();
    case 0x200:  // SHOULD_NARROW
      return trap::Sys::ok(0);
    default:
      ILOG(kMissing, "workq_kernreturn op %#x", op);
      return trap::Sys::fail(darwin::ENOTSUP_);
  }
}

void semaphore_init() {
  g_sem = shm::make<SemTable>();
}

int semaphore_allocate(int owner, int32_t policy, int32_t value, uint64_t* handle) {
  if (!g_sem) return 6;
  shm::Hold h(g_sem->lock);
  if (g_sem->generation == (UINT64_MAX >> 13)) return 6; // never wrap a stale handle
  for (int k = 0; k < kMaxSems - 1; ++k) {
    uint32_t index = 1 + (g_sem->next_sem++ % (kMaxSems - 1));
    Sem& s = g_sem->sems[index];
    if (s.used) continue;
    s.generation = ++g_sem->generation;
    s.count = value; s.port = s.pins = s.head = s.tail = 0;
    s.owner = owner; s.used = s.active = s.senders = true; s.lifo = policy & 2;
    s.seq.fetch_add(1, std::memory_order_release);
    *handle = (s.generation << 13) | index;
    return 0;
  }
  return 6;
}

void semaphore_bind(uint64_t handle, uint32_t port) {
  shm::Hold h(g_sem->lock);
  if (Sem* s = semaphore_object(handle)) s->port = port;
}

int semaphore_pin(uint64_t handle, int task, int pid) {
  if (!g_sem || task < 0 || task >= ipc::kMaxTasks) return 20;
  shm::Hold h(g_sem->lock);
  Sem* s = semaphore_object(handle);
  if (!s || (g_sem->task_pid[task] && g_sem->task_pid[task] != pid)) return 20;
  if (s->pins == UINT32_MAX || s->operations[task] == UINT32_MAX) return 6;
  g_sem->task_pid[task] = pid;
  ++s->pins; ++s->operations[task];
  return 0;
}

bool semaphore_no_senders(uint64_t handle) {
  if (!g_sem) return true;
  shm::Hold h(g_sem->lock);
  Sem* s = semaphore_object(handle);
  if (!s) return true;
  s->senders = false;
  return retire_sem(*s); // active pinned waiters are not aborted by no-senders
}

bool semaphore_deactivate(uint64_t handle, int owner) {
  if (!g_sem) return false;
  shm::Hold h(g_sem->lock);
  Sem* s = semaphore_object(handle);
  if (!s || s->owner != owner) return false;
  s->owner = -1; s->active = false;
  shm::wake_all(&s->seq);
  return true;
}

void semaphore_port_died(uint64_t handle) {
  if (!g_sem) return;
  shm::Hold h(g_sem->lock);
  if (Sem* s = semaphore_object(handle)) {
    s->owner = -1; s->active = s->senders = false;
    shm::wake_all(&s->seq);
    retire_sem(*s);
  }
}

void semaphore_task_gone(int task, void (*reclaim)(uint32_t, uint64_t)) {
  if (!g_sem || task < 0 || task >= ipc::kMaxTasks) return;
  struct Dead { uint32_t port; uint64_t handle; } dead[kMaxSems];
  int count = 0;
  {
    shm::Hold h(g_sem->lock);
    // A killed process cannot unpin its own blocked calls. Reap only its exact epoch.
    int pid = g_sem->task_pid[task];
    for (uint32_t i = 1; i < kMaxSemWaits; ++i) {
      SemWait& w = g_sem->waits[i];
      if (!w.used || w.task != task || w.pid != pid) continue;
      if (Sem* s = semaphore_object(w.handle)) unlink_sem_wait(*s, i);
      w.used = false;
    }
    for (uint32_t i = 1; i < kMaxSems; ++i) {
      Sem& s = g_sem->sems[i];
      if (!s.used || !s.operations[task]) continue;
      s.pins -= s.operations[task]; s.operations[task] = 0;
      if (retire_sem(s)) dead[count++] = {s.port, (s.generation << 13) | i};
    }
    g_sem->task_pid[task] = 0;
  }
  // IPC already held by task_destroy; callback takes no IPC lock and no Sem lock remains.
  for (int i = 0; i < count; ++i) reclaim(dead[i].port, dead[i].handle);
}

// Shared semaphore lock held. Return a sequence word to wake outside the lock.
static int signal_sem_locked(Sem& s, bool all, std::atomic<uint32_t>** wake) {
  if (!s.active) return 37;
  if (s.head) {
    do {
      uint32_t index = s.lifo ? s.tail : s.head;
      unlink_sem_wait(s, index); g_sem->waits[index].granted = true;
    } while (all && s.head);
    s.seq.fetch_add(1, std::memory_order_release); *wake = &s.seq;
  } else if (!all) {
    if (s.count == INT64_MAX) return 6;
    ++s.count;
  }
  return 0;
}

uint64_t semaphore_signal(uint32_t name, bool all) {
  uint64_t handle = 0; int pid = 0, task = ipc::current_task();
  int kr = ipc::semaphore_acquire(name, &handle, &pid);
  if (kr) return kr;
  std::atomic<uint32_t>* wake = nullptr;
  {
    shm::Hold h(g_sem->lock);
    Sem* s = semaphore_object(handle);
    if (!s || g_sem->task_pid[task] != pid || !s->operations[task]) kr = 37;
    else kr = signal_sem_locked(*s, all, &wake);
  }
  if (wake) shm::futex_wake_all(wake);
  sem_unpin(handle, task, pid);
  return kr;
}

static uint64_t semaphore_wait_pinned(uint64_t handle, int task, int pid, int64_t timeout_ns,
                                      uint64_t signal_handle = 0) {
  int kr = 0;
  int64_t now = sem_now_ns();
  int64_t deadline = timeout_ns < 0 ? INT64_MAX :
      (timeout_ns > INT64_MAX - now ? INT64_MAX : now + timeout_ns);
  uint32_t waiting = 0;
  bool interrupted = false;
  while (true) {
    uint32_t seq = 0;
    int64_t left = -1;
    bool pending = false;
    std::atomic<uint32_t>* wake = nullptr;
    {
      shm::Hold h(g_sem->lock);
      Sem* s = semaphore_object(handle);
      if (!s || g_sem->task_pid[task] != pid || !s->operations[task]) kr = 37;
      else if (waiting && g_sem->waits[waiting].granted) kr = 0;
      else if (!s->active) kr = 37;
      else if (interrupted) kr = 14;
      else if (!waiting && s->count > 0) { --s->count; kr = 0; }
      else {
        if (timeout_ns >= 0) left = deadline - sem_now_ns();
        if (timeout_ns >= 0 && left <= 0) kr = 49;
        else {
          if (!waiting) {
            for (int k = 0; k < kMaxSemWaits - 1; ++k) {
              uint32_t index = 1 + (g_sem->next_wait++ % (kMaxSemWaits - 1));
              SemWait& w = g_sem->waits[index];
              if (w.used) continue;
              w = {handle, s->tail, 0, task, pid, true, true, false};
              if (s->tail) g_sem->waits[s->tail].next = index; else s->head = index;
              s->tail = index; waiting = index; break;
            }
          }
          if (!waiting) kr = 6;
          else pending = true;
        }
      }
      // Register/debit the wait FIRST, then signal the other pinned object atomically.
      if (signal_handle) {
        Sem* other = semaphore_object(signal_handle);
        int signaled = other && g_sem->task_pid[task] == pid && other->operations[task] ?
            signal_sem_locked(*other, false, &wake) : 37;
        if (pending && signaled) { kr = signaled; pending = false; }
        signal_handle = 0;
      }
      if (pending) seq = s->seq.load(std::memory_order_acquire);
      else if (s && waiting) {
        // Resolve timeout/interruption versus grant under the SAME lock. A signal
        // after this terminal decision must not donate a credit to a retiring waiter.
        SemWait& w = g_sem->waits[waiting];
        if (w.used && w.handle == handle && w.task == task && w.pid == pid)
          unlink_sem_wait(*s, waiting);
      }
    }
    if (wake) shm::futex_wake_all(wake);
    if (!pending) break;
    // A self wait-signal may have granted this record in the same lock hold.
    {
      shm::Hold h(g_sem->lock);
      if (waiting && g_sem->waits[waiting].used && g_sem->waits[waiting].handle == handle &&
          g_sem->waits[waiting].granted) continue;
    }
    timespec rel{}, *tp = nullptr;
    if (left >= 0) { rel = {static_cast<time_t>(left / 1000000000), static_cast<long>(left % 1000000000)}; tp = &rel; }
    uint32_t index = handle & (kMaxSems - 1);
    // A concurrent grant wins over interruption: check it again under the lock.
    interrupted = futex(&g_sem->sems[index].seq, FUTEX_WAIT, seq, tp) < 0 && errno == EINTR;
  }
  sem_unpin(handle, task, pid, waiting);
  return kr;
}

uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns) {
  uint64_t handle = 0; int pid = 0, task = ipc::current_task();
  int kr = ipc::semaphore_acquire(name, &handle, &pid);
  return kr ? static_cast<uint64_t>(kr) : semaphore_wait_pinned(handle, task, pid, timeout_ns);
}

uint64_t semaphore_wait_signal(uint32_t wait, uint32_t signal, int64_t timeout_ns) {
  uint64_t signaled = 0, handle = 0; int pid = 0, wait_pid = 0, task = ipc::current_task();
  // XNU validates both capabilities before doing either operation.
  int kr = ipc::semaphore_acquire(signal, &signaled, &pid);
  if (kr) return kr;
  kr = ipc::semaphore_acquire(wait, &handle, &wait_pid);
  uint64_t result = kr ? static_cast<uint64_t>(kr) :
      semaphore_wait_pinned(handle, task, wait_pid, timeout_ns, signaled);
  sem_unpin(signaled, task, pid);
  return result;
}

}  // namespace idroid::threads
