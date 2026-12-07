// The network controller's frames and descriptors (nic_frames.h), on arrays and with the values the game's driver was
// seen to use (MC3_TRACE_NIC log of 7 December 2026: MAC 0A8 = 22F25000, 0AC = 6C8B; 11 TX and 8 RX descriptors).

#include <cstring>
#include <vector>

#include "pc/nic_frames.h"
#include "test.h"

using namespace xport::pc::nic;

namespace {

// "Physical memory" for the tests: an address is an offset into this block.
std::vector<uint8_t> g_memory(0x10000);
uint8_t* translate(void*, uint32_t physical, size_t length) {
    return physical < g_memory.size() && length <= g_memory.size() - physical ? g_memory.data() + physical : nullptr;
}

std::vector<uint8_t> make_frame(const uint8_t destination[6], const uint8_t source[6], size_t size, uint8_t fill = 0x5A) {
    std::vector<uint8_t> frame(size, fill);
    std::memcpy(frame.data(), destination, 6);
    std::memcpy(frame.data() + 6, source, 6);
    frame[12] = 0x08, frame[13] = 0x00;
    return frame;
}

const uint8_t kOwn[6] = {0x00, 0x50, 0xF2, 0x22, 0x8B, 0x6C};
const uint8_t kOther[6] = {0x00, 0x50, 0xF2, 0x11, 0x22, 0x33};
const uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

void test_mac_from_registers() {
    uint8_t mac[6];
    mac_from_registers(0x22F25000, 0x00006C8B, mac);
    CHECK(std::memcmp(mac, kOwn, 6) == 0);
    mac_from_registers(0, 0, mac);
    CHECK(mac_is_zero(mac));
}

void test_accepts() {
    CHECK(accepts(make_frame(kOwn, kOther, 60).data(), 60, kOwn));
    CHECK(accepts(make_frame(kBroadcast, kOther, 60).data(), 60, kOwn));
    CHECK(!accepts(make_frame(kOther, kBroadcast, 60).data(), 60, kOwn));          // for someone else
    CHECK(!accepts(make_frame(kBroadcast, kOwn, 60).data(), 60, kOwn));            // our own broadcast coming back
    CHECK(!accepts(make_frame(kOwn, kOwn, 60).data(), 60, kOwn));
    const uint8_t multicast[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    CHECK(!accepts(make_frame(multicast, kOther, 60).data(), 60, kOwn));           // the driver passes none either
    const uint8_t zero[6] = {};
    CHECK(!accepts(make_frame(kBroadcast, kOther, 60).data(), 60, zero));          // the driver has not set its address yet
    CHECK(!accepts(make_frame(kOwn, kOther, 60).data(), 13, kOwn));                // shorter than a header
    CHECK(accepts(make_frame(kOwn, kOther, 1518).data(), 1518, kOwn));
    std::vector<uint8_t> long_frame = make_frame(kOwn, kOther, 1519);
    CHECK(!accepts(long_frame.data(), long_frame.size(), kOwn));                   // not a frame's size
}

void test_parse_endpoint() {
    uint32_t address = 0;
    uint16_t port = 0;
    CHECK(parse_endpoint("127.0.0.1:34523", address, port) && address == 0x7F000001 && port == 34523);
    CHECK(parse_endpoint("192.168.1.20:9368", address, port) && address == 0xC0A80114 && port == 9368);
    CHECK(parse_endpoint("255.255.255.255:65535", address, port) && address == 0xFFFFFFFF && port == 65535);
    CHECK(!parse_endpoint("", address, port));
    CHECK(!parse_endpoint("127.0.0.1", address, port));          // no port
    CHECK(!parse_endpoint("127.0.0.1:0", address, port));
    CHECK(!parse_endpoint("127.0.0.1:65536", address, port));
    CHECK(!parse_endpoint("256.0.0.1:80", address, port));
    CHECK(!parse_endpoint("localhost:34523", address, port));    // addresses only, no names
    CHECK(!parse_endpoint("127.0.0.1:80 ", address, port));      // nothing after the port
    CHECK(!parse_endpoint("127.0.0.1:80x", address, port));
    CHECK(!parse_endpoint("1.2.3:80", address, port));
}

void test_tx_single_piece() {
    Descriptor ring[11] = {};
    uint32_t head = 0;
    const std::vector<uint8_t> frame = make_frame(kBroadcast, kOwn, 74);
    std::memcpy(g_memory.data() + 0x2000, frame.data(), frame.size());
    ring[0] = {0x2000, (74 - 1) | 0x80010000};  // what the driver writes: length - 1, last piece, the controller's
    uint8_t out[kMaxFrame];
    size_t size = 0;
    CHECK(take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size));
    CHECK(size == 74 && std::memcmp(out, frame.data(), 74) == 0);
    CHECK(head == 1 && !(ring[0].flags & kOwnedByNic) && (ring[0].flags & kLengthMask) == 73);  // given back
    CHECK(!take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size));          // nothing else queued
    CHECK(head == 1);
}

