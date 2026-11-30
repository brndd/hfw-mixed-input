#include "patches.hpp"
#include "scanner.hpp"
#include "logger.hpp"
#include "config.hpp"
#include "steam_input.hpp"
#include "camera_hook.hpp"
#include <safetyhook.hpp>
#include <algorithm>
#include <array>
#include <string_view>
#include <cstring>

namespace mod::patches {

bool write_nop(uint8_t* target, size_t size) {
    if (!target || size == 0) return false;
    ScopedMemoryProtect protect(target, size);
    if (!protect.is_valid()) return false;
    std::memset(target, 0x90, size);
    return true;
}

bool write_bytes(uint8_t* target, std::span<const uint8_t> data) {
    if (!target || data.empty()) return false;
    ScopedMemoryProtect protect(target, data.size());
    if (!protect.is_valid()) return false;
    std::memcpy(target, data.data(), data.size());
    return true;
}

// ---------------------------------------------------------------------------
// VirtualPad Dual-Device Poll & Merge Hook (0x1401C6E50)
// ---------------------------------------------------------------------------
using PollDevicePadFn = void (*)(void* this_ptr, uint32_t player_idx, uint8_t* out_pad);

static PollDevicePadFn fn_poll_gamepad_pad = nullptr;
static PollDevicePadFn fn_poll_kbm_pad = nullptr;
static void** g_pp_nx_input_impl = nullptr;

static safetyhook::InlineHook g_hook_poll_virtual_pad;
static safetyhook::InlineHook g_hook_switch_to_kbm;
static safetyhook::InlineHook g_hook_mouse_wheel_btns;

static bool hook_poll_virtual_pad(
    void* this_ptr,
    uint32_t player_idx,
    void* arg3,
    uint8_t* out_pad,
    uint64_t* out_timestamp,
    uint8_t arg6)
{
    if (g_pp_nx_input_impl && *g_pp_nx_input_impl) {
        camera::g_pNxInputImpl = *g_pp_nx_input_impl;
    }

    // In KBM prompt mode, keep ActiveDevice (+0x698) locked to 1 (KBM) from frame 1 so UI prompts,
    // world/door interactions, and camera sensitivity scaling never flip to Gamepad mode.
    if (player_idx == 0 &&
        config::g_config.prompts == config::PromptMode::Kbm &&
        camera::g_pNxInputImpl != nullptr) {
        auto* nx_base = static_cast<uint8_t*>(camera::g_pNxInputImpl);
        if (*reinterpret_cast<uint32_t*>(nx_base + 0x698) != 1u) {
            *reinterpret_cast<uint32_t*>(nx_base + 0x698) = 1u;
            nx_base[0x6A0] = 1u;
        }
    }

    bool ok = g_hook_poll_virtual_pad.call<bool>(this_ptr, player_idx, arg3, out_pad, out_timestamp, arg6);
    if (!ok || player_idx != 0 || !out_pad || !fn_poll_gamepad_pad || !fn_poll_kbm_pad) {
        return ok;
    }

    alignas(16) uint8_t pad_gp[0x1E0] = {};
    alignas(16) uint8_t pad_kbm[0x1E0] = {};

    fn_poll_gamepad_pad(this_ptr, 0, pad_gp);
    fn_poll_kbm_pad(this_ptr, 0, pad_kbm);

    uint32_t status = *reinterpret_cast<const uint32_t*>(out_pad + 0x1B4);
    std::memcpy(out_pad, pad_gp, 0x1E0);
    *reinterpret_cast<uint32_t*>(out_pad + 0x1B4) = status ? status : 1u;

    // 1. Sum & clamp Left Stick (+0x00, +0x04) and Right Stick (+0x10, +0x14)
    for (size_t off : {0x00u, 0x04u, 0x10u, 0x14u}) {
        float gp_val  = *reinterpret_cast<const float*>(pad_gp + off);
        float kbm_val = *reinterpret_cast<const float*>(pad_kbm + off);
        *reinterpret_cast<float*>(out_pad + off) = std::clamp(gp_val + kbm_val, -1.0f, 1.0f);
    }

    // 2. Merge all 256 button / trigger pressure slots (+0x20 .. +0x11F) via max()
    //    Prevents unpressed KBM bindings from zeroing held XInput buttons/triggers and vice versa.
    for (size_t i = 0x20; i < 0x120; ++i) {
        if (pad_kbm[i] > out_pad[i]) {
            out_pad[i] = pad_kbm[i];
        }
    }

    // 3. Preserve raw Mouse Look Delta (+0x1D0..+0x1DF) and Normalized Mouse Cursor (+0x1C0..+0x1CF)
    std::memcpy(out_pad + 0x1C0, pad_kbm + 0x1C0, 0x20);

    // 4. Keep bIsKeyboardMouseFrame (+0x1B8) steady matching configured prompt mode (or menu cursor).
    //    Keeping +0x1B8 == 1 in KBM mode ensures SampleInputLookState always uses the zero-latency
    //    live mouse delta path (+0x118B57E) and always applies aimed zoom/FOV mouse sensitivity (+0x118BC04).
    bool use_kbm_tag = (config::g_config.prompts == config::PromptMode::Kbm) || steam::is_in_menu();
    out_pad[0x1B8] = use_kbm_tag ? 1u : 0u;

    return true;
}

// Used when prompts = gamepad: allow KBM device switch only inside UI Menus so mouse cursor works
static void hook_switch_to_kbm(void* nx_input_impl) {
    camera::g_pNxInputImpl = nx_input_impl;
    if (steam::is_in_menu()) {
        g_hook_switch_to_kbm.call<void>(nx_input_impl);
    }
}

static void hook_mouse_wheel_btns(void* nx_input_impl) {
    camera::g_pNxInputImpl = nx_input_impl;
    if (!steam::is_in_menu() && nx_input_impl) {
        auto* lock_mode = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(nx_input_impl) + 0x69C);
        uint32_t saved = *lock_mode;
        *lock_mode = 2; // Suppresses all 4 inlined device-switches & rumble-zeroing while still firing wheel buttons
        g_hook_mouse_wheel_btns.call<void>(nx_input_impl);
        *lock_mode = saved;
        return;
    }
    g_hook_mouse_wheel_btns.call<void>(nx_input_impl);
}

