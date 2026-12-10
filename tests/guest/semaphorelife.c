// Extend the public cross-process control without duplicating its Mach fixtures.
#define main semaphoreipc_control_main
#include "semaphoreipc.c"
#undef main
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>

struct Waiter { semaphore_t sem; unsigned ms; atomic_int entered; kern_return_t result; };
static void* wait_thread(void* value) {
  struct Waiter* w = value; atomic_store(&w->entered, 1);
  w->result = wait_ms(w->sem, w->ms); return NULL;
}
static void start_waiter(struct Waiter* w, pthread_t* thread, semaphore_t sem, unsigned ms) {
  memset(w, 0, sizeof *w); w->sem = sem; w->ms = ms;
  check(!pthread_create(thread, NULL, wait_thread, w), "start bounded semaphore waiter");
  while (!atomic_load(&w->entered)) usleep(100);
  usleep(20000);
}
struct CreditRace { semaphore_t sem; atomic_int done; int signals; };
static void* credit_writer(void* argument) {
  struct CreditRace* r = argument;
  for (int i = 0; i < 2000; ++i) {
    if (!semaphore_signal(r->sem)) ++r->signals;
    if (i % 2 == 0) usleep(10);
  }
  atomic_store(&r->done, 1); return NULL;
}
static void credit_conservation(void) {
  for (int round = 0; round < 4; ++round) {
    struct CreditRace r = {0}; pthread_t writer; int consumed = 0, bad = 0;
    semaphore_create(mach_task_self(), &r.sem, SYNC_POLICY_FIFO, 0);
    pthread_create(&writer, NULL, credit_writer, &r);
    mach_timespec_t brief = {0, 10000};
    while (!atomic_load(&r.done)) {
      kern_return_t kr = semaphore_timedwait(r.sem, brief);
      if (!kr) ++consumed; else if (kr != KERN_OPERATION_TIMED_OUT) ++bad;
    }
    pthread_join(writer, NULL);
    while (!wait_ms(r.sem, 0)) ++consumed;
    printf("credit race %d signals=%d consumed=%d unexpected=%d\n", round, r.signals, consumed, bad);
    check(!bad && r.signals == 2000 && consumed == r.signals, "timeouts never consume concurrently granted credits");
    semaphore_destroy(mach_task_self(), r.sem);
  }
}
struct Triad { semaphore_t a, b, gate; kern_return_t peer, contender; };
static void* triad_peer(void* argument) {
  struct Triad* t = argument; t->peer = wait_ms(t->b, 1000);
  if (!t->peer) { semaphore_signal(t->a); semaphore_signal(t->gate); }
  return NULL;
}
static void* triad_contender(void* argument) {
  struct Triad* t = argument;
  t->contender = wait_ms(t->gate, 1000);
  if (!t->contender) {
    t->contender = wait_ms(t->a, 0);
    if (!t->contender) semaphore_signal(t->a); // rescue main if atomic registration failed
  }
  return NULL;
}
static void atomic_wait_signal(void) {
  for (int i = 0; i < 8; ++i) {
    struct Triad t = {0}; pthread_t peer, contender;
    semaphore_create(mach_task_self(), &t.a, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &t.b, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &t.gate, SYNC_POLICY_FIFO, 0);
    pthread_create(&peer, NULL, triad_peer, &t); pthread_create(&contender, NULL, triad_contender, &t);
    usleep(2000);
    mach_timespec_t timeout = {1, 0};
    kern_return_t result = semaphore_timedwait_signal(t.a, t.b, timeout);
    pthread_join(peer, NULL); pthread_join(contender, NULL);
    check(!result && !t.peer && t.contender == KERN_OPERATION_TIMED_OUT,
          "atomic wait registration prevents a third contender stealing returned signal");
    semaphore_destroy(mach_task_self(), t.a); semaphore_destroy(mach_task_self(), t.b);
    semaphore_destroy(mach_task_self(), t.gate);
  }
}
static int capacity_baseline;
static int capacity_checkpoint(void) {
  semaphore_t capacity[8191] = {0}; int made = 0;
  for (; made < 8191; ++made)
    if (semaphore_create(mach_task_self(), &capacity[made], SYNC_POLICY_FIFO, 0) || !capacity[made]) break;
  for (int i = 0; i < made; ++i) semaphore_destroy(mach_task_self(), capacity[i]);
  return made;
}
static void local_contracts(void) {
  semaphore_t s = 0;
  check(semaphore_create(mach_task_self(), &s, SYNC_POLICY_FIFO, -1) == KERN_INVALID_ARGUMENT,
        "negative initial value rejects without creating a semaphore");
  check(semaphore_create(mach_task_self(), &s, SYNC_POLICY_FIXED_PRIORITY, 0) == KERN_INVALID_ARGUMENT,
        "unsupported fixed-priority policy rejects");
  check(semaphore_create(mach_task_self(), &s, 0x80, 0) == KERN_INVALID_ARGUMENT, "invalid policy bits reject");
  check(semaphore_signal(MACH_PORT_NULL) == KERN_INVALID_NAME, "null semaphore signal is invalid name");
  check(wait_ms(mach_task_self(), 0) == KERN_INVALID_CAPABILITY, "task port is not semaphore capability");
  check(!semaphore_create(mach_task_self(), &s, SYNC_POLICY_FIFO, 1), "create timedwait control");
  mach_timespec_t bad = {0, 1000000000};
  check(semaphore_timedwait(s, bad) == KERN_INVALID_VALUE, "bad nanoseconds reject without consuming credit");
  mach_timespec_t zero = {0, 0};
  check(semaphore_timedwait_signal(s, MACH_PORT_NULL, zero) == KERN_INVALID_NAME,
        "invalid signal capability propagates before consuming wait credit");
  check(!wait_ms(s, 0), "failed wait-signal preserved original wait credit");
  check(semaphore_timedwait_signal(MACH_PORT_NULL, s, zero) == KERN_INVALID_NAME,
        "invalid wait capability propagates without signaling");
  check(wait_ms(s, 0) == KERN_OPERATION_TIMED_OUT, "failed wait-signal did not prepost signal credit");
  mach_timespec_t brief = {0, 100000000};
  check(!semaphore_timedwait_signal(s, s, brief), "self wait-signal registers wait before signaling");
  check(wait_ms(s, 0) == KERN_OPERATION_TIMED_OUT, "self wait-signal leaves no extra credit");
  check(!semaphore_signal_all(s) && wait_ms(s, 0) == KERN_OPERATION_TIMED_OUT,
        "broadcast without waiters stores no credit");
  struct Waiter a, b; pthread_t ta, tb;
  start_waiter(&a, &ta, s, 1000); start_waiter(&b, &tb, s, 1000);
  check(!semaphore_signal_all(s), "broadcast to current waiters");
  pthread_join(ta, NULL); pthread_join(tb, NULL);
  check(!a.result && !b.result && wait_ms(s, 0) == KERN_OPERATION_TIMED_OUT,
        "broadcast grants both existing waiters only once");
  check(!mach_port_mod_refs(mach_task_self(), s, MACH_PORT_RIGHT_SEND, 1), "retain alias across destroy");
  start_waiter(&a, &ta, s, 1000);
  check(!semaphore_destroy(mach_task_self(), s), "owner deactivates object while waiter pinned");
  pthread_join(ta, NULL);
  check(a.result == KERN_TERMINATED, "destroy wakes already-pinned waiter with TERMINATED");
  check(semaphore_signal(s) == KERN_TERMINATED && wait_ms(s, 0) == KERN_TERMINATED,
        "surviving capability names inactive object rather than a reused slot");
  mach_port_deallocate(mach_task_self(), s);
  check(!semaphore_create(mach_task_self(), &s, SYNC_POLICY_FIFO, 0), "create no-senders control");
  start_waiter(&a, &ta, s, 100);
  check(!mach_port_deallocate(mach_task_self(), s), "release final name while wait is pinned");
  pthread_join(ta, NULL);
  check(a.result == KERN_OPERATION_TIMED_OUT, "no-senders does not abort a pinned active waiter");
  int made = 0;
  for (; made < 20000; ++made) {
    s = 0;
    if (semaphore_create(mach_task_self(), &s, SYNC_POLICY_FIFO, 0) || !s) break;
    if (mach_port_deallocate(mach_task_self(), s)) break;
  }
  check(made == 20000, "last-send-only release reclaims more than one full table of objects");
}

