#pragma once

// The network controller's wire side, without Windows or the emulated Xbox: Ethernet frames, the controller's
// descriptors (8 bytes: a physical address and flags), which frames the controller accepts, and the "host:port" of a
// tunnel. nic.cpp drives these against the game's memory and a UDP socket; the tests run them on arrays.
//
// The tunnel's datagram is an Ethernet frame as it is, no header and no checksum: one frame per datagram, the same as
// QEMU's `-netdev socket,udp=` that xemu's "UDP Tunnel" uses (read in xemu's ui/xemu-net.c and QEMU's net/socket.c).

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace xport::pc::nic {

constexpr size_t kHeaderSize = 14;  // destination, source, EtherType
constexpr size_t kMaxFrame = 1518;  // the longest datagram taken as a frame

// --- descriptors (observed in the XBE's driver, analisi-0.5.0/F-rete-nic-xbe.md §2) ---

struct Descriptor {
    uint32_t address;  // physical
    uint32_t flags;
};
constexpr uint32_t kOwnedByNic = 0x80000000;  // set by the driver for a descriptor the controller may use
constexpr uint32_t kLastPiece = 0x00010000;   // the last (or only) piece of a frame
constexpr uint32_t kLengthMask = 0x0000FFFF;  // TX: piece length - 1; RX buffer size - 1 and, when given back, the frame's length

// Where a descriptor's address is in the host's memory, for `length` bytes (nullptr: not memory the controller may use).
using Translate = uint8_t* (*)(void* context, uint32_t physical, size_t length);

// A frame from the TX ring: the pieces from `head` up to the one marked last, joined into `out`. Gives the
// descriptors back (bit 31 cleared) and moves `head` on. False when there is no complete frame yet (nothing
// consumed). A frame longer than `capacity` or with a piece outside memory is consumed and reported with size 0.
inline bool take_tx_frame(Descriptor* ring, uint32_t count, uint32_t& head, Translate translate, void* context, uint8_t* out,
                          size_t capacity, size_t& size) {
    size = 0;
    if (!count) return false;
    uint32_t pieces = 0;
    bool complete = false;
    for (uint32_t i = head; pieces < count; i = (i + 1) % count, ++pieces) {
        if (!(ring[i].flags & kOwnedByNic)) break;
        if (ring[i].flags & kLastPiece) {
            complete = true;
            ++pieces;
            break;
        }
    }
    if (!complete) return false;
    bool good = true;
    for (uint32_t n = 0; n < pieces; ++n) {
        Descriptor& d = ring[head];
        const size_t length = (d.flags & kLengthMask) + 1;
        const uint8_t* source = translate(context, d.address, length);
        if (good && source && size + length <= capacity) {
            std::memcpy(out + size, source, length);
            size += length;
        } else {
            good = false;
        }
        d.flags &= ~kOwnedByNic;
        head = (head + 1) % count;
    }
    if (!good) size = 0;
    return true;
}

// A received frame into the RX ring's next free descriptor: copied to its buffer, the descriptor given back with the
// frame's length and "last piece" (what the driver reads). False when the ring has none free or the frame does not fit.
inline bool put_rx_frame(Descriptor* ring, uint32_t count, uint32_t& head, Translate translate, void* context,
                         const uint8_t* frame, size_t size) {
    if (!count || size == 0 || size > kLengthMask) return false;
    Descriptor& d = ring[head];
    if (!(d.flags & kOwnedByNic)) return false;
    if (size > (d.flags & kLengthMask) + 1) return false;
    uint8_t* buffer = translate(context, d.address, size);
    if (!buffer) return false;
    std::memcpy(buffer, frame, size);
    d.flags = kLastPiece | static_cast<uint32_t>(size);  // bit 31 clear: the driver owns it again
    head = (head + 1) % count;
    return true;
}

// --- addresses and filtering ---

// The address the driver programs into MacAddrA (bytes 0-3, first byte lowest) and MacAddrB (bytes 4-5).
inline void mac_from_registers(uint32_t low, uint32_t high, uint8_t mac[6]) {
    for (int i = 0; i < 4; ++i) mac[i] = static_cast<uint8_t>(low >> (8 * i));
    mac[4] = static_cast<uint8_t>(high);
    mac[5] = static_cast<uint8_t>(high >> 8);
}

inline bool mac_is_zero(const uint8_t mac[6]) {
    static const uint8_t zero[6] = {};
    return std::memcmp(mac, zero, 6) == 0;
}

inline bool destination_is_broadcast(const uint8_t* frame) {
    for (int i = 0; i < 6; ++i)
        if (frame[i] != 0xFF) return false;
    return true;
}

// A frame this controller takes: a datagram of a frame's size, sent by another address than its own (the copy of the
// frame that a broadcast brings back to the sender), for its address or for everyone (the driver, too, passes nothing else).
inline bool accepts(const uint8_t* frame, size_t size, const uint8_t own[6]) {
    if (size < kHeaderSize || size > kMaxFrame || mac_is_zero(own)) return false;
    if (std::memcmp(frame + 6, own, 6) == 0) return false;
    return destination_is_broadcast(frame) || std::memcmp(frame, own, 6) == 0;
}

// --- the game's heap, for the controller ---

// A buffer the game keeps in its heap has no physical address, and the descriptor holds 32 bits, the same as a pointer
// (and the process is large-address-aware: a pointer may use bit 31 too). So MmGetPhysicalAddress hands out a cookie
// instead: bit 31, the number of a 1 MB window of the host's memory and the offset in it. The windows are numbered as
// they are met (2048 of them, 2 GB of heap), and a window keeps its number for the life of the process.
class HostWindows {
public:
    static constexpr uint32_t kTag = 0x80000000;
    static constexpr uint32_t kOffsetBits = 20;
    static constexpr uint32_t kOffsetMask = (1u << kOffsetBits) - 1;
    static constexpr uint32_t kSlots = 1u << (31 - kOffsetBits);

    // The cookie for a host address; 0 when all the windows are taken.
    uint32_t encode(uint32_t host) {
        const uint32_t base = host & ~kOffsetMask;
        uint32_t slot = last_ < count_ && bases_[last_] == base ? last_ : count_;
        for (uint32_t i = 0; slot == count_ && i < count_; ++i)
            if (bases_[i] == base) slot = i;
        if (slot == count_) {
            if (count_ == kSlots) return 0;
            bases_[count_++] = base;
        }
        last_ = slot;
        return kTag | (slot << kOffsetBits) | (host & kOffsetMask);
    }

    // The host address of a cookie; false for anything that is not one handed out.
    bool decode(uint32_t cookie, uint32_t& host) const {
        if (!(cookie & kTag)) return false;
        const uint32_t slot = (cookie & ~kTag) >> kOffsetBits;
        if (slot >= count_) return false;
        host = bases_[slot] + (cookie & kOffsetMask);
        return true;
    }

private:
    uint32_t bases_[kSlots];
    uint32_t count_ = 0;
    uint32_t last_ = 0;
};

// --- who may send frames in ---

// An IPv4 address (host order) of this PC or its own network: loopback, link-local, or a private range. System Link on
// the LAN takes no frame from anywhere else.
inline bool is_local_address(uint32_t a) {
    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 16) == 0xC0A8 || (a >> 20) == 0xAC1 || (a >> 16) == 0xA9FE;
}

