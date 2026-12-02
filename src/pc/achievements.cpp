#include "pc/achievements.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>

#include "pc/log.h"
#include "pc/port.h"
#include "rl_achievements.h"

namespace xport::pc {
namespace {

std::atomic<bool> g_started{false};

// True when every page of [address, address + bytes) is committed and readable. Asked before each read instead of
// catching a fault: the runtime's own exception handlers commit reserved pages and emulate device registers, so a
// fault here would not be harmless.
bool readable(uint32_t address, uint32_t bytes) {
    if (address < 0x10000 || bytes == 0 || address + bytes < address) return false;
    for (uint32_t at = address; at - address < bytes;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(static_cast<uintptr_t>(at)), &info, sizeof(info))) return false;
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                    PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (info.State != MEM_COMMIT || !(info.Protect & kReadable) || (info.Protect & PAGE_GUARD)) return false;
        const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (end > 0xFFFFFFFFu) break;
        at = static_cast<uint32_t>(end);
        if (at == 0) break;
    }
    return true;
}

uint32_t read_game(uint32_t address, uint8_t* buffer, uint32_t bytes, void*) {
    if (!readable(address, bytes)) return 0;  // an address the game doesn't have: the rule is reported broken
    std::memcpy(buffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), bytes);
    return bytes;
}

}  // namespace

void achievements_start(const char* version) {
    if (g_started.exchange(true)) return;
    rl_ach_set_info(XPORT_NAME, version);
    if (!rl_ach_init("xbox", read_game, nullptr)) return;  // not started by RecompLauncher
    log_line("achievements: connected to RecompLauncher");
    if (GetEnvironmentVariableW(XPORT_ENV_W("INPUT_SCRIPT"), nullptr, 0)) achievements_casual("input_script");
}

void achievements_frame() {
    if (g_started) rl_ach_frame();
}

void achievements_file_read(const std::string& xbox_path) {
    if (!g_started || !rl_ach_connected()) return;
    std::string path = xbox_path;
    std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (path.find("\\udata\\") == std::string::npos) return;
    // A save is read in several pieces: one message for each burst of reads.
    static std::atomic<uint64_t> last{0};
    const uint64_t now = GetTickCount64(), before = last.exchange(now);
    if (before && now - before < 10000) return;
    log_line("achievements: a save was read (%s)", xbox_path.c_str());
    rl_ach_save_loaded();
}

void achievements_casual(const char* reason) {
    if (!g_started || !rl_ach_connected()) return;
    log_line("achievements: unlocks are Casual from now on (%s)", reason);
    rl_ach_casual(reason);
}

}  // namespace xport::pc