void test_tx_across_a_page() {
    Descriptor ring[11] = {};
    uint32_t head = 0;
    std::vector<uint8_t> frame(100);
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<uint8_t>(i);
    std::memcpy(g_memory.data() + 0x3FC0, frame.data(), 64);       // the first 64 bytes at the end of one page
    std::memcpy(g_memory.data() + 0x5000, frame.data() + 64, 36);  // the rest at the start of another
    ring[0] = {0x3FC0, (64 - 1) | 0x80000000};
    ring[1] = {0x5000, (36 - 1) | 0x80010000};
    uint8_t out[kMaxFrame];
    size_t size = 0;
    CHECK(take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size));
    CHECK(size == 100 && std::memcmp(out, frame.data(), 100) == 0);
    CHECK(head == 2 && !(ring[0].flags & kOwnedByNic) && !(ring[1].flags & kOwnedByNic));
}

void test_tx_incomplete_and_wrap() {
    Descriptor ring[11] = {};
    uint32_t head = 10;  // the last descriptor: a frame in two pieces wraps to the first
    std::memset(g_memory.data() + 0x6000, 0x11, 40);
    std::memset(g_memory.data() + 0x7000, 0x22, 20);
    ring[10] = {0x6000, (40 - 1) | 0x80000000};
    uint8_t out[kMaxFrame];
    size_t size = 0;
    CHECK(!take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size));  // the last piece is not there yet
    CHECK(head == 10 && (ring[10].flags & kOwnedByNic));                                // and nothing was taken
    ring[0] = {0x7000, (20 - 1) | 0x80010000};
    CHECK(take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size));
    CHECK(size == 60 && out[0] == 0x11 && out[39] == 0x11 && out[40] == 0x22 && out[59] == 0x22);
    CHECK(head == 1);
}

void test_tx_refused_frames() {
    Descriptor ring[11] = {};
    uint32_t head = 0;
    uint8_t out[64];
    size_t size = 99;
    ring[0] = {0x2000, (200 - 1) | 0x80010000};  // longer than the room given: consumed, reported empty
    CHECK(take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size) && size == 0 && head == 1);
    ring[1] = {0xFFFFFF00, (60 - 1) | 0x80010000};  // outside memory
    CHECK(take_tx_frame(ring, 11, head, translate, nullptr, out, sizeof(out), size) && size == 0 && head == 2);
    CHECK(!take_tx_frame(ring, 0, head, translate, nullptr, out, sizeof(out), size));
}

void test_rx() {
    Descriptor ring[8];
    for (int i = 0; i < 8; ++i) ring[i] = {static_cast<uint32_t>(0x8000 + i * 0x800), 0x800007FD};  // free, as the driver leaves them
    uint32_t head = 0;
    const std::vector<uint8_t> frame = make_frame(kOwn, kOther, 90, 0x77);
    CHECK(put_rx_frame(ring, 8, head, translate, nullptr, frame.data(), frame.size()));
    CHECK(head == 1);
    CHECK(ring[0].flags == (0x10000u | 90));                                 // the driver's test: complete, no error
    CHECK((ring[0].flags & 0x60040000) != 0x60040000 && (ring[0].flags & 0x40000000) == 0);
    CHECK(std::memcmp(g_memory.data() + 0x8000, frame.data(), 90) == 0);
    CHECK((ring[1].flags & kOwnedByNic) != 0 && ring[1].address == 0x8800);  // the next is untouched
    // The driver has not given the first one back: a ring of 8 wraps to it and finds it still taken.
    for (int i = 1; i < 8; ++i) CHECK(put_rx_frame(ring, 8, head, translate, nullptr, frame.data(), frame.size()));
    CHECK(head == 0);
    CHECK(!put_rx_frame(ring, 8, head, translate, nullptr, frame.data(), frame.size()));
    ring[0].flags = 0x800007FD;
    CHECK(put_rx_frame(ring, 8, head, translate, nullptr, frame.data(), frame.size()) && head == 1);
    // A frame the buffer cannot hold (2046 bytes) is refused, and nothing moves.
    ring[1].flags = 0x800007FD;
    std::vector<uint8_t> big(2100, 1);
    CHECK(!put_rx_frame(ring, 8, head, translate, nullptr, big.data(), big.size()) && head == 1);
}

