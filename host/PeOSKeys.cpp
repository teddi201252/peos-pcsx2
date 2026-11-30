// SPDX-FileCopyrightText: 2026 PeOS
// SPDX-License-Identifier: GPL-3.0+

// PeOS's keys for PCSX2 (docs/pcsx2-port-plan.md, phase 4). Starlight gives
// PC set-1 codes: the navigation keys also without the 0xE0, the keypad's
// with SLUI_MOD_KEYPAD. The host's code is the set-1 code, with 0x100 for a
// key of the keypad (PeOSHost::KeyCode). The names are the Qt host's, so a
// PCSX2.ini made elsewhere binds the same keys, and ImGui's key map
// (ImGuiManager::SetKeyMap) finds them.

#include "PeOSHost.h"

#include "pcsx2/Input/InputManager.h"

#include "common/StringUtil.h"

#include <cstring>

namespace
{
	struct KeyName
	{
		u32 code;
		const char* name;
	};

	constexpr u32 KP = PeOSHost::KEY_KEYPAD;

	constexpr KeyName s_keys[] = {
		{0x01, "Escape"}, {0x02, "1"}, {0x03, "2"}, {0x04, "3"}, {0x05, "4"}, {0x06, "5"}, {0x07, "6"},
		{0x08, "7"}, {0x09, "8"}, {0x0A, "9"}, {0x0B, "0"}, {0x0C, "Minus"}, {0x0D, "Equal"},
		{0x0E, "Backspace"}, {0x0F, "Tab"}, {0x10, "Q"}, {0x11, "W"}, {0x12, "E"}, {0x13, "R"},
		{0x14, "T"}, {0x15, "Y"}, {0x16, "U"}, {0x17, "I"}, {0x18, "O"}, {0x19, "P"},
		{0x1A, "BracketLeft"}, {0x1B, "BracketRight"}, {0x1C, "Return"}, {0x1D, "Control"},
		{0x1E, "A"}, {0x1F, "S"}, {0x20, "D"}, {0x21, "F"}, {0x22, "G"}, {0x23, "H"}, {0x24, "J"},
		{0x25, "K"}, {0x26, "L"}, {0x27, "Semicolon"}, {0x28, "Apostrophe"}, {0x29, "QuoteLeft"},
		{0x2A, "Shift"}, {0x2B, "Backslash"}, {0x2C, "Z"}, {0x2D, "X"}, {0x2E, "C"}, {0x2F, "V"},
		{0x30, "B"}, {0x31, "N"}, {0x32, "M"}, {0x33, "Comma"}, {0x34, "Period"}, {0x35, "Slash"},
		{0x38, "Alt"}, {0x39, "Space"}, {0x3A, "CapsLock"}, {0x3B, "F1"}, {0x3C, "F2"},
		{0x3D, "F3"}, {0x3E, "F4"}, {0x3F, "F5"}, {0x40, "F6"}, {0x41, "F7"}, {0x42, "F8"},
		{0x43, "F9"}, {0x44, "F10"}, {0x45, "NumLock"}, {0x46, "ScrollLock"}, {0x47, "Home"},
		{0x48, "Up"}, {0x49, "PageUp"}, {0x4B, "Left"}, {0x4D, "Right"}, {0x4F, "End"},
		{0x50, "Down"}, {0x51, "PageDown"}, {0x52, "Insert"}, {0x53, "Delete"},
		{0x56, "Less"}, {0x57, "F11"}, {0x58, "F12"},
		{0xE05B, "Meta"}, {0xE05C, "Super_R"}, {0xE05D, "Menu"},
		// the keypad
		{KP | 0x37, "KeypadMultiply"}, {KP | 0x4A, "KeypadMinus"}, {KP | 0x4E, "KeypadPlus"},
		{KP | 0x35, "KeypadDivide"}, {KP | 0x1C, "KeypadReturn"}, {KP | 0x47, "Keypad7"},
		{KP | 0x48, "Keypad8"}, {KP | 0x49, "Keypad9"}, {KP | 0x4B, "Keypad4"}, {KP | 0x4C, "Keypad5"},
		{KP | 0x4D, "Keypad6"}, {KP | 0x4F, "Keypad1"}, {KP | 0x50, "Keypad2"}, {KP | 0x51, "Keypad3"},
		{KP | 0x52, "Keypad0"}, {KP | 0x53, "KeypadPeriod"},
	};
} // namespace

u32 PeOSHost::KeyCode(u16 keycode, u16 mods)
{
	// one name for the two Ctrl, Shift and Alt (as Qt): the bindings say "Control"
	switch (keycode)
	{
		case 0xE01D: return 0x1D;
		case 0x36: return 0x2A;
		case 0xE038: return 0x38;
		case 0xE01C: return KEY_KEYPAD | 0x1C;
		case 0xE035: return KEY_KEYPAD | 0x35;
		case 0x37: return KEY_KEYPAD | 0x37;
		case 0x4A: return KEY_KEYPAD | 0x4A;
		case 0x4E: return KEY_KEYPAD | 0x4E;
		case 0x4C: return KEY_KEYPAD | 0x4C;
		default: break;
	}
	if ((keycode & 0xFF00) == 0xE000 && (keycode & 0xFF) >= 0x47 && (keycode & 0xFF) <= 0x53)
		return keycode & 0xFF; // the navigation keys, with or without the 0xE0
	if ((mods & PeOSHost::MOD_KEYPAD) && (keycode == 0x1C || keycode == 0x35 || (keycode >= 0x47 && keycode <= 0x53)))
		return KEY_KEYPAD | keycode;
	return keycode;
}

std::optional<u32> InputManager::ConvertHostKeyboardStringToCode(const std::string_view str)
{
	for (const KeyName& k : s_keys)
	{
		if (str == k.name)
			return k.code;
	}
	return std::nullopt;
}

std::optional<std::string> InputManager::ConvertHostKeyboardCodeToString(u32 code)
{
	for (const KeyName& k : s_keys)
	{
		if (k.code == code)
			return std::string(k.name);
	}
	return std::nullopt;
}

const char* InputManager::ConvertHostKeyboardCodeToIcon(u32 code)
{
	return nullptr;
}
