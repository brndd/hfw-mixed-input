#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <windows.h>

namespace mod::config {

enum class InputMode {
    Siapi = 0,
    RawMouse = 1
};

enum class PromptMode {
    Kbm = 0,
    Gamepad = 1
};

struct Config {
    InputMode mode = InputMode::Siapi;         // Default: Siapi (matches upstream)
    PromptMode prompts = PromptMode::Kbm;      // Used in RawMouse mode: Kbm (default) or Gamepad
    int log_level = 1;                         // 0=DEBUG, 1=INFO (default), 2=WARN, 3=ERROR, 4=OFF
    bool disable_mouse_smoothing = false;      // Default: false (untouched engine mouse smoothing)
};

inline Config g_config;

std::string get_exe_dir();
std::string get_module_dir(HMODULE mod);
void load(HMODULE self_module = nullptr);

} // namespace mod::config
