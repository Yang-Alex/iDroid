// MOVE_RECEIVE removes old port-set memberships, preserving queued and later messages.
#include <mach/mach.h>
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
struct Transfer { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t right; };
struct Message { mach_msg_header_t h; char trailer[128]; };
static kern_return_t send_id(mach_port_t port, int id) {
  mach_msg_header_t h = {0}; h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  h.msgh_remote_port = port; h.msgh_size = sizeof h; h.msgh_id = id;
  return mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, 0, 1000, 0);
}
static kern_return_t receive(struct Message* m, mach_port_t port, unsigned timeout) {
  memset(m, 0, sizeof *m);
  return mach_msg(&m->h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *m, port, timeout, 0);
}
static int members(mach_port_t port) {
  mach_port_status_t s = {0}; mach_msg_type_number_t count = MACH_PORT_RECEIVE_STATUS_COUNT;
  kern_return_t kr = mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS,
      (mach_port_info_t)&s, &count);
  return kr ? -1 : (int)s.mps_pset;
}
static int child(void) {
  mach_port_array_t names = NULL; mach_msg_type_number_t count = 0;
  if (mach_ports_lookup(mach_task_self(), &names, &count) || !count || !names[0]) return 2;
  mach_port_t parent = names[0];
  vm_deallocate(mach_task_self(), (vm_address_t)names, count * sizeof *names);
  mach_port_t inbox = 0;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox)) return 3;
  struct Transfer ready = {0}; ready.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND);
  ready.h.msgh_remote_port = parent; ready.h.msgh_local_port = inbox; ready.h.msgh_id = 900;
  ready.h.msgh_size = sizeof(mach_msg_header_t);
  if (mach_msg(&ready.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, ready.h.msgh_size, 0, 0, 1000, 0)) return 4;
  struct { struct Transfer message; char trailer[128]; } m = {0};
  kern_return_t kr = mach_msg(&m.message.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, inbox, 1000, 0);
  check(!kr && m.message.h.msgh_id == 901 && m.message.b.msgh_descriptor_count == 1 &&
      m.message.right.disposition == MACH_MSG_TYPE_PORT_RECEIVE, "child receives translated receive-right descriptor");
  if (kr) return 5;
  mach_port_t moved = m.message.right.name;
  check(members(moved) == 0, "new owner inherits no previous-owner port-set membership");
  // Let parent probe the old set while the original message is still queued.
  send_id(parent, 902);
  struct Message c;
  kr = receive(&c, inbox, 1000); check(!kr && c.h.msgh_id == 903, "parent finished old-set control");
  kr = receive(&c, moved, 1000);
  check(!kr && c.h.msgh_id == 700, "queued-before-move message reaches new receive owner");
  mach_port_t set = 0;
  kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
  if (!kr) kr = mach_port_insert_member(mach_task_self(), moved, set);
  check(!kr, "new owner can join its own independent port set");
  send_id(parent, 904);
  kr = receive(&c, set, 1500);
  check(!kr && c.h.msgh_id == 701 && c.h.msgh_local_port == moved,
        "later message wakes new owner's port-set receiver with correct local name");
  check(receive(&c, set, 0) == MACH_RCV_TIMED_OUT, "no duplicate delivery to new owner");
  send_id(parent, failures ? 999 : 905);
  mach_port_mod_refs(mach_task_self(), moved, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_mod_refs(mach_task_self(), set, MACH_PORT_RIGHT_PORT_SET, -1);
  mach_port_mod_refs(mach_task_self(), inbox, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), parent);
  return failures ? 1 : 0;
}
static void scenario(const char* program, int in_set) {
  printf("scenario=%s\n", in_set ? "previously-in-set" : "not-in-set");
  mach_port_t endpoint = 0, port = 0, set = 0;
  kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint);
  kr |= mach_port_insert_right(mach_task_self(), endpoint, endpoint, MACH_MSG_TYPE_MAKE_SEND);
  kr |= mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  kr |= mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
  kr |= mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
  if (in_set) kr |= mach_port_insert_member(mach_task_self(), port, set);
  check(!kr && members(port) == in_set, "original receive right and set fixture"); if (kr) return;
  mach_port_array_t saved = NULL; mach_msg_type_number_t count = 0;
  kr = mach_ports_lookup(mach_task_self(), &saved, &count);
  if (!kr) kr = mach_ports_register(mach_task_self(), &endpoint, 1);
  if (kr) { check(0, "registered rendezvous"); return; }
  char* args[] = {(char*)program, "child", NULL}; pid_t pid = 0;
  int spawn = posix_spawn(&pid, program, NULL, NULL, args, environ);
  mach_ports_register(mach_task_self(), saved, count);
  for (mach_msg_type_number_t i = 0; i < count; ++i) if (saved[i]) mach_port_deallocate(mach_task_self(), saved[i]);
  if (saved) vm_deallocate(mach_task_self(), (vm_address_t)saved, count * sizeof *saved);
  printf("child_pid=%d\n", pid); check(!spawn, "spawn independent new receive owner"); if (spawn) return;
  struct Message c;
  kr = receive(&c, endpoint, 1000);
  check(!kr && c.h.msgh_id == 900, "child's receive-right transfer inbox ready"); if (kr) return;
  mach_port_t child_inbox = c.h.msgh_remote_port;
  check(!send_id(port, 700), "queue message before receive-right transfer");
  struct Transfer m = {0}; m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  m.h.msgh_remote_port = child_inbox; m.h.msgh_size = sizeof m; m.h.msgh_id = 901;
  m.b.msgh_descriptor_count = 1; m.right.name = port;
  m.right.disposition = MACH_MSG_TYPE_MOVE_RECEIVE; m.right.type = MACH_MSG_PORT_DESCRIPTOR;
  kr = mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, 0, 1000, 0);
  check(!kr, "MOVE_RECEIVE transfers real queued receive right");
  mach_port_type_t type = 0;
  kr = mach_port_type(mach_task_self(), port, &type);
  check(!kr && (type & MACH_PORT_TYPE_SEND) && !(type & MACH_PORT_TYPE_RECEIVE),
        "old owner retains send right but no receive right");
  kr = receive(&c, endpoint, 1000); check(!kr && c.h.msgh_id == 902, "child accepted ownership before old-set probe");
  kr = receive(&c, set, 0);
  printf("old-set receive kr=%#x id=%d\n", kr, c.h.msgh_id);
  check(kr == MACH_RCV_TIMED_OUT, "old owner's set cannot consume queued moved-port message");
  send_id(child_inbox, 903);
  kr = receive(&c, endpoint, 1500); check(!kr && c.h.msgh_id == 904, "new owner ready for later message");
  usleep(20000); // Give its bounded receive time to block, as in existing portsets control.
  check(!send_id(port, 701), "old send right still sends to moved receive owner");
  kr = receive(&c, endpoint, 2000); check(!kr && c.h.msgh_id == 905, "child validates queued and later message control");
  int status = 0; waitpid(pid, &status, 0);
  check(WIFEXITED(status) && !WEXITSTATUS(status), "new owner exits successfully");
  mach_port_deallocate(mach_task_self(), child_inbox);
  mach_port_deallocate(mach_task_self(), port);
  mach_port_deallocate(mach_task_self(), endpoint);
  mach_port_mod_refs(mach_task_self(), endpoint, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_mod_refs(mach_task_self(), set, MACH_PORT_RIGHT_PORT_SET, -1);
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL);
  if (argc > 1) return child();
  scenario(argv[0], 0); scenario(argv[0], 1);
  printf("movereceive failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
