// Real cross-process semaphore signal/wait and unrelated local-slot collision control.
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <mach/sync_policy.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
static int failures;
static void check(int good, const char* what) {
  printf("%s: %s\n", good ? "ok" : "FAILED", what); failures += !good;
}
struct Transfer { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t sem[2]; };
struct Message { mach_msg_header_t h; char rest[128]; };
static kern_return_t recv_id(struct Message* m, mach_port_t p) {
  memset(m, 0, sizeof *m);
  return mach_msg(&m->h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *m, p, 1500, 0);
}
static kern_return_t send_id(mach_port_t p, int id, mach_port_t reply) {
  mach_msg_header_t h = {0};
  h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, reply ? MACH_MSG_TYPE_MAKE_SEND : 0);
  h.msgh_remote_port = p; h.msgh_local_port = reply; h.msgh_size = sizeof h; h.msgh_id = id;
  return mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, 0, 1000, 0);
}
static kern_return_t wait_ms(semaphore_t s, unsigned ms) {
  mach_timespec_t t = {ms / 1000, (ms % 1000) * 1000000}; return semaphore_timedwait(s, t);
}
static int child(void) {
  mach_port_array_t names = NULL; mach_msg_type_number_t n = 0;
  if (mach_ports_lookup(mach_task_self(), &names, &n) || !n || !names[0]) return 2;
  mach_port_t parent = names[0], inbox = 0;
  vm_deallocate(mach_task_self(), (vm_address_t)names, n * sizeof *names);
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox)) return 3;
  if (send_id(parent, 900, inbox)) return 4;
  struct { struct Transfer m; char trailer[128]; } x = {0};
  kern_return_t kr = mach_msg(&x.m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof x, inbox, 1500, 0);
  check(!kr && x.m.b.msgh_descriptor_count == 2, "child receives two real semaphore descriptors");
  if (kr) return 5;
  semaphore_t a = x.m.sem[0].name, b = x.m.sem[1].name, local = 0;
  mach_port_urefs_t refs = 0;
  check(!mach_port_get_refs(mach_task_self(), a, MACH_PORT_RIGHT_SEND, &refs) && refs > 0,
        "imported semaphore has a valid send capability");
  kr = semaphore_signal(a); printf("initial imported signal kr=%d\n", kr);
  check(!kr, "signal imported semaphore before any local semaphore exists");
  send_id(parent, 902, 0);
  struct Message m; kr = recv_id(&m, inbox);
  check(!kr && m.h.msgh_id == 903, "parent consumed initial signal");
  kr = semaphore_create(mach_task_self(), &local, SYNC_POLICY_FIFO, 1);
  check(!kr && local, "create unrelated child-local semaphore with one credit");
  kr = wait_ms(a, 0); printf("imported-empty wait after local create kr=%d\n", kr);
  check(kr == KERN_OPERATION_TIMED_OUT, "empty imported object cannot consume local object credit");
  check(local && !wait_ms(local, 0), "local object retains its own independent credit");
  if (local) check(!semaphore_destroy(mach_task_self(), local), "destroy child-local control object");
  send_id(parent, 904, 0);
  kr = wait_ms(b, 1000); printf("imported blocking wait kr=%d\n", kr);
  check(!kr, "parent signal wakes imported semaphore waiter in child");
  check(!semaphore_signal(a), "child signals imported semaphore back to parent");
  send_id(parent, failures ? 999 : 905, 0);
  mach_port_deallocate(mach_task_self(), a); mach_port_deallocate(mach_task_self(), b);
  mach_port_mod_refs(mach_task_self(), inbox, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), parent);
  return failures ? 1 : 0;
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL); if (argc > 1) return child();
  semaphore_t a = 0, b = 0; mach_port_t endpoint = 0;
  kern_return_t kr = semaphore_create(mach_task_self(), &a, SYNC_POLICY_FIFO, 0);
  kr |= semaphore_create(mach_task_self(), &b, SYNC_POLICY_FIFO, 0);
  check(!kr && a && b, "create distinct parent-owned semaphores"); if (kr) return 1;
  kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint);
  kr |= mach_port_insert_right(mach_task_self(), endpoint, endpoint, MACH_MSG_TYPE_MAKE_SEND);
  mach_port_array_t saved = NULL; mach_msg_type_number_t n = 0;
  if (!kr) kr = mach_ports_lookup(mach_task_self(), &saved, &n);
  if (!kr) kr = mach_ports_register(mach_task_self(), &endpoint, 1);
  check(!kr, "isolated registered child rendezvous"); if (kr) return 1;
  char* args[] = {argv[0], "child", NULL}; pid_t pid = 0;
  int spawn = posix_spawn(&pid, argv[0], NULL, NULL, args, environ);
  mach_ports_register(mach_task_self(), saved, n);
  for (mach_msg_type_number_t i = 0; i < n; ++i) if (saved[i]) mach_port_deallocate(mach_task_self(), saved[i]);
  if (saved) vm_deallocate(mach_task_self(), (vm_address_t)saved, n * sizeof *saved);
  printf("child_pid=%d\n", pid); check(!spawn, "spawn independent semaphore receiver"); if (spawn) return 1;
  struct Message m; kr = recv_id(&m, endpoint);
  check(!kr && m.h.msgh_id == 900, "child transfer inbox ready"); if (kr) return 1;
  mach_port_t target = m.h.msgh_remote_port;
  struct Transfer x = {0}; x.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  x.h.msgh_remote_port = target; x.h.msgh_size = sizeof x; x.h.msgh_id = 901; x.b.msgh_descriptor_count = 2;
  for (int i = 0; i < 2; ++i) {
    x.sem[i].name = i ? b : a; x.sem[i].disposition = MACH_MSG_TYPE_COPY_SEND; x.sem[i].type = MACH_MSG_PORT_DESCRIPTOR;
  }
  check(!mach_msg(&x.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof x, 0, 0, 1000, 0),
        "transfer semaphore capabilities through Mach descriptors");
  kr = recv_id(&m, endpoint); check(!kr && m.h.msgh_id == 902, "child completed initial imported signal");
  kr = wait_ms(a, 0); printf("parent observes first imported signal kr=%d\n", kr);
  check(!kr, "parent sees credit from child imported signal");
  send_id(target, 903, 0);
  kr = recv_id(&m, endpoint); check(!kr && m.h.msgh_id == 904, "child ready for cross-process pingpong");
  usleep(20000); check(!semaphore_signal(b), "parent signals original semaphore to child");
  check(!wait_ms(a, 1000), "child signal wakes original parent semaphore waiter");
  kr = recv_id(&m, endpoint); check(!kr && m.h.msgh_id == 905, "child validates imported operations and collision control");
  int status = 0; waitpid(pid, &status, 0); check(WIFEXITED(status) && !WEXITSTATUS(status), "child exits successfully");
  check(!semaphore_destroy(mach_task_self(), a) && !semaphore_destroy(mach_task_self(), b),
        "parent owns and destroys original semaphore objects");
  mach_port_deallocate(mach_task_self(), target); mach_port_deallocate(mach_task_self(), endpoint);
  mach_port_mod_refs(mach_task_self(), endpoint, MACH_PORT_RIGHT_RECEIVE, -1);
  printf("semaphoreipc failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