static mach_port_t life_parent(void) {
  mach_port_array_t p = NULL; mach_msg_type_number_t n = 0;
  if (mach_ports_lookup(mach_task_self(), &p, &n) || !n) return 0;
  mach_port_t out = p[0]; vm_deallocate(mach_task_self(), (vm_address_t)p, n * sizeof *p); return out;
}
static void transfer_one(mach_port_t target, semaphore_t sem) {
  struct Transfer m = {0};
  m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  m.h.msgh_remote_port = target; m.h.msgh_id = 920;
  m.h.msgh_size = sizeof(m.h) + sizeof(m.b) + sizeof(m.sem[0]);
  m.b.msgh_descriptor_count = 1; m.sem[0].name = sem;
  m.sem[0].disposition = MACH_MSG_TYPE_COPY_SEND; m.sem[0].type = MACH_MSG_PORT_DESCRIPTOR;
  check(!mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, m.h.msgh_size, 0, 0, 1000, 0),
        "transfer lifecycle semaphore capability");
}
static int life_child(int owner) {
  mach_port_t parent = life_parent(), inbox = 0;
  if (!parent || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox)) return 2;
  if (send_id(parent, 910, inbox)) return 3;
  struct Message m;
  if (owner) {
    semaphore_t sem = 0;
    if (semaphore_create(mach_task_self(), &sem, SYNC_POLICY_FIFO, 0)) return 4;
    transfer_one(parent, sem);
    return recv_id(&m, inbox) || m.h.msgh_id != 911 ? 5 : 0; // exit without destroy
  }
  if (recv_id(&m, inbox)) return 6;
  struct Transfer* transferred = (struct Transfer*)&m;
  if (transferred->b.msgh_descriptor_count != 1) return 7;
  send_id(parent, 912, 0);
  (void)semaphore_wait(transferred->sem[0].name); // parent deliberately SIGKILLs this pinned waiter
  return 8;
}
static void process_lifecycle(const char* program, int owner) {
  mach_port_t endpoint = 0; mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint);
  mach_port_insert_right(mach_task_self(), endpoint, endpoint, MACH_MSG_TYPE_MAKE_SEND);
  mach_port_array_t saved = NULL; mach_msg_type_number_t n = 0;
  mach_ports_lookup(mach_task_self(), &saved, &n); mach_ports_register(mach_task_self(), &endpoint, 1);
  char* args[] = {(char*)program, owner ? "life-owner" : "life-peer", NULL}; pid_t child_pid = 0;
  int spawn = posix_spawn(&child_pid, program, NULL, NULL, args, environ);
  mach_ports_register(mach_task_self(), saved, n);
  for (mach_msg_type_number_t i = 0; i < n; ++i) if (saved[i]) mach_port_deallocate(mach_task_self(), saved[i]);
  if (saved) vm_deallocate(mach_task_self(), (vm_address_t)saved, n * sizeof *saved);
  printf("life_child_pid=%d owner=%d\n", child_pid, owner); check(!spawn, "spawn lifecycle peer"); if (spawn) return;
  struct Message m; kern_return_t kr = recv_id(&m, endpoint);
  check(!kr && m.h.msgh_id == 910, "lifecycle peer ready"); if (kr) return;
  mach_port_t target = m.h.msgh_remote_port; semaphore_t sem = 0;
  if (owner) {
    kr = recv_id(&m, endpoint); check(!kr && m.h.msgh_id == 920, "receive child-owned object");
    sem = ((struct Transfer*)&m)->sem[0].name;
    struct Waiter w; pthread_t th; start_waiter(&w, &th, sem, 1000);
    send_id(target, 911, 0); int status = 0; waitpid(child_pid, &status, 0);
    pthread_join(th, NULL);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "owner process exited without destroy");
    check(w.result == KERN_TERMINATED && semaphore_signal(sem) == KERN_TERMINATED,
          "owner exit wakes pinned foreign waiter and leaves inactive capability");
    mach_port_deallocate(mach_task_self(), sem);
    int available = capacity_checkpoint();
    printf("post-owner-cleanup capacity=%d baseline=%d\n", available, capacity_baseline);
    check(available == capacity_baseline, "owner-exit explicit cleanup restores baseline table capacity");
  } else {
    semaphore_create(mach_task_self(), &sem, SYNC_POLICY_FIFO, 0); transfer_one(target, sem);
    kr = recv_id(&m, endpoint); check(!kr && m.h.msgh_id == 912, "peer starts imported wait before SIGKILL");
    usleep(20000); mach_port_deallocate(mach_task_self(), sem);
    kill(child_pid, SIGKILL); int status = 0; waitpid(child_pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL terminates blocked peer");
    // Compare identical checkpoints: libpthread may legitimately cache a join semaphore.
    int made = capacity_checkpoint();
    printf("post-kill capacity=%d baseline=%d\n", made, capacity_baseline);
    check(made == capacity_baseline, "killed waiter pins leave baseline table capacity available");
  }
  mach_port_deallocate(mach_task_self(), target); mach_port_deallocate(mach_task_self(), endpoint);
  mach_port_mod_refs(mach_task_self(), endpoint, MACH_PORT_RIGHT_RECEIVE, -1);
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL);
  if (argc > 1 && !strcmp(argv[1], "life-owner")) return life_child(1);
  if (argc > 1 && !strcmp(argv[1], "life-peer")) return life_child(0);
  if (argc > 1) return semaphoreipc_control_main(argc, argv);
  semaphoreipc_control_main(argc, argv);
  local_contracts(); credit_conservation(); atomic_wait_signal();
  capacity_baseline = capacity_checkpoint();
  printf("pre-kill capacity=%d\n", capacity_baseline);
  check(capacity_baseline > 0, "capacity checkpoint starts with available slots");
  process_lifecycle(argv[0], 1); process_lifecycle(argv[0], 0);
  printf("semaphorelife failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
