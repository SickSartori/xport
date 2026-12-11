#include "pc/mmio.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>

#include "core/byteorder.h"
#include "pc/log.h"
#include "pc/port.h"
#include "pc/xbox_thread.h"

namespace xport::pc {
namespace {

constexpr uint32_t kCarry = 0x001;
constexpr uint32_t kParity = 0x004;
constexpr uint32_t kAdjust = 0x010;
constexpr uint32_t kZero = 0x040;
constexpr uint32_t kSign = 0x080;
constexpr uint32_t kOverflow = 0x800;
constexpr uint32_t kArithmeticFlags = kCarry | kParity | kAdjust | kZero | kSign | kOverflow;

uint32_t mask_of(uint32_t size) { return size == 4 ? 0xFFFFFFFF : (1u << (size * 8)) - 1; }
uint32_t sign_bit(uint32_t size) { return 1u << (size * 8 - 1); }

DWORD* register_slot(CONTEXT* context, uint32_t index) {
    switch (index & 7) {
        case 0: return &context->Eax;
        case 1: return &context->Ecx;
        case 2: return &context->Edx;
        case 3: return &context->Ebx;
        case 4: return &context->Esp;
        case 5: return &context->Ebp;
        case 6: return &context->Esi;
        default: return &context->Edi;
    }
}

uint32_t get_register(CONTEXT* context, uint32_t index, uint32_t size) {
    if (size == 1) {
        const DWORD value = *register_slot(context, index & 3);
        return index & 4 ? (value >> 8) & 0xFF : value & 0xFF;  // ah/ch/dh/bh for 4..7
    }
    return *register_slot(context, index) & mask_of(size);
}

void set_register(CONTEXT* context, uint32_t index, uint32_t size, uint32_t value) {
    if (size == 1) {
        DWORD* slot = register_slot(context, index & 3);
        if (index & 4) {
            *slot = (*slot & ~0xFF00u) | ((value & 0xFF) << 8);
        } else {
            *slot = (*slot & ~0xFFu) | (value & 0xFF);
        }
    } else if (size == 2) {
        DWORD* slot = register_slot(context, index);
        *slot = (*slot & ~0xFFFFu) | (value & 0xFFFF);
    } else {
        *register_slot(context, index) = value;
    }
}

bool even_parity(uint32_t value) {
    value &= 0xFF;
    value ^= value >> 4;
    value ^= value >> 2;
    value ^= value >> 1;
    return (value & 1) == 0;
}

void set_result_flags(CONTEXT* context, uint32_t result, uint32_t size, uint32_t extra) {
    uint32_t flags = context->EFlags & ~kArithmeticFlags;
    result &= mask_of(size);
    if (result == 0) flags |= kZero;
    if (result & sign_bit(size)) flags |= kSign;
    if (even_parity(result)) flags |= kParity;
    context->EFlags = flags | extra;
}

void logic_flags(CONTEXT* context, uint32_t result, uint32_t size) { set_result_flags(context, result, size, 0); }

void compare_flags(CONTEXT* context, uint32_t a, uint32_t b, uint32_t size) {
    const uint32_t mask = mask_of(size);
    a &= mask;
    b &= mask;
    const uint32_t result = (a - b) & mask;
    uint32_t extra = 0;
    if (a < b) extra |= kCarry;
    if ((a ^ b) & (a ^ result) & sign_bit(size)) extra |= kOverflow;
    if ((a ^ b ^ result) & 0x10) extra |= kAdjust;
    set_result_flags(context, result, size, extra);
}

// Length of a ModRM memory operand (ModRM byte, SIB, displacement); 0 for a register operand.
uint32_t modrm_length(const uint8_t* modrm) {
    const uint8_t mod = modrm[0] >> 6;
    const uint8_t rm = modrm[0] & 7;
    if (mod == 3) return 0;
    uint32_t length = 1;
    if (rm == 4) {
        const uint8_t base = modrm[1] & 7;
        ++length;
        if (mod == 0 && base == 5) length += 4;
    } else if (mod == 0 && rm == 5) {
        length += 4;
    }
    if (mod == 1) length += 1;
    if (mod == 2) length += 4;
    return length;
}

uint32_t immediate(const uint8_t* p, uint32_t size) {
    return size == 1 ? p[0] : size == 2 ? load_le16(p) : load_le32(p);
}

}  // namespace

bool emulate_mmio_access(CONTEXT* context, uint32_t address, const MmioDevice& device) {
    const auto* code = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(context->Eip));
    uint32_t prefix = 0;
    uint32_t operand = 4;
    while (code[prefix] == 0x66 || code[prefix] == 0x3E || code[prefix] == 0x2E) {
        if (code[prefix] == 0x66) operand = 2;
        ++prefix;
    }
    const uint8_t* p = code + prefix;
    const uint8_t opcode = p[0];
    const uint8_t reg = (p[1] >> 3) & 7;
    uint32_t length = 0;

