// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>
#include "trap.h"

namespace idroid::trap {
inline constexpr uint32_t kInterfaceIndex = 4;
// The guest's virtual loopback/default-route interfaces and Network.framework's
// NECP view of those routes. The default route is measured with host sockets;
// it is not a claim that a public Internet service is reachable.
bool net_state_call(Ctx&, int number, const uint64_t* args, Sys* result);
bool net_state_sysctl(const int* name, unsigned length, uint64_t oldp,
                      uint64_t oldlenp, uint64_t newp, uint64_t newlen, Sys* result);
// Call before closing/replacing a descriptor. Unlike a socket, NECP is a local
// policy object carried by an eventfd and must not survive descriptor reuse.
void net_state_closed(int fd);
}
