#include "config.hpp"
#include <fstream>
#include <string>
#include <algorithm>
#include <cctype>
#include <vector>

namespace mod::config {

static std::string trim(std::string_view s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return "";
    auto end = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(start, end - start + 1));
}

std::string get_module_dir(HMODULE mod) {
    char buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(mod, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return "";
    std::string path(buf, len);
    auto pos = path.find_last_of("\\/");
    if (pos == std::string::npos) return "";
    return path.substr(0, pos);
}

std::string get_exe_dir() {
    return get_module_dir(GetModuleHandleA(nullptr));
}

void load(HMODULE self_module) {
    std::vector<std::string> candidates;
    if (self_module) {
        auto dll_dir = get_module_dir(self_module);
        if (!dll_dir.empty()) {
            candidates.push_back(dll_dir + "\\mixed_input_fix.ini");
        }
    }
    auto exe_dir = get_exe_dir();
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir + "\\mixed_input_fix.ini");
    }
    candidates.push_back("mixed_input_fix.ini");

    std::ifstream file;
    for (const auto& path : candidates) {
        file.open(path);
        if (file.is_open()) break;
        file.clear();
    }
    if (!file.is_open()) {
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        auto trimmed = trim(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';' || trimmed[0] == '[') {
            continue;
        }

        auto eq_pos = trimmed.find('=');
        if (eq_pos == std::string::npos) continue;

        auto key = trim(trimmed.substr(0, eq_pos));
        auto val = trim(trimmed.substr(eq_pos + 1));
        // Strip inline comments after value
        auto comment_pos = val.find_first_of(";#");
        if (comment_pos != std::string::npos) {
            val = trim(val.substr(0, comment_pos));
        }

        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(val.begin(), val.end(), val.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (key == "mode") {
            if (val == "siapi" || val == "steam_input") {
                g_config.mode = InputMode::Siapi;
            } else {
                g_config.mode = InputMode::RawMouse;
            }
        } else if (key == "prompts" || key == "ui_prompts" || key == "active_device") {
            if (val == "gamepad" || val == "controller" || val == "xbox" || val == "xinput") {
                g_config.prompts = PromptMode::Gamepad;
            } else {
                g_config.prompts = PromptMode::Kbm;
            }
        } else if (key == "disable_mouse_smoothing" || key == "disable_negative_acceleration" || key == "disable_negative_accel") {
            if (val == "true" || val == "1" || val == "yes" || val == "on") {
                g_config.disable_mouse_smoothing = true;
            } else {
                g_config.disable_mouse_smoothing = false;
            }
        } else if (key == "log_level") {
            if (val == "debug") g_config.log_level = 0;
            else if (val == "info") g_config.log_level = 1;
            else if (val == "warn") g_config.log_level = 2;
            else if (val == "error") g_config.log_level = 3;
            else if (val == "off" || val == "none" || val == "false") g_config.log_level = 4;
            else {
                try {
                    g_config.log_level = std::stoi(val);
                } catch (...) {}
            }
        }
    }
}

} // namespace mod::config