    auto rmw = [&](uint32_t size, uint32_t source, bool is_and) {
        const uint32_t result = is_and ? device.read(address, size) & source : device.read(address, size) | source;
        device.write(address, size, result & mask_of(size));
        logic_flags(context, result, size);
    };

    switch (opcode) {
        case 0x8B:  // mov r, m
        case 0x8A: {
            const uint32_t size = opcode == 0x8A ? 1 : operand;
            length = 1 + modrm_length(p + 1);
            set_register(context, reg, size, device.read(address, size));
            break;
        }
        case 0x89:  // mov m, r
        case 0x88: {
            const uint32_t size = opcode == 0x88 ? 1 : operand;
            length = 1 + modrm_length(p + 1);
            device.write(address, size, get_register(context, reg, size));
            break;
        }
        case 0xC7:  // mov m, imm
        case 0xC6: {
            const uint32_t size = opcode == 0xC6 ? 1 : operand;
            const uint32_t operand_length = 1 + modrm_length(p + 1);
            device.write(address, size, immediate(p + operand_length, size));
            length = operand_length + size;
            break;
        }
        case 0xA1:  // mov eax, [moffs]
        case 0xA0:
            set_register(context, 0, opcode == 0xA0 ? 1 : operand, device.read(address, opcode == 0xA0 ? 1 : operand));
            length = 5;
            break;
        case 0xA3:  // mov [moffs], eax
        case 0xA2:
            device.write(address, opcode == 0xA2 ? 1 : operand, get_register(context, 0, opcode == 0xA2 ? 1 : operand));
            length = 5;
            break;
        case 0x0F: {
            const uint8_t second = p[1];
            const uint8_t reg2 = (p[2] >> 3) & 7;
            if (second != 0xB6 && second != 0xB7 && second != 0xBE && second != 0xBF) return false;
            const uint32_t size = (second == 0xB6 || second == 0xBE) ? 1 : 2;
            uint32_t value = device.read(address, size);
            if ((second == 0xBE || second == 0xBF) && (value & sign_bit(size))) value |= ~mask_of(size);
            set_register(context, reg2, operand, value);
            length = 2 + modrm_length(p + 2);
            break;
        }
        case 0x85:  // test m, r
        case 0x84: {
            const uint32_t size = opcode == 0x84 ? 1 : operand;
            logic_flags(context, device.read(address, size) & get_register(context, reg, size), size);
            length = 1 + modrm_length(p + 1);
            break;
        }
        case 0xF7:  // test m, imm
        case 0xF6: {
            if (reg != 0) return false;
            const uint32_t size = opcode == 0xF6 ? 1 : operand;
            const uint32_t operand_length = 1 + modrm_length(p + 1);
            logic_flags(context, device.read(address, size) & immediate(p + operand_length, size), size);
            length = operand_length + size;
            break;
        }
        case 0x3B:  // cmp r, m
        case 0x3A: {
            const uint32_t size = opcode == 0x3A ? 1 : operand;
            compare_flags(context, get_register(context, reg, size), device.read(address, size), size);
            length = 1 + modrm_length(p + 1);
            break;
        }
        case 0x39:  // cmp m, r
        case 0x38: {
            const uint32_t size = opcode == 0x38 ? 1 : operand;
            compare_flags(context, device.read(address, size), get_register(context, reg, size), size);
            length = 1 + modrm_length(p + 1);
            break;
        }
        case 0x0B:  // or r, m
        case 0x23: {  // and r, m
            const uint32_t value = device.read(address, operand);
            const uint32_t result = opcode == 0x0B ? get_register(context, reg, operand) | value
                                                   : get_register(context, reg, operand) & value;
            set_register(context, reg, operand, result);
            logic_flags(context, result, operand);
            length = 1 + modrm_length(p + 1);
            break;
        }
        case 0x09:  // or m, r
        case 0x21:  // and m, r
            rmw(operand, get_register(context, reg, operand), opcode == 0x21);
            length = 1 + modrm_length(p + 1);
            break;
        case 0x81:  // group 1, imm32
        case 0x83:  // group 1, imm8 sign-extended
        case 0x80: {  // group 1, 8-bit
            const uint32_t size = opcode == 0x80 ? 1 : operand;
            const uint32_t operand_length = 1 + modrm_length(p + 1);
            const uint32_t immediate_size = opcode == 0x81 ? size : 1;
            uint32_t value = immediate(p + operand_length, immediate_size);
            if (opcode == 0x83 && (value & 0x80)) value |= 0xFFFFFF00;
            value &= mask_of(size);
            length = operand_length + immediate_size;
            if (reg == 1) {
                rmw(size, value, false);
            } else if (reg == 4) {
                rmw(size, value, true);
            } else if (reg == 7) {
                compare_flags(context, device.read(address, size), value, size);
            } else {
                return false;
            }
            break;
        }
        default:
            return false;
    }
    context->Eip += prefix + length;
    return true;
}

