// SPDX-FileCopyrightText: 2026 PeOS
// SPDX-License-Identifier: GPL-3.0+

// PCSX2's host for PeOS (docs/pcsx2-port-plan.md, phase 4).

#pragma once

#include "common/Pcsx2Defs.h"

namespace PeOSHost
{
	/// A key of the numeric keypad, in the host's key codes (PeOSKeys.cpp).
	static constexpr u32 KEY_KEYPAD = 0x100;
	/// SLUI_MOD_KEYPAD (peos/starlight_ui.h), here so PeOSKeys.cpp needs no SLUI.
	static constexpr u16 MOD_KEYPAD = 1u << 4;

	/// The host's key code of a Starlight key (its set-1 code and modifiers).
	u32 KeyCode(u16 keycode, u16 mods);
} // namespace PeOSHost
