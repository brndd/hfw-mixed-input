# Simultaneous XInput + Keyboard/Mouse & Windows 11 Support — Reverse-Engineering & Change Notes

*(Temporary PR documentation file — feel free to edit or remove before merging.)*

## Overview (Plain-English Summary)

### Motivation & Test Setup
Tested on **Windows 11 x64 (`HorizonForbiddenWest.exe` Steam v1.5, PE timestamp `0x667B1777`)** using an **Azeron Cyborg** (360° analog XInput thumbstick + keypad keys) simultaneously with a **physical PC Mouse & Keyboard** (`mode = raw_mouse`). All existing `mode = siapi` functionality and the Linux/MinGW CI toolchain (`cmake/mingw64-toolchain.cmake` / `.github/workflows/release.yml`) remain intact, and `mode = siapi` remains the default in `config.hpp` and `assets/mixed_input_fix.ini`.

### Five Issues Identified & Resolved
1. **Windows 11 `version.dll` Proxy Bypass:** DirectStorage (`dstorage.dll`) imports `api-ms-win-core-version-l1-1-0.dll`, mapping `C:\Windows\System32\version.dll` early at process init before `<GameDir>\version.dll` is ever checked. Added `plugin_initialize` export and filename detection so the exact same DLL works both as `plugins\MixedInputFix.dll` (via `DecimaLoader`/`winmm.dll` on Windows 11) and as `version.dll` (Wine/Proton).
2. **Held XInput & KBM Inputs Cancelling Each Other:** `VirtualPadDevice::PollState` (`+0x1C6E50`) runs an exclusive `if (IsGamepadActive) PollGamepad else if (IsKeyboardMouseActive) PollKeyboardMouse`, wiping held controller sticks/buttons when KBM is active (or skipping KBM keys when Gamepad is active). Hooked `PollState` to poll **both** devices into stack-aligned `0x1E0` buffers and merge sticks, buttons/triggers, and raw mouse deltas every frame; also unblocked modifier keys (`+0x8ACE9`), gamepad axis threshold helper (`+0x868E2`), and controller rumble (`+0x1C7760`).
3. **ADS / Zoom Mouse Sensitivity Jump:** When XInput movement flipped `pad.bIsKeyboardMouseFrame` (`pad + 0x1B8`) to `0`, `SampleInputLookState` (`+0x118BC04`) jumped over the FOV zoom sensitivity scaling block (`+0x118BC12..+0x118BD61`), resetting aimed mouse sensitivity to hipfire speed.
4. **Aiming Mouse Input Lag:** While aiming (`[camera + 0xD30] != 0`), `SampleInputLookState` (`+0x118B575`) checks `PlayerInput + 0x47F8` (`0x4640 + 0x1B8`). When `1`, it reads live current-frame `WM_INPUT` deltas (`pad + 0x1D0`, 0-frame lag); when `0`, it falls back to `[rbx + 0x4810]` (Decima's queued multi-frame snapshot buffer, adding 1–3 frames of lag).
5. **World/Door Interaction Lockout:** Physical XInput (`PollGamepad` `+0x1C70AC`) reads hardware sticks/buttons directly without `"GamepadActive"` (only SIAPI `type == 3` at `+0x1C6F74` uses `"GamepadActive"`). Enabling `"GamepadActive"` caused controller-exclusive `ActionGroup` overrides (`+0x1364EF7` / `+0x1362170`) to reject keyboard `[E]` on doors/interactables. Suppressing `"GamepadActive"` and locking `ActiveDevice = 1` in `prompts = kbm` fixes world prompts while accepting both `[E]` and controller buttons simultaneously. Also fixed a 3-argument x64 ABI bug in `NxActionManager::DisableContext` (`+0x81A10`, `movzx esi, r8b`).

---

## Decima Engine Reverse-Engineering Findings

All RVAs below are relative to `ImageBase = 0x140000000` on `HorizonForbiddenWest.exe` v1.5 Steam (`0x667B1777`).

### 1. Windows 11 `version.dll` Loading vs. `plugins\MixedInputFix.dll`
- `HorizonForbiddenWest.exe` does not directly import `version.dll`. On Windows 11 (`10.0.26100`), `dstorage.dll` resolves `api-ms-win-core-version-l1-1-0.dll` straight to `C:\Windows\System32\version.dll` during early process startup.
- **Changes:**
  - Exported `plugin_initialize(void*)` (`src/version.def`, `src/proxy.cpp`).
  - `mod::proxy::init(HMODULE self_module)` checks `GetModuleFileNameA(self_module)` and skips `System32\version.dll` forwarding when filename != `version.dll`.
  - `mod::config::load` and `mod::logger::init` resolve paths via `GetModuleFileNameA` (checking DLL dir and `<ExeDir>`).
  - Added per-PID mutex (`Local\HFWMixedInputFix_PID_<pid>`) in `DllMain` to prevent double-hooking if both `version.dll` and `plugins\MixedInputFix.dll` exist.

### 2. `NxInputImpl` `PlayerDeviceSlot` Struct (`+0x690`, stride `0x14`, 20 slots)
| Offset (from `NxInputImpl`) | Slot Offset | Type | Field | Notes |
| :--- | :--- | :--- | :--- | :--- |
| `+0x690` | `+0x00` | `uint32_t` | `player_id` | Local player `0` |
| `+0x694` | `+0x04` | `int32_t` | `assigned_gamepad_idx` | `-1` if unassigned |
| `+0x698` | `+0x08` | `uint32_t` | `CurrentActiveDevice` | `1` = KBM, `2` = Gamepad (`GetActiveDevice` `+0x8BDD0`, `IsKeyboardMouseActive` `+0x8BE00`, `IsGamepadActive` `+0x8BE30`) |
| `+0x69C` | `+0x0C` | `uint32_t` | `InputDeviceLockMode` | `0` = Unlocked, `1` = KBM-only, `2` = Gamepad-only (`SetDeviceLockMode` `+0x8BCD0`) |
| `+0x6A0` | `+0x10` | `uint8_t` | `bDeviceChangedDirty` | Consumed by `UpdateGamepadActiveContext` (`+0x86790`) inside `NxInputImpl::Tick` (`+0x8B910`) |

Additional low-level gates unblocked:
- `NxInputImpl::GetGamepadAxisThreshold` (`+0x86890`, branch `+0x868E2`): secondary `0x69C == 1` check.
- `NxInputImpl::ProcessKeyboardInput` (`+0x8AC90`, check `+0x8ACE9`): `mov eax, [rbx+0x69C]; cmp eax, 2` blocked `Ctrl`/`Shift`/`Alt` modifier keys.
- `VirtualPadDevice::SetVibration` (`+0x1C7740`, branch `+0x1C7760`): `cmp byte ptr [g_bGamepadActive], 0; jz +0x1C77E0` muted XInput rumble when `"GamepadActive"` was off.

### 3. Tier 2.5 Bottleneck: `VirtualPadDevice::PollState` (`+0x1C6E50`)
`PlayerInputComponent::Poll` (`+0x1362DBE` -> `+0x1C91F0` -> `+0x1C6E50`) populates the `0x1E0`-byte `VirtualPadState` (`PlayerInputComponent + 0x4640`):

| Offset | Size | Type | Description |
| :--- | :--- | :--- | :--- |
| `+0x00`, `+0x04` | `8` | `float[2]` | Left Stick X, Y (`[-1.0f, +1.0f]`) |
| `+0x10`, `+0x14` | `8` | `float[2]` | Right Stick X, Y (`[-1.0f, +1.0f]`) |
| `+0x20 .. +0x11F` | `256` | `uint8_t[256]` | Virtual button & analog trigger pressure slots (`0..255`) |
| `+0x120 .. +0x1B3` | `148` | `uint8_t[148]` | DualSense/DS4 touchpad & gyro state |
| `+0x1B4` | `4` | `uint32_t` | Poll valid status (`1` = valid) |
| `+0x1B8` | `1` | `uint8_t` | `bIsKeyboardMouseFrame` (`0` = Gamepad, `1` = KBM; aliases `PlayerInput + 0x47F8`) |
| `+0x1C0 .. +0x1CF` | `16` | `float[4]` | Normalized mouse cursor coordinates |
| `+0x1D0 .. +0x1DF` | `16` | `float[4]` | Live current-frame raw mouse look delta (`WM_INPUT`) |

`hook_poll_virtual_pad` (`SafetyHook::InlineHook` at `+0x1C6E50`) invokes both `PollGamepad` (`+0x1C6F30`) and `PollKeyboardMouse` (`+0x1C7460`) into `alignas(16) uint8_t[0x1E0]` stack buffers, copies `pad_gp` as base, clamps summed sticks (`+0x00,+0x04,+0x10,+0x14`), merges all 256 button/trigger bytes (`+0x20..+0x11F`) via `max()`, copies mouse cursor/look deltas (`+0x1C0..+0x1DF`) from `pad_kbm`, and stabilizes `out_pad[0x1B8]`.

### 4. Camera ADS Sensitivity & Mouse Input Lag (`pad + 0x1B8` / `PlayerInput + 0x47F8`)
- **FOV Sensitivity Reset (`SampleInputLookState` `+0x118BC04`):**
  ```asm
  14118BC04: 80 BC 24 18 02 00 00 00    cmp byte ptr [rsp + 0x218], 0   ; 0x60 + 0x1B8 = pad.bIsKeyboardMouseFrame
  14118BC0C: 0F 84 50 01 00 00          jz  0x14118BD62                 ; skips FOV zoom scaling block
  ```
- **Queued vs. Live Mouse Delta Lag (`SampleInputLookState` `+0x118B575`):**
  ```asm
  14118B575: 80 BB F8 47 00 00 00       cmp byte ptr [rbx + 0x47F8], 0  ; 0x4640 + 0x1B8 = pad.bIsKeyboardMouseFrame
  14118B57C: 74 41                      jz  0x14118B5BF                 ; falls back to queued snapshot [rbx + 0x4810]
  ```
Keeping `out_pad[0x1B8] = 1` in `PromptMode::Kbm` keeps both zoomed FOV scaling and 0-frame live `WM_INPUT` aiming active at all times.

### 5. `"GamepadActive"` & World Interaction Prompts + `DisableContext` 3-Arg ABI Fix
- Inside `PollGamepad` (`+0x1C6F30`), `+0x1C6F74` checks `GetControllerType() == 3` (SIAPI). Only SIAPI queries `NxActionManager` actions; physical XInput takes `+0x1C70AC` and reads axes `0x25A..0x25D` and 24 buttons (`0x190..0x1A3` via table `0x1417AE600`) directly via `NxInputImpl::GetAnalogValue`.
- In `PromptMode::Kbm`, `InitPlayerDevices` (`+0x8B408`) and `PollGamepads` (`+0x89E81..+0x89EA3`) are patched so `ActiveDevice` (`+0x698`) stays `1`, and `hook_enable_context` suppresses `"GamepadActive"`.
- In `PromptMode::Gamepad` (`prompts = gamepad`), `"GamepadActive"` stays ON while Patch #14 (`+0x80D86`) sets its `cursor_mode` from `2` (Hide) to `0` (Neutral), paired with menu-gated `hook_switch_to_kbm` (`+0x86830`) and `hook_mouse_wheel_btns` (`+0x8A6B0`).
- `NxActionManager::DisableContext` (`+0x81A10`) reads a 3rd boolean argument at `+0x81A22` (`41 0F B6 F0` -> `movzx esi, r8b`, `clear_all_refcounts`, e.g. `WeaponWheel` at `+0x1226B95`). Updated `hook_disable_context` to forward `uint8_t clear_flag`.

---

## Binary Patch & Hook Summary (26/26 Signatures Verified Unique on v1.5 Steam)

### Static Patches (`G_PATCHES` in `src/patches.cpp`)
| # | Name | Function & Write RVA | Bytes |
| :--- | :--- | :--- | :--- |
| 1 | Camera Look Combine Gamepad + Mouse | `CalculateLookRotation` (`+0x1193CE7`) | `LOOK_ROTATION_COMBINE_PATCH` (42B) |
| 2–6 | Analog Sampler Unblock (5 checks) | `GetAnalogValue` (`+0x8C16E, +0x8C1CF, +0x8C21D, +0x8C281, +0x8C2B1`) | `NOP6` / `NOP2` |
| 7–11 | Digital Sampler Unblock (5 checks) | `GetDigitalState` (`+0x8BF56, +0x8BFC1, +0x8C022, +0x8C09A, +0x8C0CD`) | `NOP2` |
| 12 | Gamepad Axis Threshold Unblock *(New)* | `GetGamepadAxisThreshold` (`+0x868E2`) | `NOP6` |
| 13 | Keyboard Modifiers Unblock *(New)* | `ProcessKeyboardInput` (`+0x8ACE9`) | `31 C0 90 90 90 90` |
| 14 | Keep Menu Cursor Visible *(New)* | `NxActionManager` ctor (`+0x80D86`) | `00` |
| 15 | Unblock XInput Rumble *(New)* | `VirtualPadDevice::SetVibration` (`+0x1C7760`) | `NOP2` |

### Prompt Stabilization Patches (`src/patches.cpp`)
- `prompts = kbm`: `InitPlayerDevices` (`+0x8B408`, `NOP3`), `PollGamepads` (`+0x89E81`, `NOP7` + `+21` `NOP13`).
- `prompts = gamepad`: `ProcessCursorTick` (`+0x8AA40`, `NOP10`) + `InlineHook`s on `SwitchPlayerToKBM` (`+0x86830`) and `ProcessMouseWheelButtons` (`+0x8A6B0`).

### Runtime Hooks (`SafetyHook`)
- `VirtualPadDevice::PollState` (`+0x1C6E50`, `InlineHook`, `raw_mouse`) — dual-poll & merge + resolves `&g_pNxInputImpl` from `addr_vpad_poll + 0x1D`.
- `NxActionManager::EnableContext` (`+0x81960`) & `DisableContext` (`+0x81A10`, 3-arg ABI fix).
- `NxInputImpl::ProcessRawMouseInput` (`+0x8AF20`), `CalculateFreeCameraLookRotation` (`+0x1190230`), `SampleInputLookState` (`+0x118B5DD`, `siapi` only), and `Decima::SteamInput::Init` (`siapi` only — skipped in `raw_mouse` so native Steam Input / XInput profiles remain untouched).

### Build System (`CMakeLists.txt`)
- Adds native Windows MSVC support (`/MT` static runtime, `/utf-8`, target-scoped `NOMINMAX`/`WIN32_LEAN_AND_MEAN`/`_CRT_SECURE_NO_WARNINGS`, `ERROR_QUIET` on `git describe`, `POST_BUILD` staging of both `version.dll` and `plugins/MixedInputFix.dll`) while preserving `MINGW`-guarded linker flags and `.github/workflows/release.yml` compatibility.