// --- accesses without a fault ---
//
// A fault costs the game's core some 15 microseconds in the kernel, and a game's interrupt routine reads and writes the
// same few registers thousands of times a second. An instruction of five bytes or more that faulted once is replaced
// by a call: from then on it is replayed by the same emulator with no fault. Shorter ones go on faulting.

namespace {

constexpr uint32_t kInstructionBytes = 15;
constexpr uint32_t kCallBytes = 5;

struct Site {
    std::atomic<uint32_t> return_address{0};  // the key, set last: the address after the call
    uint8_t code[kInstructionBytes];          // the instruction the call replaced
    MmioDevice device;
    bool (*owns)(uint32_t address);
};

constexpr uint32_t kSiteSlots = 4096;  // a power of two; half are used at most
Site g_sites[kSiteSlots];
uint32_t g_site_count = 0;
std::mutex g_sites_mutex;  // adding a site and changing the code

Site* find_site(uint32_t return_address, bool or_free_slot = false) {
    for (uint32_t i = (return_address * 2654435761u) >> 20;; i = (i + 1) & (kSiteSlots - 1)) {
        const uint32_t key = g_sites[i].return_address.load(std::memory_order_acquire);
        if (key == return_address) return &g_sites[i];
        if (!key) return or_free_slot ? &g_sites[i] : nullptr;
    }
}

// The address an instruction reaches, for the forms [disp32], [register] and [register+disp]; false for the others
// (a SIB byte), which are left to fault.
bool effective_address(const uint8_t* code, CONTEXT* context, uint32_t* address) {
    while (*code == 0x66 || *code == 0x3E || *code == 0x2E) ++code;
    if (*code >= 0xA0 && *code <= 0xA3) {
        *address = load_le32(code + 1);
        return true;
    }
    const uint8_t* modrm = code + (*code == 0x0F ? 2 : 1);
    const uint8_t mod = modrm[0] >> 6;
    const uint8_t rm = modrm[0] & 7;
    if (mod == 3 || rm == 4) return false;
    if (mod == 0 && rm == 5) {
        *address = load_le32(modrm + 1);
        return true;
    }
    *address = *register_slot(context, rm);
    if (mod == 1) *address += static_cast<uint32_t>(static_cast<int8_t>(modrm[1]));
    if (mod == 2) *address += load_le32(modrm + 1);
    return true;
}

// The same instruction may reach ordinary memory (a pointer that is not always the device's).
uint32_t memory_read(uint32_t address, uint32_t size) {
    uint32_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), size);
    return value;
}
void memory_write(uint32_t address, uint32_t size, uint32_t value) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), &value, size);
}
const MmioDevice kMemory{memory_read, memory_write};

// As pushed by mmio_call: pushad's registers, the flags, the call's return address.
struct SavedRegisters {
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax, eflags, return_address;
};

void __cdecl mmio_replay(SavedRegisters* saved) {
    const Site* site = find_site(saved->return_address);
    CONTEXT context;  // the emulator uses the integer registers, the flags and Eip
    context.Edi = saved->edi;
    context.Esi = saved->esi;
    context.Ebp = saved->ebp;
    context.Esp = saved->esp + 8;  // above the flags and the return address
    context.Ebx = saved->ebx;
    context.Edx = saved->edx;
    context.Ecx = saved->ecx;
    context.Eax = saved->eax;
    context.EFlags = saved->eflags;
    context.Eip = static_cast<DWORD>(reinterpret_cast<uintptr_t>(site->code));
    uint32_t address = 0;
    effective_address(site->code, &context, &address);
    emulate_mmio_access(&context, address, site->owns(address) ? site->device : kMemory);
    saved->edi = context.Edi;
    saved->esi = context.Esi;
    saved->ebp = context.Ebp;
    saved->ebx = context.Ebx;
    saved->edx = context.Edx;
    saved->ecx = context.Ecx;
    saved->eax = context.Eax;
    saved->eflags = context.EFlags;
}

