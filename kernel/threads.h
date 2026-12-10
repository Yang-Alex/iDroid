// SPDX-License-Identifier: GPL-3.0-or-later

// Guest threads: pthreads (bsdthread_create/terminate) and the workqueue
// (workq_kernreturn), each a host thread running guest code natively.
#pragma once
#include <cstdint>
#include <ucontext.h>

#include "trap.h"

namespace idroid::threads {

struct GuestRegs {
  uint64_t x[8];
  uint64_t sp, pc, x18;
};

// Values from bsdthread_register.
struct Registration {
  uint64_t thread_start, wqthread, pthread_size;
  uint32_t tsd_offset;
  uint32_t mach_thread_self_offset;  // the kernel stores the thread port in this TSD slot
};
extern Registration g_reg;

// Starts a host thread that enters guest code with these registers.
void spawn(const GuestRegs& r, uint32_t thread_port);

trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a);
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a);

// In a new process: forget private workqueue state, retaining shared Mach objects.
void reset_after_fork();
// exec: other guest threads of the process end.
void kill_others();

// The workqueue kqueue has deliverable events: make sure a worker will collect them.
void kevent_request(bool manager);
// A workloop has events or a thread request: make sure a thread will serve it.
void workloop_request(uint64_t id, int32_t qos);

// Before the first fork: shared, bounded Mach semaphore state.
void semaphore_init();
// IPC callbacks: called with IPC locked, then acquire only the shared semaphore lock.
int semaphore_allocate(int owner, int32_t policy, int32_t value, uint64_t* handle);
void semaphore_bind(uint64_t handle, uint32_t port);
int semaphore_pin(uint64_t handle, int task, int pid);
bool semaphore_no_senders(uint64_t handle);
void semaphore_port_died(uint64_t handle);
bool semaphore_deactivate(uint64_t handle, int owner);
void semaphore_task_gone(int task, void (*reclaim)(uint32_t, uint64_t));
uint64_t semaphore_signal(uint32_t name, bool all);
// timeout_ns < 0: forever. Destruction interrupts already-pinned operations with37.
uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns);
uint64_t semaphore_wait_signal(uint32_t wait, uint32_t signal, int64_t timeout_ns);

}  // namespace idroid::threads