// ---------------------------------------------------------------------------
// Static Binary Patches
// ---------------------------------------------------------------------------
struct PatchDef {
    std::string_view name;
    std::string_view pattern;
    size_t patch_offset;
    std::span<const uint8_t> patch_bytes;
};

static constexpr uint8_t BYTE_ZERO[] = { 0x00 };
static constexpr uint8_t NOP2[] = { 0x90, 0x90 };
static constexpr uint8_t NOP3[] = { 0x90, 0x90, 0x90 };
static constexpr uint8_t NOP5[] = { 0x90, 0x90, 0x90, 0x90, 0x90 };
static constexpr uint8_t NOP6[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
static constexpr uint8_t NOP7[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
static constexpr uint8_t NOP10[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
static constexpr uint8_t NOP13[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
// xor eax, eax ; nop * 4 (replaces 'mov eax, [rbx+0x69C]' in ProcessKeyboardInput modifier check)
static constexpr uint8_t XOR_EAX_NOP4[] = { 0x31, 0xC0, 0x90, 0x90, 0x90, 0x90 };

static const std::array<PatchDef, 15> G_PATCHES = {{
    // 1. Combine Gamepad Stick Look and Mouse Look in CalculateLookRotation (0x141193830)
    {
        .name = "Camera Look Combine Gamepad + Mouse",
        .pattern = "80 BD ?? ?? 00 00 00 48 8D 44 24 ?? C5 F8 57 C0 74 ?? C4 E3 79 21 44 24",
        .patch_offset = 16,
        .patch_bytes = LOOK_ROTATION_COMBINE_PATCH
    },
    // 2. Analog Sampler: Unblock Gamepad Axes (0x14008C110)
    {
        .name = "Analog: Unblock Gamepad Axes",
        .pattern = "83 BC 8F 9C 06 00 00 01 0F 84 79 01 00 00 83 BC 8F 94 06 00 00 FF",
        .patch_offset = 8,
        .patch_bytes = NOP6
    },
    // 3. Analog Sampler: Unblock Mouse Look Axes (0x14008C110)
    {
        .name = "Analog: Unblock Mouse Look Axes",
        .pattern = "83 BC 8F 9C 06 00 00 02 0F 84 18 01 00 00 8D 83 0C FE FF FF",
        .patch_offset = 8,
        .patch_bytes = NOP6
    },
    // 4. Analog Sampler: Unblock Gamepad Buttons (0x14008C110)
    {
        .name = "Analog: Unblock Gamepad Buttons",
        .pattern = "83 BC 8F 9C 06 00 00 01 0F 84 CA 00 00 00 83 BC 8F 94 06 00 00 FF",
        .patch_offset = 8,
        .patch_bytes = NOP6
    },
    // 5. Analog Sampler: Unblock Mouse Buttons (0x14008C110)
    {
        .name = "Analog: Unblock Mouse Buttons",
        .pattern = "83 BC 8F 9C 06 00 00 02 74 6A 8D 83 D4 FE FF FF",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 6. Analog Sampler: Unblock Keyboard Keys (0x14008C110)
    {
        .name = "Analog: Unblock Keyboard Keys",
        .pattern = "83 BC 8F 9C 06 00 00 02 74 3A 8B 8C 9F F8 00 00 00",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 7. Digital Sampler: Unblock Gamepad Sticks Threshold (0x14008BF00)
    {
        .name = "Digital: Unblock Gamepad Sticks",
        .pattern = "83 BC 8F 9C 06 00 00 01 74 2E 44 8B C6 8B D3",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 8. Digital Sampler: Unblock Mouse Axes Threshold (0x14008BF00)
    {
        .name = "Digital: Unblock Mouse Axes",
        .pattern = "83 BC 8F 9C 06 00 00 02 74 C3 8D 83 0C FE FF FF",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 9. Digital Sampler: Unblock Gamepad Buttons (0x14008BF00)
    {
        .name = "Digital: Unblock Gamepad Buttons",
        .pattern = "83 BC 8F 9C 06 00 00 01 74 48 83 BC 8F 94 06 00 00 FF",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 10. Digital Sampler: Unblock Mouse Buttons (0x14008BF00)
    {
        .name = "Digital: Unblock Mouse Buttons",
        .pattern = "83 BC 8F 9C 06 00 00 02 74 D0 8D 83 D4 FE FF FF",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 11. Digital Sampler: Unblock Keyboard Keys (0x14008BF00)
    {
        .name = "Digital: Unblock Keyboard Keys",
        .pattern = "83 BC 8F 9C 06 00 00 02 74 9D 8B 84 9F F8 00 00 00",
        .patch_offset = 8,
        .patch_bytes = NOP2
    },
    // 12. Gamepad Axis Threshold Helper: Unblock 0x69C Lock Check (0x140086890)
    {
        .name = "Threshold: Unblock Gamepad Axis Helper",
        .pattern = "81 FB 60 02 00 00 0F 8D F5 00 00 00 48 8D 14 BF 83 BC 96 9C 06 00 00 01 0F 84 E3 00 00 00",
        .patch_offset = 24,
        .patch_bytes = NOP6
    },
    // 13. Keyboard Input Handler: Unblock Ctrl/Shift/Alt Modifiers (0x14008ACE9)
    {
        .name = "Keyboard: Unblock Modifier Keys",
        .pattern = "8B 83 9C 06 00 00 83 F8 02 74 17 F6 83 A0 01 00 00 04",
        .patch_offset = 0,
        .patch_bytes = XOR_EAX_NOP4
    },
    // 14. NxActionManager: Set GamepadActive cursor_mode to neutral (0) so menu cursor is never hidden (0x140080D83)
    {
        .name = "Context: Keep Menu Cursor Visible With GamepadActive",
        .pattern = "48 3B CF C7 45 48 02 00 00 00 C5 FC 11 45 C0",
        .patch_offset = 6,
        .patch_bytes = BYTE_ZERO
    },
    // 15. VirtualPad: Keep Controller Rumble Active Regardless of Prompt Mode (0x1401C774F)
    {
        .name = "Vibration: Unblock XInput Rumble",
        .pattern = "80 3D ?? ?? ?? ?? 00 8B DA 41 0F B6 F9 41 0F B6 F0 74 7E",
        .patch_offset = 17,
        .patch_bytes = NOP2
    }
}};

bool apply_all_patches() {
    HMODULE main_module = GetModuleHandleA(nullptr);
    if (!main_module) {
        logger::error("Failed to get main executable module handle!");
        return false;
    }

    auto text_region = scanner::get_module_section(main_module, ".text");
    if (!text_region) {
        text_region = scanner::get_module_section(main_module, "");
    }
    if (!text_region) {
        logger::error("Failed to locate executable section for patching!");
        return false;
    }

    size_t success_count = 0;
    for (size_t i = 0; i < G_PATCHES.size(); ++i) {
        const auto& p = G_PATCHES[i];
        uint8_t* match = scanner::scan(*text_region, p.pattern);
        if (!match) {
            logger::error("Patch [{}/{}] FAILED to find signature: '{}'", i + 1, G_PATCHES.size(), p.name);
            continue;
        }

        uint8_t* patch_addr = match + p.patch_offset;
        if (write_bytes(patch_addr, p.patch_bytes)) {
            success_count++;
            logger::debug("Applied patch [{}/{}]: '{}' at {:p}", i + 1, G_PATCHES.size(), p.name, static_cast<void*>(patch_addr));
        } else {
            logger::error("Patch [{}/{}] FAILED writing memory for '{}'", i + 1, G_PATCHES.size(), p.name);
        }
    }

    // Install VirtualPad Dual-Device Poll & Merge Hook (0x1401C6E50)
    const char* sig_vpad_poll = "48 89 5C 24 08 57 48 83 EC 20 48 83 3D ?? ?? ?? ?? 00 49 8B F9 8B DA 0F 84 9B 00 00 00";
    const char* sig_vpad_gp   = "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 81 EC 80 00 00 00 33 FF C5 F8 29 74 24 70 49 8B F0";
    const char* sig_vpad_kbm  = "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 57 48 83 EC 60 C5 F8 29 70 E8 48 8D 3D ?? ?? ?? ?? C5 FA 10 35";

    uint8_t* addr_vpad_poll = scanner::scan(*text_region, sig_vpad_poll);
    uint8_t* addr_vpad_gp   = scanner::scan(*text_region, sig_vpad_gp);
    uint8_t* addr_vpad_kbm  = scanner::scan(*text_region, sig_vpad_kbm);

    if (!addr_vpad_poll || !addr_vpad_gp || !addr_vpad_kbm) {
        logger::error("Failed to locate VirtualPad polling functions! (poll={:p}, gp={:p}, kbm={:p})",
                      static_cast<void*>(addr_vpad_poll), static_cast<void*>(addr_vpad_gp), static_cast<void*>(addr_vpad_kbm));
        return false;
    }

    fn_poll_gamepad_pad = reinterpret_cast<PollDevicePadFn>(addr_vpad_gp);
    fn_poll_kbm_pad     = reinterpret_cast<PollDevicePadFn>(addr_vpad_kbm);

    // Resolve RIP-relative global &g_pNxInputImpl from 'mov rcx, [rip+disp32]' at addr_vpad_poll + 0x1D
    if (addr_vpad_poll[0x1D] == 0x48 && addr_vpad_poll[0x1E] == 0x8B && addr_vpad_poll[0x1F] == 0x0D) {
        int32_t disp = *reinterpret_cast<const int32_t*>(addr_vpad_poll + 0x20);
        g_pp_nx_input_impl = reinterpret_cast<void**>(addr_vpad_poll + 0x24 + disp);
        logger::debug("Resolved &g_pNxInputImpl global at {:p}", static_cast<void*>(g_pp_nx_input_impl));
    }

    auto res_vpad = safetyhook::InlineHook::create(addr_vpad_poll, hook_poll_virtual_pad);
    if (!res_vpad) {
        logger::error("Failed to hook VirtualPadDevice::PollState via SafetyHook!");
        return false;
    }
    g_hook_poll_virtual_pad = std::move(*res_vpad);
    logger::info("Installed VirtualPad Dual-Device Merge Hook at {:p} (Gamepad={:p}, KBM={:p})",
                 static_cast<void*>(addr_vpad_poll), static_cast<void*>(addr_vpad_gp), static_cast<void*>(addr_vpad_kbm));

    // Stabilize ActiveDevice (+0x698) to prevent 60Hz device/prompt/sensitivity thrashing
    if (config::g_config.prompts == config::PromptMode::Kbm) {
        // Prevent InitPlayerDevices (0x14008B380) from initializing ActiveDevice[0] to 2 (Gamepad) at boot
        const char* sig_boot_dev = "40 0A C7 41 8B CF 0F 95 C1 FF C1 89 0B FF C6 44 89 7B 04";
        if (uint8_t* addr_boot_dev = scanner::scan(*text_region, sig_boot_dev)) {
            write_bytes(addr_boot_dev + 6, NOP3);
            logger::debug("Patched InitPlayerDevices: ActiveDevice[0] defaults to 1 (KBM) at boot.");
        }

        const char* sig_gp_switch = "C6 83 68 05 00 00 00 83 7C BB 0C 01 74 14 83 7C BB 08 02 74 0D C7 44 BB 08 02 00 00 00 C6 44 BB 10 01";
        uint8_t* addr_gp_switch = scanner::scan(*text_region, sig_gp_switch);
        if (addr_gp_switch) {
            write_bytes(addr_gp_switch, NOP7);
            write_bytes(addr_gp_switch + 21, NOP13);
            logger::info("Stabilized ActiveDevice in KBM prompt mode (XInput device-switch thrashing suppressed).");
        } else {
            logger::warn("Failed to find PollGamepads device-switch signature!");
        }
    } else {
        // PromptMode::Gamepad: keep ActiveDevice = 2 during gameplay while allowing mouse cursor in Menus
        const char* sig_cursor_direct = "FF 90 D0 01 00 00 84 C0 75 22 C7 86 98 06 00 00 01 00 00 00";
        if (uint8_t* addr_direct = scanner::scan(*text_region, sig_cursor_direct)) {
            write_bytes(addr_direct + 10, NOP10);
        }

        const char* sig_switch_kbm = "48 83 EC 38 83 B9 9C 06 00 00 02 74 46 83 B9 98 06 00 00 01 74 3D";
        if (uint8_t* addr_sw = scanner::scan(*text_region, sig_switch_kbm)) {
            if (auto res = safetyhook::InlineHook::create(addr_sw, hook_switch_to_kbm)) {
                g_hook_switch_to_kbm = std::move(*res);
            }
        }

        const char* sig_wheel = "48 89 5C 24 08 57 48 83 EC 40 C7 81 D4 04 00 00 01 00 00 00 48 8D B9 9C 06 00 00";
        if (uint8_t* addr_wh = scanner::scan(*text_region, sig_wheel)) {
            if (auto res = safetyhook::InlineHook::create(addr_wh, hook_mouse_wheel_btns)) {
                g_hook_mouse_wheel_btns = std::move(*res);
            }
        }
        logger::info("Stabilized ActiveDevice in Gamepad prompt mode (KBM gameplay device-switch thrashing suppressed; menu cursor preserved).");
    }

    if (success_count == G_PATCHES.size()) {
        logger::info("Successfully applied all {} mixed-input binary patches.", G_PATCHES.size());
        return true;
    } else {
        logger::error("Patching incomplete: only {} / {} patches succeeded.", success_count, G_PATCHES.size());
        return false;
    }
}

bool apply_mouse_smoothing_patch() {
    HMODULE main_module = GetModuleHandleA(nullptr);
    if (!main_module) return false;

    auto text_region = scanner::get_module_section(main_module, ".text");
    if (!text_region) {
        text_region = scanner::get_module_section(main_module, "");
    }
    if (!text_region) return false;

    bool success = true;
    static constexpr uint8_t JMP_OPCODE[] = { 0xEB };

    const char* sig_ctor = "66 C7 83 68 05 00 00 01 01 40 88 BB 74 05 00 00";
    uint8_t* match_ctor = scanner::scan(*text_region, sig_ctor);
    if (match_ctor) {
        if (write_bytes(match_ctor + 8, BYTE_ZERO)) {
            logger::debug("Patched NxInputImpl constructor: EnableMouseSmoothing initialized to false (0)");
        } else {
            logger::error("Failed to write NxInputImpl constructor patch");
            success = false;
        }
    } else {
        logger::warn("Failed to find NxInputImpl constructor signature");
        success = false;
    }

    const char* sig_prop = "4D 8D 8E 69 05 00 00 48 8B 01 48 8D 15 ?? ?? ?? ?? C6 44 24 50 01";
    uint8_t* match_prop = scanner::scan(*text_region, sig_prop);
    if (match_prop) {
        if (write_bytes(match_prop + 21, BYTE_ZERO)) {
            logger::debug("Patched EnableMouseSmoothing config property registration: default set to false (0)");
        } else {
            logger::error("Failed to write EnableMouseSmoothing property registration patch");
            success = false;
        }
    } else {
        logger::warn("Failed to find EnableMouseSmoothing property registration signature");
        success = false;
    }

    const char* sig_rel_smooth = "80 BB 69 05 00 00 00 74 ?? C5 E8 57 D2 C5 EA 2A 57 10";
    uint8_t* match_rel = scanner::scan(*text_region, sig_rel_smooth);
    if (match_rel) {
        if (write_bytes(match_rel + 7, JMP_OPCODE)) {
            logger::debug("Patched ProcessRawMouseInput: Relative mouse smoothing bypassed (0xEB)");
        } else {
            logger::error("Failed to write Relative mouse smoothing bypass patch");
            success = false;
        }
    } else {
        logger::warn("Failed to find Relative mouse smoothing branch signature");
        success = false;
    }

    const char* sig_abs_smooth = "80 BB 69 05 00 00 00 C5 CA 5C 83 40 05 00 00 C5 C2 5C 8B 44 05 00 00 74 ??";
    uint8_t* match_abs = scanner::scan(*text_region, sig_abs_smooth);
    if (match_abs) {
        if (write_bytes(match_abs + 23, JMP_OPCODE)) {
            logger::debug("Patched ProcessRawMouseInput: Absolute mouse smoothing bypassed (0xEB)");
        } else {
            logger::error("Failed to write Absolute mouse smoothing bypass patch");
            success = false;
        }
    } else {
        logger::warn("Failed to find Absolute mouse smoothing branch signature");
        success = false;
    }

    return success;
}

} // namespace mod::patches
