// Task identity is a transferable capability, not an audit token or task right.
#include <mach/mach.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
// iPhoneOS exposes these entry points but intentionally omits mach_vm.h.
extern kern_return_t mach_vm_allocate(vm_map_t, mach_vm_address_t*, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(vm_map_t, mach_vm_address_t, mach_vm_size_t);
static int failures;
static void check(int good, const char* what) {
  printf("%s: %s\n", good ? "ok" : "FAILED", what); failures += !good;
}
struct Transfer {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t token;
};
struct Control { mach_msg_header_t header; unsigned stage; };
static kern_return_t receive(void* buffer, unsigned size, mach_port_t port) {
  memset(buffer, 0, size);
  return mach_msg(buffer, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, size, port, 5000, 0);
}
static kern_return_t send_control(mach_port_t port, unsigned stage, mach_port_t reply) {
  struct Control c = {0}; c.stage = stage;
  c.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, reply ? MACH_MSG_TYPE_MAKE_SEND : 0);
  c.header.msgh_remote_port = port; c.header.msgh_local_port = reply;
  c.header.msgh_size = sizeof c; c.header.msgh_id = 902;
  return mach_msg(&c.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof c, 0, 0, 5000, 0);
}
static mach_port_t rendezvous(void) {
  mach_port_array_t names = NULL; mach_msg_type_number_t count = 0;
  if (mach_ports_lookup(mach_task_self(), &names, &count)) return 0;
  mach_port_t result = count ? names[0] : 0;
  for (mach_msg_type_number_t i = 1; i < count; ++i) if (names[i]) mach_port_deallocate(mach_task_self(), names[i]);
  if (names) vm_deallocate(mach_task_self(), (vm_address_t)names, count * sizeof *names);
  return result;
}
static void self_contract(void) {
  task_id_token_t token = 0; kern_return_t kr = task_create_identity_token(mach_task_self(), &token);
  printf("create kr=%d token=%#x\n", kr, token);
  check(!kr && token, "create actual current-task identity capability"); if (kr || !token) return;
  int pid = -1;
  check(pid_for_task(token, &pid) != KERN_SUCCESS, "identity capability itself grants no task-name operation");
  for (unsigned flavor = TASK_FLAVOR_CONTROL; flavor <= TASK_FLAVOR_NAME; ++flavor) {
    mach_port_t task = 0; kr = task_identity_token_get_task_port(token, flavor, &task);
    printf("self flavor=%u kr=%d task=%#x\n", flavor, kr, task);
    check(!kr && task && !pid_for_task(task, &pid) && pid == getpid(), "resolve self to the requested task flavor");
    if (!kr && task) {
      mach_vm_address_t address = 0;
      kern_return_t alloc = mach_vm_allocate(task, &address, 16384, VM_FLAGS_ANYWHERE);
      check(flavor == TASK_FLAVOR_CONTROL ? !alloc : alloc != KERN_SUCCESS,
            "only CONTROL flavor grants VM allocation");
      if (!alloc) mach_vm_deallocate(mach_task_self(), address, 16384);
      mach_port_deallocate(mach_task_self(), task);
    }
  }
  mach_port_t wrong = 0;
  check(task_identity_token_get_task_port(token, TASK_FLAVOR_MAX + 1, &wrong) == KERN_INVALID_ARGUMENT,
        "invalid task flavor is rejected");
  kr = task_identity_token_get_task_port(mach_task_self(), TASK_FLAVOR_NAME, &wrong);
  printf("wrong-object kr=%d\n", kr);
  check(kr != KERN_SUCCESS, "task port cannot masquerade as identity-token object");
  mach_port_urefs_t refs = 0;
  check(!mach_port_get_refs(mach_task_self(), token, MACH_PORT_RIGHT_SEND, &refs) && refs == 1,
        "resolving does not consume token send right");
  mach_port_t old = token; mach_port_deallocate(mach_task_self(), token);
  check(mach_port_get_refs(mach_task_self(), old, MACH_PORT_RIGHT_SEND, &refs) == KERN_INVALID_NAME,
        "last token-name release removes its capability");
}
static int child(const char* program, int after_exec) {
  mach_port_t parent = rendezvous(), endpoint = 0;
  if (!parent || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint)) return 2;
  if (after_exec) {
    if (send_control(parent, 2, endpoint)) return 3;
  } else {
    task_id_token_t token = 0;
    if (task_create_identity_token(mach_task_self(), &token)) return 4;
    struct Transfer m = {0};
    m.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND);
    m.header.msgh_remote_port = parent; m.header.msgh_local_port = endpoint;
    m.header.msgh_size = sizeof m; m.header.msgh_id = 901;
    m.body.msgh_descriptor_count = 1; m.token.name = token;
    m.token.type = MACH_MSG_PORT_DESCRIPTOR; m.token.disposition = MACH_MSG_TYPE_MOVE_SEND;
    if (mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, 0, 5000, 0)) return 5;
  }
  struct { struct Control message; char trailer[128]; } c;
  if (receive(&c, sizeof c, endpoint)) return 6;
  if (after_exec) return c.message.stage == 3 ? 0 : 7;
  if (c.message.stage != 1) return 8;
  char* args[] = {(char*)program, "after-exec", NULL};
  execve(program, args, environ);
  return 9;
}
static void transfer_exec_exit(const char* program) {
  mach_port_t endpoint = 0;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint) ||
      mach_port_insert_right(mach_task_self(), endpoint, endpoint, MACH_MSG_TYPE_MAKE_SEND)) {
    check(0, "parent endpoint"); return;
  }
  mach_port_array_t saved = NULL; mach_msg_type_number_t count = 0;
  kern_return_t kr = mach_ports_lookup(mach_task_self(), &saved, &count);
  if (!kr) kr = mach_ports_register(mach_task_self(), &endpoint, 1);
  check(!kr, "install isolated inherited rendezvous"); if (kr) return;
  char* args[] = {(char*)program, "creator", NULL}; pid_t pid = 0;
  int spawn = posix_spawn(&pid, program, NULL, NULL, args, environ);
  mach_ports_register(mach_task_self(), saved, count);
  for (mach_msg_type_number_t i = 0; i < count; ++i) if (saved[i]) mach_port_deallocate(mach_task_self(), saved[i]);
  if (saved) vm_deallocate(mach_task_self(), (vm_address_t)saved, count * sizeof *saved);
  printf("creator_pid=%d\n", pid); check(!spawn, "spawn independent token creator");
  struct { struct Transfer message; char trailer[128]; } m;
  kr = spawn ? KERN_FAILURE : receive(&m, sizeof m, endpoint);
  int valid = !kr && m.message.header.msgh_id == 901 && m.message.body.msgh_descriptor_count == 1;
  check(valid, "transfer identity capability through real Mach descriptor");
  if (!valid) { if (!spawn) { int status; waitpid(pid, &status, 0); } return; }
  task_id_token_t token = m.message.token.name; mach_port_t task = 0; int observed = -1;
  kr = task_identity_token_get_task_port(token, TASK_FLAVOR_NAME, &task);
  check(!kr && !pid_for_task(task, &observed) && observed == pid, "received token identifies its creator, not receiver");
  if (task) mach_port_deallocate(mach_task_self(), task);
  send_control(m.message.header.msgh_remote_port, 1, 0);
  mach_port_deallocate(mach_task_self(), m.message.header.msgh_remote_port);
  struct { struct Control message; char trailer[128]; } c;
  kr = receive(&c, sizeof c, endpoint);
  check(!kr && c.message.stage == 2, "creator entered a new executable image");
  task = 0; kr = task_identity_token_get_task_port(token, TASK_FLAVOR_NAME, &task);
  printf("old-token-after-exec kr=%d\n", kr);
  check(kr == KERN_NOT_FOUND && !task, "old token cannot resolve a replacement executable identity");
  if (!kr && task) mach_port_deallocate(mach_task_self(), task);
  if (c.message.header.msgh_remote_port) {
    send_control(c.message.header.msgh_remote_port, 3, 0);
    mach_port_deallocate(mach_task_self(), c.message.header.msgh_remote_port);
  }
  int status = 0; waitpid(pid, &status, 0);
  check(WIFEXITED(status) && !WEXITSTATUS(status), "creator exits normally");
  task = 0; kr = task_identity_token_get_task_port(token, TASK_FLAVOR_NAME, &task);
  check(kr == KERN_NOT_FOUND && !task, "retained token never resolves an exited creator");
  mach_port_urefs_t refs = 0;
  check(!mach_port_get_refs(mach_task_self(), token, MACH_PORT_RIGHT_SEND, &refs) && refs == 1,
        "unresolved identity token stays a valid send capability until release");
  mach_port_deallocate(mach_task_self(), token);
  mach_port_deallocate(mach_task_self(), endpoint);
  mach_port_mod_refs(mach_task_self(), endpoint, MACH_PORT_RIGHT_RECEIVE, -1);
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL);
  if (argc > 1) return child(argv[0], !strcmp(argv[1], "after-exec"));
  self_contract(); transfer_exec_exit(argv[0]);
  printf("taskidentity failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