// What a patched instruction calls. Like a fault, it leaves every register, the flags and the floating-point state
// as the instruction would.
__declspec(naked) void mmio_call() {
    __asm {
        pushfd
        pushad
        cld
        mov ebp, esp
        sub esp, 512
        and esp, 0xFFFFFFF0
        fxsave [esp]
        push ebp
        call mmio_replay
        add esp, 4
        fxrstor [esp]
        mov esp, ebp
        popad
        popfd
        ret
    }
}

uint32_t call_displacement(uint32_t eip) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&mmio_call)) - (eip + kCallBytes);
}

// g_sites_mutex held: the site of the call at `eip`, if the instruction there was replaced.
const Site* patched_site_locked(uint32_t eip) {
    const auto* code = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(eip));
    if (code[0] != 0xE8 || load_le32(code + 1) != call_displacement(eip)) return nullptr;
    return find_site(eip + kCallBytes);
}

void patch_access(uint32_t eip, const uint8_t* original, uint32_t length, const MmioDevice& device,
                  bool (*owns)(uint32_t address)) {
    auto* code = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(eip));
    // Game code only: the runtime's own code is not changed.
    HMODULE runtime = nullptr, faulting = nullptr;
    const DWORD by_address = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    GetModuleHandleExW(by_address, reinterpret_cast<LPCWSTR>(&mmio_call), &runtime);
    GetModuleHandleExW(by_address, reinterpret_cast<LPCWSTR>(code), &faulting);
    if (faulting == runtime) return;
    std::lock_guard<std::mutex> lock(g_sites_mutex);
    if (g_site_count == kSiteSlots / 2 || std::memcmp(code, original, length) != 0) return;  // full, or changed meanwhile
    DWORD old_protection = 0;
    if (!VirtualProtect(code, length, PAGE_EXECUTE_READWRITE, &old_protection)) return;
    Site* site = find_site(eip + kCallBytes, true);
    std::memcpy(site->code, original, kInstructionBytes);
    site->device = device;
    site->owns = owns;
    if (!site->return_address.exchange(eip + kCallBytes, std::memory_order_release)) ++g_site_count;
    uint8_t call[kInstructionBytes];
    std::memset(call, 0x90, sizeof(call));
    call[0] = 0xE8;
    store_le32(call + 1, call_displacement(eip));
    // No other game thread runs the instruction while it changes; one that stopped at it runs the call.
    const std::function<void()> change = [&] { std::memcpy(code, call, length); };
    with_other_game_threads_stopped(change);
    FlushInstructionCache(GetCurrentProcess(), code, length);
}

}  // namespace

bool emulate_mmio_access(CONTEXT* context, uint32_t address, const MmioDevice& device, bool (*owns)(uint32_t address)) {
    static const bool keep_faults = std::getenv(XPORT_ENV("MMIO_FAULTS")) != nullptr;
    const uint32_t eip = context->Eip;
    // An instruction that may continue on the next page is emulated where it is and never replaced.
    if (keep_faults || (eip & 0xFFF) > 0x1000 - kInstructionBytes) return emulate_mmio_access(context, address, device);
    // From a copy: another thread that faulted at the same instruction may replace it meanwhile, or have done so.
    uint8_t original[kInstructionBytes];
    bool replaced;
    {
        std::lock_guard<std::mutex> lock(g_sites_mutex);
        const Site* site = patched_site_locked(eip);
        replaced = site != nullptr;
        std::memcpy(original, site ? site->code : reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(eip)),
                    kInstructionBytes);
    }
    uint32_t expected = 0;
    const bool replaceable = !replaced && effective_address(original, context, &expected) && expected == address;
    const DWORD copy = static_cast<DWORD>(reinterpret_cast<uintptr_t>(original));
    context->Eip = copy;
    const bool emulated = emulate_mmio_access(context, address, device);
    const uint32_t length = context->Eip - copy;
    context->Eip = eip + (emulated ? length : 0);
    if (emulated && replaceable && length >= kCallBytes) patch_access(eip, original, length, device, owns);
    return emulated;
}

}  // namespace xport::pc
