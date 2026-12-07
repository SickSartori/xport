// The network controller of the Xbox (nForce "nvnet", registers at 0xFEF00000) emulated for System Link; nic.h.
//
// What the game's driver does with it (analisi-0.5.0/F-rete-nic-xbe.md, checked against the log of MC3_TRACE_NIC): a
// register file; two rings of 8-byte descriptors in RAM (TX, RX); one interrupt (bus level 4). To send, the driver
// fills TX descriptors (bit 31 = the controller's) and writes 1 to the control register at +144; the controller sends the
// frames, gives the descriptors back and raises the interrupt. To receive, the driver leaves RX descriptors with a buffer
// and bit 31; the controller fills the first one, gives it back and raises the interrupt. The frames travel as UDP
// datagrams (nic_frames.h): in the LAN, broadcast on a fixed port; or to a tunnel program (XLink Kai) at an address.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "pc/nic.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "pc/game_pause.h"
#include "pc/kernel_internal.h"
#include "pc/log.h"
#include "pc/mmio.h"
#include "pc/nic_frames.h"
#include "pc/physical_memory.h"
#include "pc/port.h"
#include "pc/settings.h"
#include "pc/xbox_thread.h"

#pragma comment(lib, "ws2_32.lib")

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace xport::pc {
namespace {

constexpr uint32_t kBase = 0xFEF00000, kSize = 0x1000;
constexpr uint32_t kBusLevel = 4;  // the driver's interrupt (KeConnectInterrupt: level 4, ISR 0x3D437B)

// Registers the emulation gives a meaning (offsets from kBase); every other one is memory.
constexpr uint32_t kIrqStatus = 0x000, kIrqMask = 0x004, kTxControl = 0x084, kTxStatus = 0x088, kRxControl = 0x094,
                   kRxStatus = 0x098, kMacLow = 0x0A8, kMacHigh = 0x0AC, kTxRing = 0x100, kRxRing = 0x104,
                   kRingSizes = 0x108, kControl = 0x144, kMiiStatus = 0x180;
// The interrupt status bits: the driver's DPC handles the receive and the transmit work whatever bit woke it, so any two
// of the driver's mask (0x5F) that are not "link change" (0x40) or the one that writes 2 to the control register (0x4).
constexpr uint32_t kIrqRx = 0x01, kIrqTx = 0x02;
void* const kForWrite = reinterpret_cast<void*>(1);  // translate's context for a receive buffer

constexpr uint16_t kLanPort = 9376;     // where System Link frames are broadcast on the LAN
constexpr uint16_t kTunnelPort = 9368;  // where this port listens when tunnelled: xemu's default "UDP Tunnel" bind port
const char* const kDefaultRemote = "127.0.0.1:34523";  // where XLink Kai listens for xemu

std::mutex g_lock;  // the register file and the rings' positions; never held across game code (ISR, DPC)
std::condition_variable g_irq_changed;
uint8_t g_registers[kSize];
uint32_t g_irq_status = 0;
uint32_t g_tx_head = 0, g_rx_head = 0;
bool g_active = false;   // System Link on: the registers do something
bool g_trapped = false;  // the page is reserved: its accesses come here
long g_access_trace_left = 0, g_frame_log_left = 0;
thread_local DWORD g_eip;  // the faulting instruction, for the log

SOCKET g_socket = INVALID_SOCKET;
bool g_tunnel = false;  // frames go to one remote address (and come only from it), not to the LAN
sockaddr_in g_destination{};
std::once_flag g_started;
std::chrono::steady_clock::time_point g_start_time;

uint32_t word_at(uint32_t offset) {
    uint32_t value;
    std::memcpy(&value, g_registers + offset, 4);
    return value;
}

void log_access(const char* kind, uint32_t offset, uint32_t size, uint32_t value) {
    if (InterlockedDecrement(&g_access_trace_left) < 0) return;
    log_line("nic: %s %u at +%03X = %08X (code %08lX)", kind, size, offset, value, g_eip);
}

void log_frame(const char* direction, const uint8_t* frame, size_t size) {
    if (InterlockedDecrement(&g_frame_log_left) < 0) return;
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start_time).count();
    log_line("nic: %s +%lld ms: %s", direction, ms, nic::describe(frame, size).c_str());
}

// The memory a descriptor points at. RAM at its physical address (the driver's rings and receive buffers are contiguous
// memory, and so is what the game sends from there). Memory the game keeps in its heap has no physical address here:
// MmGetPhysicalAddress gives a cookie for it while System Link is on (kernel_memory.cpp, nic_frames.h), and it is read or
// written where it is, if it is committed and the access is allowed.
std::mutex g_windows_lock;
nic::HostWindows g_windows;

uint8_t* translate(void* for_write, uint32_t address, size_t length) {
    if (address < kPhysicalMemorySize) return length <= kPhysicalMemorySize - address ? physical_pointer(address) : nullptr;
    uint32_t host;
    {
        std::lock_guard<std::mutex> lock(g_windows_lock);
        if (!length || !g_windows.decode(address, host)) return nullptr;
    }
    const uintptr_t start = host;
    if (start + length < start) return nullptr;
    const DWORD allowed = for_write ? (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)
                                    : (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                       PAGE_EXECUTE_WRITECOPY);
    for (uintptr_t at = start; at < start + length;) {
        MEMORY_BASIC_INFORMATION region;
        if (!VirtualQuery(reinterpret_cast<void*>(at), &region, sizeof(region)) || region.State != MEM_COMMIT ||
            !(region.Protect & allowed) || (region.Protect & PAGE_GUARD))
            return nullptr;
        at = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    }
    return reinterpret_cast<uint8_t*>(start);
}

// Under g_lock.
void raise(uint32_t bits) {
    g_irq_status |= bits;
    g_irq_changed.notify_all();
}

nic::Descriptor* ring_at(uint32_t register_offset) {
    return reinterpret_cast<nic::Descriptor*>(physical_pointer(word_at(register_offset)));
}
uint32_t tx_count() { return (word_at(kRingSizes) & 0xFFFF) + 1; }
uint32_t rx_count() { return ((word_at(kRingSizes) >> 16) & 0xFFFF) + 1; }

// --- the wire ---

void send_frame(const uint8_t* frame, size_t size) {
    if (g_socket == INVALID_SOCKET) return;
    sendto(g_socket, reinterpret_cast<const char*>(frame), static_cast<int>(size), 0, reinterpret_cast<const sockaddr*>(&g_destination),
           sizeof(g_destination));
}

// The driver wrote 1 to the control register: sends every complete frame in its TX ring and gives the descriptors back.
// Under g_lock. The interrupt is only marked: it is delivered by irq_thread, never from the game's own thread.
void transmit() {
    nic::Descriptor* ring = ring_at(kTxRing);
    const uint32_t count = tx_count();
    if (!ring || count > 256 || !(word_at(kTxControl) & 1)) return;
    uint8_t frame[nic::kMaxFrame];
    size_t size;
    bool any = false;
    while (nic::take_tx_frame(ring, count, g_tx_head, translate, nullptr, frame, sizeof(frame), size)) {
        any = true;
        if (!size) continue;
        log_frame("send", frame, size);
        send_frame(frame, size);
    }
    if (any) raise(kIrqTx);
}

void deliver(const uint8_t* frame, size_t size) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!(word_at(kRxControl) & 1)) return;
    uint8_t own[6];
    nic::mac_from_registers(word_at(kMacLow), word_at(kMacHigh), own);
    if (!nic::accepts(frame, size, own)) return;
    nic::Descriptor* ring = ring_at(kRxRing);
    const uint32_t count = rx_count();
    if (!ring || count > 256) return;
    if (!nic::put_rx_frame(ring, count, g_rx_head, translate, kForWrite, frame, size)) {
        log_line("nic: no free receive descriptor: a frame of %zu bytes dropped", size);
        return;
    }
    log_frame("receive", frame, size);
    raise(kIrqRx);
}

