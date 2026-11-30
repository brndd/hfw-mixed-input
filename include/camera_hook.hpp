#pragma once
#include <cstdint>

namespace mod::camera {

extern void* volatile g_pNxInputImpl;

bool init(bool enable_siapi_gameplay_hook);

} // namespace mod::camera
