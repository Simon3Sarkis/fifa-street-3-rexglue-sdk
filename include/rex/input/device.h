#pragma once
/**
 * @file        rex/input/device.h
 * @brief       Input device identity shared by drivers and device assignment.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <string>

namespace rex::input {

constexpr uint32_t kMaxGuestUsers = 4;

/// Driver-scoped device handle. Never reused within a process run, so a handle
/// that outlives its device resolves to nothing rather than aliasing whichever
/// device took the freed slot.
enum class DeviceId : uint64_t { kInvalid = 0 };

/// What a device is, for on-screen prompts and automatic switching (rex/input/active_device.h).
enum class InputFamily : uint8_t {
  kKeyboardMouse = 0,
  kXbox,         // Xbox pads and anything without a family of its own
  kPlayStation,  // DualSense, DualShock 4 / 3
  kNintendo,     // Switch Pro, Joy-Cons
  kSteam,        // Steam Controller, Steam Deck (ABXY labelled as on Xbox)
};

struct DeviceInfo {
  DeviceId id = DeviceId::kInvalid;
  uint32_t ordinal = 0;  // connection order, assigned by InputSystem
  std::string name;
  std::string guid;
  bool synthetic = false;  // keyboard/mouse emulation or the NOP stand-in
  InputFamily family = InputFamily::kXbox;
};

}  // namespace rex::input