void test_describe() {
    // A DHCP request as the network stack sends it at start: broadcast, IPv4, UDP 68 -> 67.
    std::vector<uint8_t> frame = make_frame(kBroadcast, kOwn, 342, 0);
    uint8_t* ip = frame.data() + 14;
    ip[0] = 0x45, ip[9] = 17;
    ip[12] = 0, ip[13] = 0, ip[14] = 0, ip[15] = 0;
    ip[16] = 255, ip[17] = 255, ip[18] = 255, ip[19] = 255;
    ip[20] = 0, ip[21] = 68, ip[22] = 0, ip[23] = 67;
    const std::string text = describe(frame.data(), frame.size());
    CHECK(text == "342 bytes 00:50:F2:22:8B:6C > FF:FF:FF:FF:FF:FF IPv4 0800 proto 17 0.0.0.0:68 > 255.255.255.255:67");
    CHECK(describe(frame.data(), 5) == "short frame");
}

void test_host_windows() {
    static HostWindows windows;  // 8 KB: not on the stack
    uint32_t host = 0;
    const uint32_t a = windows.encode(0x16F64DAE);
    CHECK(a != 0 && (a & HostWindows::kTag));
    CHECK(windows.decode(a, host) && host == 0x16F64DAE);
    // The same 1 MB window keeps its number; the offset is the address's.
    const uint32_t b = windows.encode(0x16F00010);
    CHECK((a & ~HostWindows::kOffsetMask) == (b & ~HostWindows::kOffsetMask));
    CHECK(windows.decode(b, host) && host == 0x16F00010);
    // Another window, and an address that itself has bit 31 (the process is large-address-aware): no mix-up.
    const uint32_t c = windows.encode(0xA1234567);
    CHECK((c & ~HostWindows::kOffsetMask) != (a & ~HostWindows::kOffsetMask));
    CHECK(windows.decode(c, host) && host == 0xA1234567);
    CHECK(windows.decode(a, host) && host == 0x16F64DAE);
    // A frame that crosses the window's end is still the next addresses of the host's memory.
    const uint32_t d = windows.encode(0x16FFFFF0);
    CHECK(windows.decode(d, host) && host == 0x16FFFFF0 && host + 0x20 == 0x17000010);
    // What was not handed out is no cookie: a physical address, a cookie of a window never met.
    CHECK(!windows.decode(0x01234567, host));
    CHECK(!windows.decode(HostWindows::kTag | (2000u << HostWindows::kOffsetBits), host));
    // All the windows taken: a new one gets nothing, the old ones still work.
    for (uint32_t i = 0; i < HostWindows::kSlots + 2; ++i) windows.encode(i << HostWindows::kOffsetBits);
    CHECK(windows.encode(0xFFF00000) == 0);
    CHECK(windows.decode(a, host) && host == 0x16F64DAE);
}

void test_local_address() {
    CHECK(is_local_address(0x7F000001));  // 127.0.0.1
    CHECK(is_local_address(0x0A000001));  // 10.0.0.1
    CHECK(is_local_address(0xC0A80114));  // 192.168.1.20
    CHECK(is_local_address(0xAC100001) && is_local_address(0xAC1FFFFF));  // 172.16.0.0 to 172.31.255.255
    CHECK(!is_local_address(0xAC200000) && !is_local_address(0xAC0FFFFF));
    CHECK(is_local_address(0xA9FE0001));  // 169.254.0.1
    CHECK(!is_local_address(0x08080808) && !is_local_address(0xC0A70001) && !is_local_address(0x0B000001));
}

}  // namespace

int main() {
    test_mac_from_registers();
    test_accepts();
    test_parse_endpoint();
    test_tx_single_piece();
    test_tx_across_a_page();
    test_tx_incomplete_and_wrap();
    test_tx_refused_frames();
    test_rx();
    test_describe();
    test_host_windows();
    test_local_address();
    return test_result();
}