void receive_thread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    uint8_t datagram[2048];
    for (;;) {
        sockaddr_in from{};
        int from_length = sizeof(from);
        const int size = recvfrom(g_socket, reinterpret_cast<char*>(datagram), sizeof(datagram), 0, reinterpret_cast<sockaddr*>(&from), &from_length);
        if (size == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAENOTSOCK) return;
            Sleep(20);  // an error on the socket: not a loop at full speed
            continue;
        }
        // Tunnelled: only the tunnel program's address may send frames in (its port may differ). On the LAN: only addresses of
        // this PC's own network. A frame is trusted as a cable's is; nothing from the Internet at large reaches the game's stack.
        const uint32_t sender = ntohl(from.sin_addr.s_addr);
        if (g_tunnel ? sender != ntohl(g_destination.sin_addr.s_addr) : !nic::is_local_address(sender)) continue;
        deliver(datagram, static_cast<size_t>(size));
    }
}

// Delivers the interrupt while a status bit the driver has not masked is pending, like the level of a real interrupt line.
void irq_thread() {
    // The interrupt service routine and the DPC it queues are game code: they need an Xbox thread context.
    attach_xbox_thread_context(XbeTlsTemplate{}, 0x100);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_lock);
            g_irq_changed.wait(lock, [] { return (g_irq_status & word_at(kIrqMask)) != 0; });
        }
        if (game_paused() || !trigger_interrupt(kBusLevel)) Sleep(5);  // paused, or the driver has not connected yet
    }
}

