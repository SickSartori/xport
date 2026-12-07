#pragma once

#include <windows.h>

#include <cstdint>

namespace xport::pc {

// The Xbox's network controller (nForce "nvnet", registers at 0xFEF00000), for System Link. The game's own driver and
// network stack (XNet) run unchanged on it: it sends the frames the driver queues, and gives the driver the frames that
// arrive. With the setting system_link at 0 (the default) nothing of this runs: the registers are plain memory and the
// cable is "unplugged", as before. <GAME>_TRACE_NIC=<n> logs the registers' first n accesses and the first frames.

// Called once at start, after the settings are read: reserves the registers' page for the emulation, or maps it as plain
// memory when the game's driver has nothing to talk to.
void nic_map_registers();

// An access to the registers' page; false when the address is not the controller's.
bool nic_handle_access_violation(CONTEXT* context, uint32_t address);

// The "physical address" MmGetPhysicalAddress gives for memory that is not the Xbox's RAM (the game's heap), while System
// Link is on: something nic.cpp can read or write in place. 0 when it cannot give one.
uint32_t nic_host_address(uint32_t host_address);

// What PhyGetLinkState returns: 0 without System Link, else "linked, 100 Mbit, full duplex" (0x0B).
uint32_t nic_link_state();

}  // namespace xport::pc
