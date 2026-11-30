#include "context_hook.hpp"
#include "scanner.hpp"
#include "logger.hpp"
#include "config.hpp"
#include "steam_input.hpp"
#include "camera_hook.hpp"
#include <safetyhook.hpp>
#include <windows.h>
#include <cctype>
#include <cstring>
#include <atomic>

namespace mod::context {

static safetyhook::InlineHook g_hook_enable_context;
static safetyhook::InlineHook g_hook_disable_context;
static std::atomic<bool> g_gamepad_context_seeded{false};

static const char* safe_get_context_name(void* context_desc) {
    if (!context_desc) return nullptr;

    auto addr = reinterpret_cast<uintptr_t>(context_desc);
    if (addr < 0x10000 || addr > 0x7FFFFFFFFFFF) return nullptr;

    const char* str = static_cast<const char*>(context_desc);
    for (int i = 0; i < 64; ++i) {
        char c = str[i];
        if (c == '\0') {
            return (i > 0) ? str : nullptr;
        }
        if (!std::isprint(static_cast<unsigned char>(c)) && c != '_' && c != ' ') {
            return nullptr;
        }
    }
    return nullptr;
}

static void hook_enable_context(void* this_ptr, void* context_desc) {
    const char* name = safe_get_context_name(context_desc);
    if (name) {
        // In RawMouse + KBM prompt mode, keep "GamepadActive" permanently disabled so controller-only
        // interaction groups never override KBM world/door prompts (XInput sticks & buttons are polled
        // directly from hardware via VirtualPadDevice::PollGamepad).
        if (config::g_config.mode == config::InputMode::RawMouse &&
            config::g_config.prompts == config::PromptMode::Kbm &&
            std::strcmp(name, "GamepadActive") == 0) {
            logger::debug("~~~ [CONTEXT SUPPRESSED] : GamepadActive (locked to KBM prompts)");
            return;
        }

        logger::debug(">>> [CONTEXT ENABLED] : {}", name);
        steam::on_context_change(name, true);
    }

    g_hook_enable_context.call<void>(this_ptr, context_desc);

    // If user explicitly chose Gamepad prompts in RawMouse mode, seed "GamepadActive" ON
    if (config::g_config.mode == config::InputMode::RawMouse &&
        config::g_config.prompts == config::PromptMode::Gamepad &&
        this_ptr &&
        !g_gamepad_context_seeded.exchange(true)) {
        if (!name || std::strcmp(name, "GamepadActive") != 0) {
            g_hook_enable_context.call<void>(this_ptr, const_cast<char*>("GamepadActive"));
        }
        logger::info("Locked 'GamepadActive' action context ON for Gamepad prompt mode.");
    }
}

// Note: NxActionManager::DisableContext (0x140081A10) takes 3 arguments:
//   rcx = this_ptr, rdx = context_desc, r8b = clear_all_refcounts
static void hook_disable_context(void* this_ptr, void* context_desc, uint8_t clear_flag) {
    const char* name = safe_get_context_name(context_desc);
    if (name) {
        // Keep "GamepadActive" ON in SIAPI mode or RawMouse + Gamepad prompt mode
        bool keep_gamepad_active =
            (config::g_config.mode == config::InputMode::Siapi) ||
            (config::g_config.mode == config::InputMode::RawMouse &&
             config::g_config.prompts == config::PromptMode::Gamepad);

        if (keep_gamepad_active && std::strcmp(name, "GamepadActive") == 0) {
            logger::debug("~~~ [CONTEXT KEPT ON] : GamepadActive (suppressed disable)");
            return;
        }

        logger::debug("<<< [CONTEXT DISABLED]: {} (clear={})", name, clear_flag);
        steam::on_context_change(name, false);

        // If prompts = gamepad and the player just closed a menu where mouse cursor switched
        // ActiveDevice to KBM (1), restore ActiveDevice to Gamepad (2) on returning to gameplay.
        if (config::g_config.mode == config::InputMode::RawMouse &&
            config::g_config.prompts == config::PromptMode::Gamepad &&
            std::strcmp(name, "Menu") == 0 &&
            !steam::is_in_menu() &&
            camera::g_pNxInputImpl != nullptr) {
            auto* base = static_cast<uint8_t*>(camera::g_pNxInputImpl);
            if (*reinterpret_cast<int32_t*>(base + 0x694) != -1) {
                *reinterpret_cast<uint32_t*>(base + 0x698) = 2;
                *reinterpret_cast<uint8_t*>(base + 0x6A0) = 1;
            }
        }
    }

    g_hook_disable_context.call<void>(this_ptr, context_desc, clear_flag);
}

bool init() {
    HMODULE main_module = GetModuleHandleA(nullptr);
    if (!main_module) return false;

    auto text_region = scanner::get_module_section(main_module, ".text");
    if (!text_region) return false;

    // Direct signatures for EnableContext (0x140081960) and DisableContext (0x140081A10)
    const char* sig_enable = "48 89 5C 24 08 57 48 83 EC 20 48 8B 01 48 8B FA 48 8B D9 FF 50 60 48 8B D0 48 85 C0 75 29";
    const char* sig_disable = "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B 01 41 0F B6 F0 48 8B FA 48 8B D9 FF 50 60";

    uint8_t* match_enable = scanner::scan(*text_region, sig_enable);
    uint8_t* match_disable = scanner::scan(*text_region, sig_disable);

    if (!match_enable || !match_disable) {
        logger::error("Failed to find signature for EnableContext / DisableContext! (enable: {:p}, disable: {:p})",
                      static_cast<void*>(match_enable), static_cast<void*>(match_disable));
        return false;
    }

    auto res_enable = safetyhook::InlineHook::create(match_enable, hook_enable_context);
    auto res_disable = safetyhook::InlineHook::create(match_disable, hook_disable_context);

    if (!res_enable || !res_disable) {
        logger::error("Failed to hook EnableContext / DisableContext via SafetyHook!");
        return false;
    }

    g_hook_enable_context = std::move(*res_enable);
    g_hook_disable_context = std::move(*res_disable);

    logger::debug("Installed SafetyHook at EnableContext ({:p}) and DisableContext ({:p})",
                  static_cast<void*>(match_enable), static_cast<void*>(match_disable));

    return true;
}

} // namespace mod::context