bool open_transport() {
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_socket == INVALID_SOCKET) return false;
    const BOOL yes = TRUE;
    setsockopt(g_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));  // two copies on one PC
    setsockopt(g_socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    // Without this a datagram sent to a port nobody listens on (the tunnel program is not running) makes a later receive fail.
    const DWORD off = 0;
    DWORD returned;
    WSAIoctl(g_socket, SIO_UDP_CONNRESET, const_cast<DWORD*>(&off), sizeof(off), nullptr, 0, &returned, nullptr, nullptr);

    sockaddr_in local{};
    local.sin_family = AF_INET;
    g_destination = local;
    if (setting("system_link_transport") != 1) {
        // shortcut: the limited broadcast goes out of one adapter (Windows' choice); a PC with several (VPN, virtual) may need
        // the subnet's own broadcast address of each, when someone reports a game that does not see another on the LAN.
        local.sin_port = htons(kLanPort);
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        g_destination.sin_family = AF_INET;
        g_destination.sin_port = htons(kLanPort);
        g_destination.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        log_line("nic: System Link on the LAN: frames broadcast in UDP to port %u", kLanPort);
    } else {
        std::string remote = setting_text("system_link_remote");
        char from_environment[64];
        if (GetEnvironmentVariableA(XPORT_ENV("SYSTEM_LINK_REMOTE"), from_environment, sizeof(from_environment))) remote = from_environment;
        uint32_t address;
        uint16_t port;
        if (remote.empty()) remote = kDefaultRemote;
        if (!nic::parse_endpoint(remote, address, port)) {
            log_line("nic: system_link_remote '%s' is not an address like 127.0.0.1:34523; using %s", remote.c_str(), kDefaultRemote);
            nic::parse_endpoint(kDefaultRemote, address, port);
        }
        g_tunnel = true;
        g_destination.sin_family = AF_INET;
        g_destination.sin_port = htons(port);
        g_destination.sin_addr.s_addr = htonl(address);
        // A tunnel program on this PC needs no more than the loopback: listening on every address would open the game to the LAN.
        // system_link_local (xemu's "bind address") moves it, for two copies on one PC.
        uint32_t local_address = (address >> 24) == 127 ? INADDR_LOOPBACK : INADDR_ANY;
        uint16_t local_port = kTunnelPort;
        std::string bind_to = setting_text("system_link_local");
        if (GetEnvironmentVariableA(XPORT_ENV("SYSTEM_LINK_LOCAL"), from_environment, sizeof(from_environment))) bind_to = from_environment;
        if (!bind_to.empty() && !nic::parse_endpoint(bind_to, local_address, local_port)) {
            log_line("nic: system_link_local '%s' is not an address like 127.0.0.1:9368; using the default", bind_to.c_str());
            local_address = (address >> 24) == 127 ? INADDR_LOOPBACK : INADDR_ANY;
            local_port = kTunnelPort;
        }
        local.sin_port = htons(local_port);
        local.sin_addr.s_addr = htonl(local_address);
        log_line("nic: System Link through a UDP tunnel: frames to %u.%u.%u.%u:%u, listening on port %u", address >> 24,
                 (address >> 16) & 255, (address >> 8) & 255, address & 255, port, local_port);
    }
    if (bind(g_socket, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
        log_line("nic: cannot bind the UDP port (error %d): System Link frames will be dropped", WSAGetLastError());
        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
        return false;
    }
    return true;
}

// At the driver's first "interrupts on": opens the socket and starts the two threads. Not before, so a game that never
// brings the controller up (or a start that fails) opens nothing.
void start() {
    g_start_time = std::chrono::steady_clock::now();
    if (open_transport()) std::thread(receive_thread).detach();
    start_game_code_thread(irq_thread);
}

// --- the registers ---

uint32_t register_read(uint32_t address, uint32_t size) {
    const uint32_t offset = address - kBase;
    uint32_t word;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const uint32_t aligned = offset & ~3u;
        if (!g_active) {
            word = word_at(aligned);
        } else if (aligned == kIrqStatus) {
            word = g_irq_status;
        } else if (aligned == kTxStatus || aligned == kRxStatus || aligned == kMiiStatus) {
            word = 0;  // "stopped" (the driver waits for bit 0 to clear) and no link change
        } else {
            word = word_at(aligned);
        }
    }
    const uint32_t value = (word >> (8 * (offset & 3))) & (size >= 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1);
    log_access("read", offset, size, value);
    return value;
}