// --- the tunnel's remote address ---

// "a.b.c.d:port": an IPv4 address in dotted decimal and a port from 1 to 65535, in host order. No names: a tunnel is
// to a program on this PC or a PC given by its address.
inline bool parse_endpoint(const std::string& text, uint32_t& address, uint16_t& port) {
    unsigned a, b, c, d, p;
    int used = 0;
    if (std::sscanf(text.c_str(), "%u.%u.%u.%u:%u%n", &a, &b, &c, &d, &p, &used) != 5) return false;
    if (static_cast<size_t>(used) != text.size() || a > 255 || b > 255 || c > 255 || d > 255 || p < 1 || p > 65535) return false;
    address = (a << 24) | (b << 16) | (c << 8) | d;
    port = static_cast<uint16_t>(p);
    return true;
}

// --- for the log ---

inline const char* ethertype_name(uint16_t type) {
    switch (type) {
        case 0x0800: return "IPv4";
        case 0x0806: return "ARP";
        case 0x86DD: return "IPv6";
        default: return "?";
    }
}

// One line about a frame: its length, the two addresses and the EtherType; for IPv4/UDP the two ends with their ports
// (a DHCP request is 68 -> 67), so the log shows what the game's network stack is saying.
inline std::string describe(const uint8_t* frame, size_t size) {
    if (size < kHeaderSize) return "short frame";
    char text[200];
    const uint16_t type = static_cast<uint16_t>(frame[12] << 8 | frame[13]);
    int n = std::snprintf(text, sizeof(text), "%zu bytes %02X:%02X:%02X:%02X:%02X:%02X > %02X:%02X:%02X:%02X:%02X:%02X %s %04X",
                          size, frame[6], frame[7], frame[8], frame[9], frame[10], frame[11], frame[0], frame[1], frame[2],
                          frame[3], frame[4], frame[5], ethertype_name(type), type);
    if (type == 0x0800 && size >= kHeaderSize + 20 && (frame[14] >> 4) == 4) {
        const uint8_t* ip = frame + kHeaderSize;
        const size_t header = static_cast<size_t>(ip[0] & 15) * 4;
        n += std::snprintf(text + n, sizeof(text) - n, " proto %u %u.%u.%u.%u", ip[9], ip[12], ip[13], ip[14], ip[15]);
        if ((ip[9] == 17 || ip[9] == 6) && header >= 20 && size >= kHeaderSize + header + 4) {
            const uint8_t* l4 = ip + header;
            n += std::snprintf(text + n, sizeof(text) - n, ":%u > %u.%u.%u.%u:%u", l4[0] << 8 | l4[1], ip[16], ip[17], ip[18],
                               ip[19], l4[2] << 8 | l4[3]);
        } else {
            n += std::snprintf(text + n, sizeof(text) - n, " > %u.%u.%u.%u", ip[16], ip[17], ip[18], ip[19]);
        }
    }
    return text;
}

}  // namespace xport::pc::nic
