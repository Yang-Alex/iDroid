// Exercise the actual Mach right table through MIG mach_port_get_refs (3207).
// WebKit adopts memory-entry send rights and checks this exact API at startup.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>

static int failures;
static void check_kr(kern_return_t got, kern_return_t wanted, const char *label) {
  printf("%s: %s kr=%d expected=%d\n", got == wanted ? "ok" : "FAILED", label, got, wanted);
  failures += got != wanted;
}
static void check_refs(mach_port_t name, mach_port_right_t right,
                       mach_port_urefs_t wanted, const char *label) {
  struct { uint32_t before; mach_port_urefs_t refs; uint32_t after; } value = {0x12345678, 999, 0x90abcdef};
  kern_return_t kr = mach_port_get_refs(mach_task_self(), name, right, &value.refs);
  int good = !kr && value.refs == wanted && value.before == 0x12345678 && value.after == 0x90abcdef;
  printf("%s: %s kr=%d refs=%u expected=%u\n", good ? "ok" : "FAILED", label, kr, value.refs, wanted);
  failures += !good;
}
int main(void) {
  setbuf(stdout, NULL);
  task_t task = mach_task_self();
  mach_port_t receive = MACH_PORT_NULL;
  check_kr(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &receive), KERN_SUCCESS, "allocate receive right");
  if (MACH_PORT_VALID(receive)) {
    check_refs(receive, MACH_PORT_RIGHT_RECEIVE, 1, "receive right has one reference");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 0, "absent valid right succeeds with zero");
    check_kr(mach_port_insert_right(task, receive, receive, MACH_MSG_TYPE_MAKE_SEND), KERN_SUCCESS, "make send right");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 1, "send reference starts at one");
    check_kr(mach_port_mod_refs(task, receive, MACH_PORT_RIGHT_SEND, 3), KERN_SUCCESS, "increase real send urefs");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 4, "send count reflects increased urefs");
    check_kr(mach_port_deallocate(task, receive), KERN_SUCCESS, "deallocate one send uref");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 3, "deallocation decreases send urefs");
    check_kr(mach_port_mod_refs(task, receive, MACH_PORT_RIGHT_SEND, -1), KERN_SUCCESS, "decrease send urefs");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 2, "send count reflects explicit decrease");
    mach_port_t once = MACH_PORT_NULL;
    mach_msg_type_name_t type = 0;
    check_kr(mach_port_extract_right(task, receive, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &type), KERN_SUCCESS, "extract send-once right");
    if (MACH_PORT_VALID(once)) {
      check_refs(once, MACH_PORT_RIGHT_SEND_ONCE, 1, "send-once right has one reference");
      check_refs(once, MACH_PORT_RIGHT_SEND, 0, "send-once does not invent ordinary send refs");
      check_kr(mach_port_deallocate(task, once), KERN_SUCCESS, "release send-once right");
    }
    check_kr(mach_port_mod_refs(task, receive, MACH_PORT_RIGHT_RECEIVE, -1), KERN_SUCCESS, "destroy receive right while send urefs remain");
    check_refs(receive, MACH_PORT_RIGHT_SEND, 0, "dead port no longer has send rights");
    check_refs(receive, MACH_PORT_RIGHT_DEAD_NAME, 2, "port death preserves actual urefs as dead-name refs");
    check_kr(mach_port_mod_refs(task, receive, MACH_PORT_RIGHT_DEAD_NAME, -2), KERN_SUCCESS, "release converted dead-name references");
  }
  mach_port_t set = MACH_PORT_NULL;
  check_kr(mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set), KERN_SUCCESS, "allocate port set");
  if (MACH_PORT_VALID(set)) {
    check_refs(set, MACH_PORT_RIGHT_PORT_SET, 1, "port-set reference is one");
    check_refs(set, MACH_PORT_RIGHT_RECEIVE, 0, "port set has no receive right");
    check_kr(mach_port_mod_refs(task, set, MACH_PORT_RIGHT_PORT_SET, -1), KERN_SUCCESS, "release port set");
  }
  mach_port_t dead = MACH_PORT_NULL;
  check_kr(mach_port_allocate(task, MACH_PORT_RIGHT_DEAD_NAME, &dead), KERN_SUCCESS, "allocate dead name");
  if (MACH_PORT_VALID(dead)) {
    check_refs(dead, MACH_PORT_RIGHT_DEAD_NAME, 1, "allocated dead name starts at one");
    check_kr(mach_port_mod_refs(task, dead, MACH_PORT_RIGHT_DEAD_NAME, 2), KERN_SUCCESS, "increase dead-name refs");
    check_refs(dead, MACH_PORT_RIGHT_DEAD_NAME, 3, "dead-name count reflects real urefs");
    check_refs(dead, MACH_PORT_RIGHT_SEND_ONCE, 0, "dead name has no live send-once right");
    check_kr(mach_port_mod_refs(task, dead, MACH_PORT_RIGHT_DEAD_NAME, -3), KERN_SUCCESS, "release dead-name refs");
  }
  mach_port_urefs_t refs = 0;
  check_kr(mach_port_get_refs(task, 0x7fffff03, MACH_PORT_RIGHT_SEND, &refs), KERN_INVALID_NAME, "unknown name is rejected");
  check_kr(mach_port_get_refs(task, task, MACH_PORT_RIGHT_NUMBER, &refs), KERN_INVALID_VALUE, "invalid right number is rejected");
  check_refs(MACH_PORT_NULL, MACH_PORT_RIGHT_SEND, 1, "canonical null send-right sentinel");
  check_refs(MACH_PORT_DEAD, MACH_PORT_RIGHT_SEND_ONCE, 1, "canonical dead send-once sentinel");
  check_kr(mach_port_get_refs(task, MACH_PORT_NULL, MACH_PORT_RIGHT_RECEIVE, &refs), KERN_INVALID_NAME, "null has no receive right");
  if (!failures) puts("done");
  return failures != 0;
}