void register_write(uint32_t address, uint32_t size, uint32_t value) {
    const uint32_t offset = address - kBase;
    log_access("write", offset, size, value);
    bool begin = false;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_active && size == 4) {
            switch (offset) {
                case kIrqStatus:  // write 1 to clear
                    g_irq_status &= ~value;
                    return;
                case kMiiStatus:
                    return;
                case kIrqMask:
                    std::memcpy(g_registers + offset, &value, 4);
                    begin = value != 0;
                    g_irq_changed.notify_all();  // the DPC puts the mask back after the work: what arrived meanwhile is delivered
                    break;
                case kControl:
                    // 4 starts a reset the driver waits on (bit 3 set when done); 1 sends what is in the TX ring.
                    value |= (value & 4) ? 8 : 0;
                    std::memcpy(g_registers + offset, &value, 4);
                    if (value & 1) transmit();
                    break;
                case kTxRing:
                case kRxRing:
                case kRingSizes:
                    std::memcpy(g_registers + offset, &value, 4);
                    g_tx_head = g_rx_head = 0;  // the driver sets the rings up: both start at their first descriptor
                    break;
                default:
                    std::memcpy(g_registers + offset, &value, 4);
                    break;
            }
        } else {
            std::memcpy(g_registers + offset, &value, size);
        }
    }
    if (begin) std::call_once(g_started, start);
}

const MmioDevice kDevice{register_read, register_write};

}  // namespace

void nic_map_registers() {
    wchar_t trace[16] = {};
    const bool traced = GetEnvironmentVariableW(XPORT_ENV_W("TRACE_NIC"), trace, 16) != 0;
    g_active = setting("system_link") != 0;
    if (traced) {
        const long count = _wtol(trace);
        g_access_trace_left = count > 1 ? count : 5000;
    }
    g_frame_log_left = traced ? 5000 : 40;
    if (g_active || traced) {
        g_trapped = VirtualAlloc(reinterpret_cast<void*>(static_cast<uintptr_t>(kBase)), kSize, MEM_RESERVE, PAGE_NOACCESS) != nullptr;
        log_line("nic: %s%s%s", g_trapped ? "registers emulated" : "cannot reserve the registers, not emulated",
                 g_active ? " (System Link on)" : "", traced ? " (" XPORT_ENV("TRACE_NIC") ")" : "");
    }
    if (!g_trapped) {
        g_active = false;
        // The adapter the network stack initialises and finds without a link: plain memory.
        if (!VirtualAlloc(reinterpret_cast<void*>(static_cast<uintptr_t>(kBase)), kSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
            log_line("cannot map the network controller at %08X (error %lu)", kBase, GetLastError());
        }
    }
}

bool nic_handle_access_violation(CONTEXT* context, uint32_t address) {
    if (!g_trapped || address < kBase || address >= kBase + kSize) return false;
    g_eip = context->Eip;
    if (address - kBase + 4 <= kSize && emulate_mmio_access(context, address, kDevice)) return true;
    // An instruction the decoder does not know (a string copy, say): plain memory again, holding what was written.
    const auto* code = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(context->Eip));
    log_line("nic: cannot emulate the access at %08lX (address %08X, code %02X %02X %02X %02X): plain memory from now",
             context->Eip, address, code[0], code[1], code[2], code[3]);
    void* base = reinterpret_cast<void*>(static_cast<uintptr_t>(kBase));
    if (!VirtualAlloc(base, kSize, MEM_COMMIT, PAGE_READWRITE)) return false;
    std::memcpy(base, g_registers, kSize);
    g_trapped = false;
    g_active = false;
    return true;
}

uint32_t nic_link_state() { return g_active ? 0x0B : 0; }

uint32_t nic_host_address(uint32_t host_address) {
    std::lock_guard<std::mutex> lock(g_windows_lock);
    return g_windows.encode(host_address);
}

}  // namespace xport::pc
