// SPDX-FileCopyrightText: 2026 PeOS
// SPDX-License-Identifier: GPL-3.0+

// PCSX2's host for PeOS (docs/pcsx2-port-plan.md, phase 4): Big Picture
// (PCSX2's fullscreen interface, ImGui) in a Starlight window.
//
// - Three threads, as pcsx2-qt: the main one reads Starlight's events; the
//   CPU thread (pcsx2-qt's EmuThread) runs the VM and what the others ask of
//   it (Host::RunOnCPUThread); the GS thread (the core's MTGS) draws with
//   OpenGL (GLContextPeOS) and copies each frame into the window's pixels.
// - No work while nothing happens: the main thread sleeps in slui_wait, the
//   CPU thread on its queue while the VM is not running, and the GS thread
//   draws Big Picture only for a while after an event
//   (MTGS::KeepPresentingIdle), then sleeps too.
// - Starlight's protocol goes on standard output, written by the main
//   thread (frames, the cursor) and the GS thread (the damage of a frame):
//   every SLUI call is made under s_slui_mutex, and PCSX2's log goes there
//   too, a line at a time (Log::SetHostOutputLevel), not to the console.
// - The controllers come with Starlight's events and go to SDL3's joystick
//   driver (SDL_PEOS_GamepadRecord); PCSX2's SDL input source reads them.
//
// Debug knob (tests): with /starlight/config/pcsx2/peos-selftest.cfg the
// host checks itself (SelfTest): the menu drawn, the missing BIOS said,
// Return closes the message and opens the BIOS settings, nothing drawn and
// nothing woken while idle, then it closes. Its lines start "pcsx2-peos:".

#include "PeOSHost.h"

#include "common/Console.h"
#include "common/CrashHandler.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/SmallString.h"
#include "common/StringUtil.h"
#include "common/Threading.h"
#include "common/Timer.h"
#include "common/WindowInfo.h"

#include "pcsx2/Achievements.h"
#include "pcsx2/GS.h"
#include "pcsx2/GS/Renderers/Common/GSTexture.h" // FullscreenUI_Internal.h wants it whole
#include "pcsx2/GS/Renderers/OpenGL/GLContextPeOS.h"
#include "pcsx2/GameList.h"
#include "pcsx2/Host.h"
#include "pcsx2/INISettingsInterface.h"
#include "pcsx2/ImGui/FullscreenUI.h"
#include "pcsx2/ImGui/FullscreenUI_Internal.h"
#include "pcsx2/ImGui/ImGuiFullscreen.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/CodeWX.h"
#include "pcsx2/PerformanceMetrics.h"
#include "pcsx2/ps2/BiosTools.h"
#include "pcsx2/SIO/Pad/Pad.h"
#include "pcsx2/VMManager.h"

#include "fmt/format.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <peos/peos.h>
#include <peos/starlight_ui.h>
#include <peos_gl.h>
#include <SDL3/SDL_peos.h>

namespace PeOSHost
{
	// ---- Starlight (every SLUI call under s_slui_mutex) ----
	static std::recursive_mutex s_slui_mutex; // recursive: a log line (it takes it) from under it
	static Host::FileSelectorCallback s_file_asked; // the answer Big Picture waits for (SLUI_EVENT_GRANTED), under s_slui_mutex
	static u32 s_body_w, s_body_h;   // the window's body
	static u32 s_surf_w, s_surf_h;   // the pixels asked for (a little larger)
	static bool s_pixels_ready;
	static bool s_cursor_hidden;
	static int64_t s_wake[2] = {-1, -1}; // a channel: [1] written to wake the main thread

	// ---- the CPU thread ----
	static Threading::Thread s_cpu_thread;
	static std::atomic<std::thread::id> s_cpu_thread_id;
	static std::mutex s_cpu_mutex;
	static std::condition_variable s_cpu_cv;
	static std::deque<std::function<void()>> s_cpu_queue;
	static bool s_cpu_stop;                 // under s_cpu_mutex
	static bool s_save_state_on_shutdown;   // CPU thread
	static std::atomic<bool> s_quit{false}; // the main thread ends

	// ---- settings, the game list ----
	static std::unique_ptr<INISettingsInterface> s_base_settings;
	static std::unique_ptr<INISettingsInterface> s_secrets_settings;
	static std::thread s_game_list_thread;
	static std::atomic<bool> s_game_list_cancel{false};

	// ---- counters: the self-test (nothing drawn, nothing woken while idle) ----
	static std::atomic<u32> s_frames_shown{0};
	static std::atomic<u32> s_cpu_wakes{0};
	static u32 s_main_event_wakes;
	static bool s_selftest;
	static bool s_selftest_bios; // peos-selftest.cfg says "bios": start the BIOS
	static std::string s_selftest_game; // "mode=game": the disc image found on a stick's games/ folder
	static std::atomic<bool> s_selftest_vm_up{false}; // the self-test's VM runs (set on the CPU thread)
	static std::atomic<bool> s_bios_settings_opened{false};
	static std::atomic<bool> s_no_bios_told{false};

	static bool PresentFrame(PeOSWindow* window, peos_gl_context* gl, u32 width, u32 height);
	static void GetWindowSize(PeOSWindow* window, u32* width, u32* height);
	static PeOSWindow s_window = {PresentFrame, GetWindowSize};

	static void Log(std::string_view line);
	static void Wake();
	static void KeepPresenting(u32 ms);
} // namespace PeOSHost

using namespace PeOSHost;

// ---- the log: a line at a time, between Starlight's commands ----

void PeOSHost::Log(std::string_view line)
{
	std::lock_guard lock(s_slui_mutex);
	std::fwrite(line.data(), 1, line.size(), stdout);
	if (line.empty() || line.back() != '\n')
		std::fputc('\n', stdout);
	std::fflush(stdout);
}

static void LogCallback(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
	SmallString line;
	line.format("pcsx2: {}", StringUtil::StripWhitespace(message));
	PeOSHost::Log(line.view());
}

#define HOSTLOG(...) PeOSHost::Log(fmt::format("pcsx2-peos: " __VA_ARGS__))

// ---- the window: its body, its pixels, the frames ----

// Under s_slui_mutex: the body's pixels in a frame of SLUI.
static void SendFrameLocked()
{
	const u32 w = s_body_w ? s_body_w : 1, h = s_body_h ? s_body_h : 1;
	slui_begin_frame();
	if (s_pixels_ready)
		slui_pixels(0, 0, w, h, 0, 0);
	else
		slui_rect(0, 0, w, h, 18, 20, 30);
	slui_end_frame();
}

// Under s_slui_mutex: Starlight said the body's size. true when it changed.
static bool LayoutLocked()
{
	u32 w = 0, h = 0;
	slui_viewport(&w, &h);
	if (!w || !h)
		return false;
	const bool changed = (w != s_body_w || h != s_body_h);
	s_body_w = w;
	s_body_h = h;
	if (w > s_surf_w || h > s_surf_h || !s_pixels_ready)
	{
		if (w > s_surf_w)
			s_surf_w = w + 64;
		if (h > s_surf_h)
			s_surf_h = h + 64;
		s_pixels_ready = false;
		slui_pixels_open(s_surf_w, s_surf_h);
	}
	SendFrameLocked();
	return changed;
}

// The GS thread: a frame drawn by OpenGL into the window's pixels.
bool PeOSHost::PresentFrame(PeOSWindow* window, peos_gl_context* gl, u32 width, u32 height)
{
	std::lock_guard lock(s_slui_mutex);
	u32 sw = 0, sh = 0, pitch = 0;
	uint32_t* px = s_pixels_ready ? slui_pixels_buffer(&sw, &sh, &pitch) : nullptr;
	if (!px || sw < width || sh < height)
		return peos_gl_swap(gl, nullptr, 0) == 0; // the frame still ends
	if (peos_gl_swap(gl, px, static_cast<int>(pitch)) != 0)
		return false;
	slui_pixels_damage(0, 0, std::min(width, s_body_w), std::min(height, s_body_h));
	if (s_frames_shown.fetch_add(1, std::memory_order_relaxed) == 0)
	{
		std::fprintf(stdout, "pcsx2-peos: the first frame shown (%ux%u)\n", width, height);
		std::fflush(stdout);
	}
	return true;
}

void PeOSHost::GetWindowSize(PeOSWindow* window, u32* width, u32* height)
{
	std::lock_guard lock(s_slui_mutex);
	*width = s_body_w;
	*height = s_body_h;
}

static WindowInfo GetWindowInfo()
{
	WindowInfo wi;
	wi.type = WindowInfo::Type::PeOS;
	wi.window_handle = &s_window;
	std::lock_guard lock(s_slui_mutex);
	wi.surface_width = s_body_w;
	wi.surface_height = s_body_h;
	wi.surface_scale = 1.0f;
	return wi;
}

void PeOSHost::Wake()
{
	if (s_wake[1] < 0)
		return;
	char one = 1;
	peos_channel_msg_t m = {};
	m.data = &one;
	m.len = 1;
	(void)peos_channel_send(s_wake[1], &m, PEOS_CHANNEL_NONBLOCK); // full: it is awake already
}

void PeOSHost::KeepPresenting(u32 ms)
{
	MTGS::KeepPresentingIdle(ms);
}

// ---- the CPU thread ----

static bool IsOnCPUThread()
{
	return std::this_thread::get_id() == s_cpu_thread_id.load(std::memory_order_acquire);
}

// What the others asked: all of it, without waiting.
static void DrainCPUQueue()
{
	for (;;)
	{
		std::function<void()> fn;
		{
			std::lock_guard lock(s_cpu_mutex);
			if (s_cpu_queue.empty())
				return;
			fn = std::move(s_cpu_queue.front());
			s_cpu_queue.pop_front();
		}
		fn();
	}
}

// Sleeps until something is asked (the VM is not running). false: stop.
static bool WaitCPUQueue()
{
	std::unique_lock lock(s_cpu_mutex);
	s_cpu_cv.wait(lock, [] { return s_cpu_stop || !s_cpu_queue.empty(); });
	if (s_cpu_stop)
		return false;
	s_cpu_wakes.fetch_add(1, std::memory_order_relaxed);
	return true;
}

static void DestroyVM()
{
	VMManager::Shutdown(s_save_state_on_shutdown);
	s_save_state_on_shutdown = false;
}

static bool HasBIOS()
{
	// none chosen ("Automatic"): PCSX2 takes the first one in the BIOS folder
	return IsBIOSAvailable(EmuConfig.BaseFilenames.Bios.empty() ? std::string() : EmuConfig.FullpathToBios());
}

// GS thread: the BIOS settings, where the user picks one (or the folder).
static void OpenBIOSSettings()
{
	FullscreenUI::SwitchToSettings();
	FullscreenUI::s_settings_page = FullscreenUI::SettingsPage::BIOS;
	s_bios_settings_opened.store(true, std::memory_order_release);
	PeOSHost::Log("pcsx2-peos: the BIOS settings open");
	KeepPresenting(2000);
}

// No BIOS yet: say so in Big Picture; OK goes to the BIOS settings.
static void TellNoBIOS()
{
	std::string title = slui_text("nobios.title");
	std::string message = fmt::format("{}\n\n{}\n\n{}", slui_text("nobios.1"), slui_text("nobios.2"),
		fmt::format(fmt::runtime(slui_text("nobios.3")), EmuFolders::Bios));
	MTGS::RunOnGSThread([title = std::move(title), message = std::move(message)]() mutable {
		ImGuiFullscreen::OpenInfoMessageDialog(std::move(title), std::move(message), OpenBIOSSettings);
		s_no_bios_told.store(true, std::memory_order_release);
		PeOSHost::Log("pcsx2-peos: no BIOS: said, the BIOS settings next");
	});
	KeepPresenting(2000);
}

static void CPUThreadMain()
{
	s_cpu_thread_id.store(std::this_thread::get_id(), std::memory_order_release);
	Threading::SetNameOfCurrentThread("CPU Thread");

	if (!VMManager::Internal::CPUThreadInitialize())
	{
		HOSTLOG("the CPU thread did not start");
		VMManager::Internal::CPUThreadShutdown();
		s_quit.store(true);
		Wake();
		return;
	}

	// Big Picture: the GS thread opens with the window (Host::AcquireRenderWindow)
	ImGuiManager::InitializeFullscreenUI();
	const bool ui = MTGS::WaitForOpen();
	if (!ui)
	{
		HOSTLOG("no OpenGL: Big Picture did not open");
		std::lock_guard lock(s_slui_mutex);
		slui_begin_frame();
		slui_rect(0, 0, s_body_w ? s_body_w : 1, s_body_h ? s_body_h : 1, 18, 20, 30);
		slui_label(20, 20, slui_text("nogpu.title"), 240, 120, 100);
		slui_label(20, 46, slui_text("nogpu.1"), 200, 200, 210);
		slui_end_frame();
	}
	else
	{
		HOSTLOG("Big Picture open");
		KeepPresenting(2000);
		if (!HasBIOS())
			TellNoBIOS();
	}

	// pcsx2-qt's EmuThread::run
	for (;;)
	{
		switch (VMManager::GetState())
		{
			case VMState::Shutdown:
			case VMState::Paused:
				if (!WaitCPUQueue())
					goto stop;
				DrainCPUQueue();
				continue;

			case VMState::Running:
				DrainCPUQueue();
				VMManager::Execute();
				continue;

			case VMState::Resetting:
				VMManager::Reset();
				continue;

			case VMState::Stopping:
				DestroyVM();
				continue;

			default:
				DrainCPUQueue();
				continue;
		}
	}

stop:
	HOSTLOG("the CPU thread stops");
	if (VMManager::HasValidVM())
	{
		DestroyVM();
		HOSTLOG("the CPU thread stops: the VM destroyed");
	}
	if (MTGS::IsOpen())
	{
		MTGS::WaitForClose();
		HOSTLOG("the CPU thread stops: the GS thread closed");
	}
	VMManager::Internal::CPUThreadShutdown();
	HOSTLOG("the CPU thread stopped");
}

static void StopCPUThread()
{
	{
		std::lock_guard lock(s_cpu_mutex);
		s_cpu_stop = true;
	}
	s_cpu_cv.notify_one();
	// a running VM leaves Execute when its state changes
	if (VMManager::GetState() == VMState::Running || VMManager::GetState() == VMState::Paused)
		Host::RunOnCPUThread([]() { VMManager::SetState(VMState::Stopping); });
}

// ---- settings ----

static void SetPeOSDefaults(SettingsInterface& si)
{
	// OpenGL (Mesa): no Vulkan on PeOS
	si.SetIntValue("EmuCore/GS", "Renderer", static_cast<int>(GSRendererType::OGL));
	// SDL3's audio (question 11), not cubeb
	si.SetStringValue("SPU2/Output", "Backend", "SDL");
	// the controllers through SDL3 (Starlight -> SDL_PEOS_GamepadRecord)
	si.SetBoolValue("InputSources", "SDL", true);
	// The recompilers write their code W^X (CodeWX.h, phase 5); no fastmem
	// until PeOS hands page faults to the program (question 9).
	si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableFastmem", false);
	// the log goes to the host (Starlight's log), not to a console
	si.SetBoolValue("Logging", "EnableSystemConsole", false);
	// Big Picture is the interface
	si.SetBoolValue("UI", "StartFullscreen", true);
}

static bool InitializeConfig()
{
	Error error;
	EmuFolders::SetAppRoot();
	if (!EmuFolders::SetResourcesDirectory())
	{
		HOSTLOG("the resources folder is missing ({})", EmuFolders::Resources);
		return false;
	}
	if (!EmuFolders::SetDataDirectory(&error))
	{
		HOSTLOG("the data folder {}: {}", EmuFolders::DataRoot, error.GetDescription());
		return false;
	}
	CrashHandler::SetWriteDirectory(EmuFolders::DataRoot);

	const char* early_error;
	if (!VMManager::PerformEarlyHardwareChecks(&early_error))
	{
		HOSTLOG("this CPU cannot run PCSX2: {}", early_error);
		return false;
	}

	const std::string path = Path::Combine(EmuFolders::Settings, "PCSX2.ini");
	const bool exists = FileSystem::FileExists(path.c_str());
	s_base_settings = std::make_unique<INISettingsInterface>(path);
	Host::Internal::SetBaseSettingsLayer(s_base_settings.get());
	if (!exists || !s_base_settings->Load() || !VMManager::Internal::CheckSettingsVersion())
	{
		HOSTLOG("new settings in {}", path);
		VMManager::SetDefaultSettings(*s_base_settings, true, true, true, true, true);
		SetPeOSDefaults(*s_base_settings);
		if (!s_base_settings->Save(&error))
			HOSTLOG("the settings were not saved: {}", error.GetDescription());
	}

	const std::string secrets = Path::Combine(EmuFolders::Settings, "secrets.ini");
	s_secrets_settings = std::make_unique<INISettingsInterface>(secrets);
	Host::Internal::SetSecretsSettingsLayer(s_secrets_settings.get());
	if (FileSystem::FileExists(secrets.c_str()))
		s_secrets_settings->Load();

	// the text's font (the icons' fonts ImGuiManager loads by itself)
	const std::string roboto = EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "Roboto-Regular.ttf");
	const auto roboto_data = FileSystem::MapBinaryFileForRead(roboto.c_str());
	if (roboto_data.empty())
	{
		HOSTLOG("the font {} is missing", roboto);
		return false;
	}
	std::vector<ImGuiManager::FontInfo> fonts;
	ImGuiManager::FontInfo fi{};
	fi.data = roboto_data;
	fonts.push_back(fi);
	ImGuiManager::SetFonts(std::move(fonts));

	VMManager::Internal::LoadStartupSettings();
	return true;
}

// ---- Starlight's events (the main thread) ----

static std::atomic<u32> s_wheel_events; // the self-test's wheel step
static std::atomic<u32> s_pasted_chars; // the self-test's paste step
static std::atomic<u32> s_right_presses; // the self-test's folder step

static void Pointer(const slui_event_t& ev)
{
	static u32 s_buttons;
	const float x = static_cast<float>(ev.value), y = static_cast<float>(ev.value2);
	const u32 held = ev.keycode & 7u, changed = held ^ s_buttons;
	s_buttons = held;
	const s32 wheel = ev.id == SLUI_POINTER_WHEEL ? ev.wheel : 0;
	if (wheel != 0)
		s_wheel_events.fetch_add(1, std::memory_order_relaxed);
	if (changed & held & 2u)
		s_right_presses.fetch_add(1, std::memory_order_relaxed);
	Host::RunOnCPUThread([x, y, held, changed, wheel]() {
		InputManager::UpdatePointerAbsolutePosition(0, x, y);
		// SLUI's bits are left, right, middle: PCSX2's buttons too
		for (u32 b = 0; b < 3; b++)
		{
			if (changed & (1u << b))
				InputManager::InvokeEvents(InputManager::MakePointerButtonKey(0, b), (held & (1u << b)) ? 1.0f : 0.0f);
		}
		if (wheel != 0)
		{
			// notches, up positive, as pcsx2-qt's (one at most an event)
			InputManager::UpdatePointerRelativeDelta(0, InputPointerAxis::WheelY,
				std::clamp(static_cast<float>(wheel), -1.0f, 1.0f));
			// the deltas reach Big Picture when the inputs are read: every
			// frame while a game runs, otherwise now (the menus scrolled not)
			if (VMManager::GetState() != VMState::Running)
				InputManager::PollSources();
		}
	});
	KeepPresenting(1000);
}

static void Key(u16 keycode, u16 mods, bool down)
{
	const u32 code = PeOSHost::KeyCode(keycode, mods);
	if (s_selftest)
		HOSTLOG("selftest: key 0x{:x} mods 0x{:x} -> {} {}", keycode, mods,
			InputManager::ConvertHostKeyboardCodeToString(code).value_or("?"), down ? "down" : "up");
	Host::RunOnCPUThread([code, down]() {
		InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(code), down ? 1.0f : 0.0f);
	});
	KeepPresenting(1500);
}

// Under s_slui_mutex. What the CPU or GS thread must do comes out in `after`.
static void HandleEventLocked(const slui_event_t& ev, std::vector<std::function<void()>>& after)
{
	switch (ev.type)
	{
		case SLUI_EVENT_RESIZE:
			if (LayoutLocked())
			{
				after.push_back([w = s_body_w, h = s_body_h]() {
					Host::RunOnCPUThread([w, h]() {
						if (MTGS::IsOpen())
							MTGS::ResizeDisplayWindow(w, h, 1.0f);
					});
					KeepPresenting(1000);
				});
			}
			break;

		case SLUI_EVENT_PIXELS:
			s_pixels_ready = ev.value > 0 && ev.value2 > 0;
			SendFrameLocked();
			after.push_back([]() {
				KeepPresenting(500); // the frame again, into the new pixels
			});
			break;

		case SLUI_EVENT_KEY_DOWN:
		case SLUI_EVENT_KEY_UP:
			// a key held down repeats in Starlight: PCSX2 wants its press once
			after.push_back([keycode = ev.keycode, mods = ev.mods, down = (ev.type == SLUI_EVENT_KEY_DOWN)]() {
				Key(keycode, mods, down);
			});
			break;

		case SLUI_EVENT_CHAR:
			if (ev.value >= 32 && ev.value != 127 && ev.text)
				after.push_back([text = std::string(ev.text, ev.text_len)]() { ImGuiManager::AddTextInput(text); });
			break;

		case SLUI_EVENT_POINTER:
			after.push_back([ev]() { Pointer(ev); });
			break;

		case SLUI_EVENT_CLIPCMD:
			// Caps+S, PeOS's paste: Starlight gives the clipboard's text next
			// (SLUI_EVENT_CLIPBOARD). Caps+A has nothing to copy (Big
			// Picture's fields keep no selection of their own).
			if (ev.value == SLUI_CLIP_PASTE)
				slui_clipboard_request();
			break;

		case SLUI_EVENT_CLIPBOARD:
			if (ev.text && ev.text_len)
			{
				// into the field being written, as typed: one line (Big
				// Picture's fields: a name, a path, an address)
				std::string text(ev.text, ev.text_len);
				const size_t nl = text.find_first_of("\r\n");
				if (nl != std::string::npos)
					text.resize(nl);
				s_pasted_chars.fetch_add(static_cast<u32>(text.size()), std::memory_order_relaxed);
				if (!text.empty())
					after.push_back([text = std::move(text)]() {
						ImGuiManager::AddTextInput(text); // as SLUI_EVENT_CHAR's
						KeepPresenting(1000);
					});
			}
			break;

		case SLUI_EVENT_GAMEPAD:
			if (const peos_gamepad_record_t* r = slui_event_gamepad(&ev))
			{
				SDL_PEOS_GamepadRecord(r);
				// while the VM runs it reads the controllers every frame
				after.push_back([]() {
					if (VMManager::GetState() != VMState::Running)
						Host::RunOnCPUThread(&VMManager::IdlePollUpdate);
					KeepPresenting(1500);
				});
			}
			break;

		case SLUI_EVENT_GRANTED:
			// The folder or file the user chose in Starlight's window (empty:
			// none). From now on PCSX2 may read it, today and the next times.
			if (s_file_asked)
			{
				after.push_back([callback = std::move(s_file_asked), path = std::string(ev.text ? ev.text : "", ev.text ? ev.text_len : 0)]() {
					// Big Picture's callbacks touch its lists: on its thread
					Host::RunOnCPUThread([callback, path]() {
						MTGS::RunOnGSThread([callback, path]() { callback(path); });
					});
					KeepPresenting(1500);
				});
				s_file_asked = nullptr;
			}
			break;

		case SLUI_EVENT_CLOSE_REQUEST:
			after.push_back([]() { Host::RequestExitApplication(false); });
			break;

		default:
			break;
	}
}

// The self-test's idle check: the next few wakes said in the log (what woke
// the app when it should sleep).
static int s_selftest_say_events;

static void PumpEvents()
{
	std::vector<std::function<void()>> after;
	{
		std::lock_guard lock(s_slui_mutex);
		slui_event_t ev;
		while (slui_poll_event(&ev))
		{
			if (s_selftest_say_events > 0)
			{
				s_selftest_say_events--;
				HOSTLOG("selftest: idle: event {} (id {}, value {} {}, key 0x{:x})", static_cast<int>(ev.type), ev.id,
					ev.value, ev.value2, ev.keycode);
			}
			HandleEventLocked(ev, after);
		}
	}
	for (auto& fn : after)
		fn();
}

// ---- the self-test (tests only: peos-selftest.cfg) ----

struct PixelStats
{
	u32 colours = 0;    // different colours, up to 4096
	u32 other_pm = 0;   // the pixels not of the most common colour, per mille
};

static PixelStats MeasurePixels()
{
	PixelStats st;
	std::lock_guard lock(s_slui_mutex);
	u32 sw = 0, sh = 0, pitch = 0;
	const uint32_t* px = s_pixels_ready ? slui_pixels_buffer(&sw, &sh, &pitch) : nullptr;
	if (!px || !s_body_w || !s_body_h)
		return st;
	std::unordered_map<u32, u32> count;
	u64 total = 0;
	for (u32 y = 0; y < s_body_h; y += 2)
	{
		const uint32_t* row = reinterpret_cast<const uint32_t*>(reinterpret_cast<const u8*>(px) + static_cast<size_t>(y) * pitch);
		for (u32 x = 0; x < s_body_w; x += 2)
		{
			const u32 c = row[x] & 0xFFFFFFu;
			if (count.size() < 4096 || count.count(c))
				count[c]++;
			total++;
		}
	}
	u32 most = 0;
	for (const auto& [c, n] : count)
		most = std::max(most, n);
	st.colours = static_cast<u32>(count.size());
	st.other_pm = total ? static_cast<u32>((total - most) * 1000 / total) : 0;
	return st;
}

// A checksum of the window's pixels (the self-test: did the page move?).
static u64 PixelHash()
{
	std::lock_guard lock(s_slui_mutex);
	u32 sw = 0, sh = 0, pitch = 0;
	const uint32_t* px = s_pixels_ready ? slui_pixels_buffer(&sw, &sh, &pitch) : nullptr;
	if (!px || !s_body_w || !s_body_h)
		return 0;
	u64 h = 1469598103934665603ull;
	for (u32 y = 0; y < s_body_h; y++)
	{
		const uint32_t* row = reinterpret_cast<const uint32_t*>(reinterpret_cast<const u8*>(px) + static_cast<size_t>(y) * pitch);
		for (u32 x = 0; x < s_body_w; x++)
			h = (h ^ row[x]) * 1099511628211ull;
	}
	return h;
}

// The window's pixels as a PPM on the stick the test gives (/media1): QEMU's
// screendump has no image of an OpenGL scanout (egl-headless, or black on
// the Mac's SPICE), so the window is photographed from inside.
static void SaveWindow(const char* name)
{
	if (!FileSystem::DirectoryExists("/media1"))
		return;
	const std::string path = fmt::format("/media1/{}.ppm", name);
	std::vector<u8> ppm;
	{
		std::lock_guard lock(s_slui_mutex);
		u32 sw = 0, sh = 0, pitch = 0;
		const uint32_t* px = s_pixels_ready ? slui_pixels_buffer(&sw, &sh, &pitch) : nullptr;
		if (!px || !s_body_w || !s_body_h)
			return;
		const std::string head = fmt::format("P6\n{} {}\n255\n", s_body_w, s_body_h);
		ppm.assign(head.begin(), head.end());
		ppm.reserve(head.size() + static_cast<size_t>(s_body_w) * s_body_h * 3);
		for (u32 y = 0; y < s_body_h; y++)
		{
			const uint32_t* row = reinterpret_cast<const uint32_t*>(reinterpret_cast<const u8*>(px) + static_cast<size_t>(y) * pitch);
			for (u32 x = 0; x < s_body_w; x++)
			{
				ppm.push_back(static_cast<u8>(row[x] >> 16));
				ppm.push_back(static_cast<u8>(row[x] >> 8));
				ppm.push_back(static_cast<u8>(row[x]));
			}
		}
	}
	if (FileSystem::WriteBinaryFile(path.c_str(), ppm.data(), ppm.size()))
		HOSTLOG("selftest: the window saved in {}", path);
	else
		HOSTLOG("selftest: {} not saved", path);
}

// make test-pcsx2-app: a folder PCSX2 cannot read until the user gives it, and one beside it
static constexpr const char* TEST_FOLDER = "/home/giochi ps2";
static constexpr const char* TEST_BESIDE = "/home/foto";
static std::atomic<u32> s_folder_answer{0}; // 1 right, 2 wrong

class SelfTest
{
public:
	// The next time it wants to look, in ms (SLUI_WAIT_FOREVER: done).
	u32 Step()
	{
		const u64 now = peos_time_ns();
		switch (m_stage)
		{
			case 0: // the menu and the message about the BIOS drawn
				if (s_frames_shown.load() == 0 || !s_no_bios_told.load())
					return Timeout(now, 60000, "no frame, or the BIOS not said");
				if (m_since == 0)
					m_since = now;
				if (now - m_since < 3'000'000'000ull)
					return 250;
				{
					const PixelStats st = MeasurePixels();
					m_menu_ok = st.colours >= 16 && st.other_pm >= 20;
					HOSTLOG("selftest: the menu: {} colours, {}.{}% not the background: {}", st.colours, st.other_pm / 10,
						st.other_pm % 10, m_menu_ok ? "drawn" : "NOT drawn");
				}
				SaveWindow("pcsx2-menu");
				{
					// where Big Picture's file selector starts: the places the app
					// may see (the root was empty, 2026-11-29), the test's stick too
					std::string roots;
					for (const std::string& r : FileSystem::GetRootDirectoryList())
					{
						roots += roots.empty() ? "" : " ";
						roots += r;
						m_roots_ok |= (r == "/media1");
					}
					HOSTLOG("selftest: the file selector's places: {} ({})", roots, m_roots_ok ? "the stick there" : "NO stick");
				}
				{
					// the test image's pretend controller (padfake=1) came at the start:
					// pad 1, which was on the keyboard, has it now, untouched by hand
					auto lock = Host::GetSettingsLock();
					const std::string cross = s_base_settings->GetStringValue("Pad1", "Cross", "");
					m_pad_ok = cross.starts_with("SDL-") && cross.ends_with("/FaceSouth");
					HOSTLOG("selftest: pad 1's cross is {}: {}", cross, m_pad_ok ? "the controller's" : "NOT the controller's");
				}
				// Return, as the user would: the message closes, the BIOS settings open
				Key(0x1C, 0, true);
				Key(0x1C, 0, false);
				Next(now);
				return 250;

			case 1:
				if (!s_bios_settings_opened.load())
					return Timeout(now, 20000, "Return did not open the BIOS settings");
				if (m_opened == 0)
					m_opened = now;
				if (now - m_opened < 1'500'000'000ull)
					return 250; // the page drawn, its animation over
				SaveWindow("pcsx2-bios");
				// a long page for the wheel (the BIOS one does not scroll)
				MTGS::RunOnGSThread([]() { FullscreenUI::s_settings_page = FullscreenUI::SettingsPage::Interface; });
				KeepPresenting(2000);
				Next(now);
				return 250;

			case 2: // the Interface page drawn: the test turns the wheel
				if (now - m_since < 1'500'000'000ull)
					return 250;
				m_hash = PixelHash();
				m_wheels = s_wheel_events.load();
				HOSTLOG("selftest: wheel now (the Interface settings)");
				Next(now);
				return 250;

			case 3: // the wheel came; the page moved?
				if (s_wheel_events.load() == m_wheels)
					return Timeout(now, 30000, "no wheel came");
				if (m_wheel_at == 0 || s_wheel_events.load() != m_wheels_seen)
				{
					m_wheel_at = now; // the last one: wait until they stop
					m_wheels_seen = s_wheel_events.load();
				}
				if (now - m_wheel_at < 1'500'000'000ull)
					return 250;
				m_scrolled = PixelHash() != m_hash;
				HOSTLOG("selftest: the wheel ({} notches): the page {}", m_wheels_seen - m_wheels,
					m_scrolled ? "scrolled" : "did NOT scroll");
				SaveWindow("pcsx2-wheel");
				{
					// two lines on the clipboard; the test presses Caps+S
					std::lock_guard lock(s_slui_mutex);
					static constexpr const char clip[] = "PeOS paste\nsecond line";
					slui_clipboard_copy(clip, sizeof(clip) - 1);
				}
				HOSTLOG("selftest: paste now (Caps+S)");
				Next(now);
				return 250;

			case 4: // Caps+S: the clipboard's first line came as typed text
				if (s_pasted_chars.load() == 0)
					return Timeout(now, 30000, "Caps+S pasted nothing");
				m_pasted = s_pasted_chars.load() == 10u;
				HOSTLOG("selftest: pasted {} characters: {}", s_pasted_chars.load(),
					m_pasted ? "the first line" : "NOT the first line");
				Next(now);
				return 250;

			case 5: // the test presses the right button (Big Picture has nothing on it): the user's gesture
				if (m_right == 0)
				{
					m_right = s_right_presses.load() + 1;
					HOSTLOG("selftest: folder now ({} before: {})", TEST_FOLDER,
						FileSystem::DirectoryExists(TEST_FOLDER) ? "seen" : "not seen");
					m_folder_ok = !FileSystem::DirectoryExists(TEST_FOLDER);
				}
				if (s_right_presses.load() < m_right)
					return Timeout(now, 30000, "no right button came") == 250 ? 50 : SLUI_WAIT_FOREVER;
				// as the game list's "Add Search Directory" does, on Big Picture's thread
				Host::RunOnCPUThread([]() {
					MTGS::RunOnGSThread([]() {
						ImGuiFullscreen::OpenFileSelector("Add Search Directory", true, [](const std::string& dir) {
							FileSystem::FindResultsArray found;
							if (!dir.empty())
								FileSystem::FindFiles(dir.c_str(), "*.iso", FILESYSTEM_FIND_FILES, &found);
							HOSTLOG("selftest: folder: given \"{}\", {} disc images", dir, found.size());
							s_folder_answer.store(dir == TEST_FOLDER && found.size() == 1 && !FileSystem::DirectoryExists(TEST_BESIDE) ? 1 : 2);
						});
					});
				});
				KeepPresenting(1000);
				Next(now);
				return 250;

			case 6: // the folder chosen in Starlight's window: its games seen, not the folder beside it
				if (s_folder_answer.load() == 0)
					return Timeout(now, 60000, "no answer about the folder");
				m_folder_ok = m_folder_ok && s_folder_answer.load() == 1;
				HOSTLOG("selftest: the folder the user gave: {}", m_folder_ok ? "that one and no other" : "NOT right");
				Next(now);
				return 250;

			case 7: // idle: KeepPresenting runs out, then 3 s with nothing
				if (now - m_since < 3'000'000'000ull)
					return 250;
				m_frames = s_frames_shown.load();
				m_cpu = s_cpu_wakes.load();
				m_main = s_main_event_wakes;
				s_selftest_say_events = 8;
				Next(now);
				return 3000;

			case 8:
			{
				if (now - m_since < 3'000'000'000ull)
					return 100;
				const u32 frames = s_frames_shown.load() - m_frames;
				const u32 cpu = s_cpu_wakes.load() - m_cpu;
				const u32 main = s_main_event_wakes - m_main;
				const bool idle_ok = frames == 0 && cpu == 0 && main == 0;
				HOSTLOG("selftest: idle 3 s: {} frames, {} CPU thread wakes, {} event wakes: {}", frames, cpu, main,
					idle_ok ? "quiet" : "NOT quiet");
				HOSTLOG("selftest: {}", (m_menu_ok && m_roots_ok && m_pad_ok && m_scrolled && m_pasted && m_folder_ok && idle_ok) ? "PASS" : "FAIL");
				Host::RequestExitApplication(false);
				m_stage = 99;
				return SLUI_WAIT_FOREVER;
			}

			default:
				return SLUI_WAIT_FOREVER;
		}
	}

private:
	u32 Timeout(u64 now, u64 ms, const char* what)
	{
		if (m_stage_start == 0)
			m_stage_start = now;
		if (now - m_stage_start < ms * 1'000'000ull)
			return 250;
		HOSTLOG("selftest: FAIL ({})", what);
		Host::RequestExitApplication(false);
		m_stage = 99;
		return SLUI_WAIT_FOREVER;
	}

	void Next(u64 now)
	{
		m_stage++;
		m_since = now;
		m_stage_start = 0;
	}

	int m_stage = 0;
	u64 m_since = 0;
	u64 m_stage_start = 0;
	u64 m_opened = 0;
	bool m_menu_ok = false;
	u64 m_hash = 0, m_wheel_at = 0;
	u32 m_wheels = 0, m_wheels_seen = 0;
	bool m_scrolled = false;
	bool m_roots_ok = false;
	bool m_pad_ok = false;
	bool m_pasted = false;
	u32 m_right = 0;
	bool m_folder_ok = false;
	u32 m_frames = 0, m_cpu = 0, m_main = 0;
};

// The BIOS self-test (peos-selftest.cfg with "bios", make test-pcsx2-bios):
// the BIOS of the stick's bios/ folder started from Big Picture, the frames
// counted for a minute, the window saved on the way, then closed. With
// "mode=game" (make test-pcsx2-game) the same with the disc image of the
// stick's games/ folder, for longer, the window saved every 15 s.
class BiosSelfTest
{
public:
	u32 Step()
	{
		const u64 now = peos_time_ns();
		const u64 s = m_start ? (now - m_start) / 1'000'000'000ull : 0;
		switch (m_stage)
		{
			case 0: // Big Picture up, a BIOS there: start it
				if (s_frames_shown.load() == 0)
					return 250;
				if (!HasBIOS())
					return Fail("no BIOS in the folder given");
				if (s_selftest_game == "?")
					return Fail("no disc image on the stick");
				if (s_selftest_game.empty())
					HOSTLOG("selftest: bios: starting the BIOS");
				else
					HOSTLOG("selftest: bios: starting the game {}", s_selftest_game);
				Host::RunOnCPUThread([asked = now]() {
					VMBootParameters params; // no disc: the BIOS's own menu
					params.filename = s_selftest_game;
					HOSTLOG("selftest: bios: VMManager::Initialize, {} ms after it was asked",
						(peos_time_ns() - asked) / 1'000'000ull);
					const u64 t0 = peos_time_ns();
					if (VMManager::Initialize(params) == VMBootResult::StartupSuccess)
					{
						HOSTLOG("selftest: bios: the VM is up in {} ms, running", (peos_time_ns() - t0) / 1'000'000ull);
						VMManager::SetState(VMState::Running);
						s_selftest_vm_up.store(true);
					}
					else
						HOSTLOG("selftest: bios: the VM did not start");
				});
				m_asked = now;
				m_stage = 1;
				return 250;

			case 1: // the seconds count from when the VM runs (the keys of test-pcsx2-game wait for them)
				if (!s_selftest_vm_up.load())
				{
					if (now - m_asked > 300'000'000'000ull)
						return Fail("the VM did not start in 300 s");
					return 250;
				}
				m_start = now;
				m_stage = 2;
				return 1000;

			case 2: // every 5 s what it did; the window at 20 s and at the end
				if (s >= m_next_log)
				{
					const u64 at = m_next_log;
					m_next_log += 5;
					const u64 frames = VMManager::HasValidVM() ? PerformanceMetrics::GetFrameNumber() : 0;
					m_frames = std::max(m_frames, frames);
					if (s > at + 2)
						HOSTLOG("selftest: bios: late: {} s at {} s", at, s);
					HOSTLOG("selftest: bios: {} s: {} frames, {:.1f} fps, speed {:.0f}%, code switches {} ({})", at, frames,
						PerformanceMetrics::GetFPS(), PerformanceMetrics::GetSpeed(), CodeWX::SwitchCount(),
						CodeWX::SwitchCounts());
				}
				if (s_selftest_game.empty() && s >= 20 && !m_saved_early)
				{
					m_saved_early = true;
					SaveWindow("pcsx2-bios-20s");
				}
				if (!s_selftest_game.empty() && s >= m_next_shot && s < Seconds())
				{
					SaveWindow(fmt::format("pcsx2-game-{:03}s", m_next_shot).c_str());
					m_next_shot += 15;
				}
				if (s < Seconds())
					return 1000;
				{
					const PixelStats st = MeasurePixels();
					m_drawn = st.colours >= 16 && st.other_pm >= 20;
					m_ran = m_frames >= 300;
					SaveWindow("pcsx2-bios-end");
					HOSTLOG("selftest: bios: {} frames in {} s ({}), the screen {} colours, {}.{}% not the background ({})",
						m_frames, s, m_ran ? "advancing" : "NOT advancing", st.colours, st.other_pm / 10, st.other_pm % 10,
						m_drawn ? "drawn" : "NOT drawn");
				}
				if (s_selftest_game.empty())
					return Finish(true);
				// the game paused (phase 7): then 5 s with the CPU at rest
				Host::RunOnCPUThread([]() { VMManager::SetPaused(true); });
				m_pause_at = now;
				m_stage = 4;
				return 2000;

			case 4: // paused for 10 s (PCSX2's "paused" notice fades): what the process runs in the next 5
				if (now - m_pause_at < 10'000'000'000ull)
					return 250;
				m_cycles0 = ProcessCycles();
				m_tsc0 = __builtin_ia32_rdtsc();
				m_frames0 = s_frames_shown.load();
				m_measure_at = now;
				m_stage = 5;
				return 5000;

			case 5:
			{
				if (now - m_measure_at < 5'000'000'000ull)
					return 250;
				const u64 cycles = ProcessCycles() - m_cycles0;
				const u64 tsc = __builtin_ia32_rdtsc() - m_tsc0;
				const double secs = (now - m_measure_at) / 1e9;
				const double cpu_ms = tsc ? cycles * secs * 1000.0 / tsc : 0; // the TSC's rate from the TSC itself
				const u32 frames = s_frames_shown.load() - m_frames0;
				const bool rest = cpu_ms < 100.0 && frames == 0; // under 2% of one CPU, nothing drawn
				HOSTLOG("selftest: paused {:.1f} s: {:.0f} ms of CPU (the whole process), {} frames shown: {}", secs, cpu_ms,
					frames, rest ? "at rest" : "NOT at rest");
				return Finish(rest);
			}

			default:
				return SLUI_WAIT_FOREVER;
		}
	}

private:
	u32 Fail(const char* what)
	{
		HOSTLOG("selftest: FAIL ({})", what);
		Host::RequestExitApplication(false);
		m_stage = 3;
		return SLUI_WAIT_FOREVER;
	}

	u32 Finish(bool rest)
	{
		HOSTLOG("selftest: {}", (m_ran && m_drawn && rest) ? "PASS" : "FAIL");
		Host::RequestExitApplication(false);
		m_stage = 3;
		return SLUI_WAIT_FOREVER;
	}

	// The TSC cycles this process ran, all its threads (the kernel's list of
	// processes: any program may read it)
	static u64 ProcessCycles()
	{
		static peos_proc_info_t list[PEOS_PROC_MAX];
		const int64_t n = peos_proc_list(list, PEOS_PROC_MAX);
		const u64 me = peos_getpid();
		for (int64_t i = 0; i < n; i++)
			if (list[i].pid == me)
				return list[i].cycles;
		return 0;
	}

	bool m_ran = false, m_drawn = false;
	u64 m_pause_at = 0, m_measure_at = 0, m_cycles0 = 0, m_tsc0 = 0;
	u32 m_frames0 = 0;

	static u64 Seconds() { return s_selftest_game.empty() ? 60 : 240; }
	u64 m_asked = 0;
	u64 m_next_shot = 15;
	int m_stage = 0;
	u64 m_start = 0;
	u64 m_next_log = 5;
	u64 m_frames = 0;
	bool m_saved_early = false;
};

// The stick's bios/ folder as PCSX2's BIOS folder (the BIOS self-test).
static void UseStickBIOS()
{
	for (int n = 1; n <= 4; n++)
	{
		const std::string dir = fmt::format("/media{}/bios", n);
		if (!FileSystem::DirectoryExists(dir.c_str()))
			continue;
		s_base_settings->SetStringValue("Folders", "Bios", dir.c_str());
		EmuFolders::Bios = dir;
		HOSTLOG("selftest: bios: the BIOS folder {}", dir);
		if (s_selftest_game == "?")
		{
			s_selftest_game.clear();
			const std::string games = fmt::format("/media{}/games", n);
			FileSystem::FindResultsArray found;
			FileSystem::FindFiles(games.c_str(), "*", FILESYSTEM_FIND_FILES, &found);
			for (const FILESYSTEM_FIND_DATA& f : found)
			{
				if (StringUtil::EndsWithNoCase(f.FileName, ".iso") || StringUtil::EndsWithNoCase(f.FileName, ".chd"))
				{
					s_selftest_game = f.FileName;
					HOSTLOG("selftest: bios: the game {} ({} bytes)", f.FileName, f.Size);
					break;
				}
			}
			if (s_selftest_game.empty())
				HOSTLOG("selftest: bios: no disc image in {}", games);
		}
		return;
	}
	HOSTLOG("selftest: bios: no bios/ folder on a stick");
}

// The perf line's window (the CPU thread, every half second): the threads'
// load summed, the slowest frame, the half seconds under 40 fps. One
// sample alone (PCSX2's own numbers) was only the last half second: a hitch
// of a second looked like 10 s at 6 fps.
namespace
{
	std::mutex s_perf_mutex;
	struct PerfWindow
	{
		u32 samples = 0, slow = 0;
		double ee = 0, gs = 0, vu = 0, gpu = 0;
		float worst_ms = 0;
	} s_perf_window;
} // namespace

// ---- main ----

int main(int argc, char* argv[])
{
	// Starlight's commands go out whole, a line each
	setvbuf(stdout, nullptr, _IOLBF, 0);
	Log::SetConsoleOutputLevel(LOGLEVEL_NONE);
	Log::SetHostOutputLevel(LOGLEVEL_INFO, LogCallback);
	CrashHandler::Install();

	if (const std::optional<std::string> cfg = FileSystem::ReadFileToString("/starlight/config/pcsx2/peos-selftest.cfg"))
	{
		s_selftest = true;
		s_selftest_bios = cfg->find("mode=bios") != std::string::npos || cfg->find("mode=game") != std::string::npos;
		if (cfg->find("mode=game") != std::string::npos)
			s_selftest_game = "?"; // found on the stick by UseStickBIOS
	}

	// Hello to Starlight: it answers with the body's size, then the pixels
	{
		std::lock_guard lock(s_slui_mutex);
		s_body_w = 640;
		s_body_h = 480;
		SendFrameLocked();
		s_body_w = s_body_h = 0;
		slui_close_guard(1); // closing goes through RequestExitApplication: memory cards saved
	}
	for (int i = 0; i < 300; i++)
	{
		{
			std::lock_guard lock(s_slui_mutex);
			slui_event_t ev;
			while (slui_poll_event(&ev))
			{
				if (ev.type == SLUI_EVENT_RESIZE)
					LayoutLocked();
				else if (ev.type == SLUI_EVENT_PIXELS)
				{
					s_pixels_ready = ev.value > 0 && ev.value2 > 0;
					SendFrameLocked();
				}
			}
			if (s_body_w && s_pixels_ready)
				break;
		}
		slui_wait(10, nullptr, 0);
	}
	if (!s_body_w)
	{
		s_body_w = 640;
		s_body_h = 480;
	}
	HOSTLOG("the window: {}x{}", s_body_w, s_body_h);

	if (!InitializeConfig())
	{
		std::lock_guard lock(s_slui_mutex);
		slui_begin_frame();
		slui_rect(0, 0, s_body_w, s_body_h, 18, 20, 30);
		slui_label(20, 20, slui_text("noconfig.title"), 240, 120, 100);
		slui_end_frame();
		for (;;)
			slui_wait(SLUI_WAIT_FOREVER, nullptr, 0); // the reason stays in the window until it is closed
	}

	if (s_selftest_bios)
		UseStickBIOS();

	if (peos_channel_create(s_wake) < 0)
		s_wake[0] = s_wake[1] = -1;
	{
		std::lock_guard lock(s_slui_mutex);
		slui_gamepad_listen(1);
	}

	s_cpu_thread.SetStackSize(VMManager::EMU_THREAD_STACK_SIZE);
	if (!s_cpu_thread.Start(CPUThreadMain))
	{
		HOSTLOG("the CPU thread was not created");
		return 1;
	}

	SelfTest selftest;
	BiosSelfTest bios_selftest;
	u32 timeout = s_selftest ? 250 : SLUI_WAIT_FOREVER;
	while (!s_quit.load())
	{
		peos_wait_item_t wake = {static_cast<int32_t>(s_wake[0]), PEOS_WAIT_READ, 0};
		const int something = slui_wait(timeout, s_wake[0] >= 0 ? &wake : nullptr, s_wake[0] >= 0 ? 1 : 0);
		if (something && (wake.revents & PEOS_WAIT_READ))
		{
			char buf[PEOS_CHANNEL_MSG_MAX];
			peos_channel_msg_t m;
			do
			{
				m = {};
				m.data = buf;
				m.len = sizeof(buf);
			} while (peos_channel_recv(s_wake[0], &m, PEOS_CHANNEL_NONBLOCK) >= 0);
		}
		else if (something)
		{
			s_main_event_wakes++;
			if (s_selftest_say_events > 0)
				HOSTLOG("selftest: idle: woken ({})", something);
		}
		PumpEvents();
		if (s_selftest_bios)
			timeout = bios_selftest.Step();
		else if (s_selftest)
			timeout = selftest.Step();

		// While a game runs, a line every 10 s in the log (the kernel's, on
		// the test sticks' PEOSLOG): how fast it went and what the threads
		// did, so a slowdown seen on a real machine has numbers (the MacBook,
		// 2026-11-29). Nothing while no game runs.
		static u64 s_perf_last;
		static u64 s_perf_frames;
		const u64 tnow = peos_time_ns();
		if (VMManager::HasValidVM() && VMManager::GetState() == VMState::Running)
		{
			if (s_perf_last == 0)
				s_perf_last = tnow;
			else if (tnow - s_perf_last >= 10'000'000'000ull)
			{
				const u64 frames = PerformanceMetrics::GetFrameNumber();
				PerfWindow w;
				{
					std::lock_guard lock(s_perf_mutex);
					w = s_perf_window;
					s_perf_window = {};
				}
				const double n = w.samples ? w.samples : 1;
				const double secs = (tnow - s_perf_last) / 1e9;
				HOSTLOG("perf: {:.1f} s: {} frames ({:.1f} a second), slowest frame {:.0f} ms, {} of {} half seconds under 40 fps; "
						"EE {:.0f}%, GS {:.0f}%, VU {:.0f}%, GPU {:.0f}%; code switches {}",
					secs, frames - s_perf_frames, (frames - s_perf_frames) / secs, w.worst_ms, w.slow, w.samples,
					w.ee / n, w.gs / n, w.vu / n, w.gpu / n, CodeWX::SwitchCount());
				s_perf_last = tnow;
				s_perf_frames = frames;
			}
			if (!s_selftest)
				timeout = 10000;
		}
		else
		{
			s_perf_last = 0;
			if (!s_selftest)
				timeout = SLUI_WAIT_FOREVER;
		}
	}

	HOSTLOG("closing");
	StopCPUThread();
	s_cpu_thread.Join();
	s_game_list_cancel.store(true);
	if (s_game_list_thread.joinable())
		s_game_list_thread.join();
	HOSTLOG("closed");
	std::fflush(stdout);
	peos_exit(0);
	return 0;
}

// ---- Host:: (pcsx2/Host.h and friends) ----

void Host::RunOnCPUThread(std::function<void()> function, bool block /* = false */)
{
	if (block && IsOnCPUThread())
	{
		function();
		return;
	}
	if (!block)
	{
		{
			std::lock_guard lock(s_cpu_mutex);
			s_cpu_queue.push_back(std::move(function));
		}
		s_cpu_cv.notify_one();
		return;
	}
	std::mutex done_mutex;
	std::condition_variable done_cv;
	bool done = false;
	{
		std::lock_guard lock(s_cpu_mutex);
		s_cpu_queue.push_back([&]() {
			function();
			std::lock_guard dl(done_mutex);
			done = true;
			done_cv.notify_one();
		});
	}
	s_cpu_cv.notify_one();
	std::unique_lock dl(done_mutex);
	done_cv.wait(dl, [&] { return done; });
}

void Host::PumpMessagesOnCPUThread()
{
	DrainCPUQueue();
}

void Host::CommitBaseSettingChanges()
{
	auto lock = Host::GetSettingsLock();
	Error error;
	if (s_base_settings && !s_base_settings->Save(&error))
		HOSTLOG("the settings were not saved: {}", error.GetDescription());
}

void Host::LoadSettings(SettingsInterface& si, std::unique_lock<std::mutex>& lock)
{
}

void Host::CheckForSettingsChanges(const Pcsx2Config& old_config)
{
}

bool Host::RequestResetSettings(bool folders, bool core, bool controllers, bool hotkeys, bool ui)
{
	{
		auto lock = Host::GetSettingsLock();
		VMManager::SetDefaultSettings(*s_base_settings, folders, core, controllers, hotkeys, ui);
		if (core)
			SetPeOSDefaults(*s_base_settings);
	}
	Host::CommitBaseSettingChanges();
	Host::RunOnCPUThread([]() { VMManager::ApplySettings(); });
	return true;
}

void Host::SetDefaultUISettings(SettingsInterface& si)
{
	si.SetBoolValue("UI", "StartFullscreen", true);
}

bool Host::LocaleCircleConfirm()
{
	return false;
}

std::unique_ptr<ProgressCallback> Host::CreateHostProgressCallback()
{
	return ProgressCallback::CreateNullProgressCallback();
}

static void ShowMessage(std::string_view title, std::string_view message)
{
	if (!FullscreenUI::IsInitialized() || !MTGS::IsOpen())
		return;
	MTGS::RunOnGSThread([title = std::string(title), message = std::string(message)]() mutable {
		ImGuiFullscreen::OpenInfoMessageDialog(std::move(title), std::move(message));
	});
	KeepPresenting(2000);
}

void Host::ReportInfoAsync(const std::string_view title, const std::string_view message)
{
	if (!message.empty())
		INFO_LOG("ReportInfoAsync: {}: {}", title, message);
	ShowMessage(title, message);
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
	if (!message.empty())
		ERROR_LOG("ReportErrorAsync: {}: {}", title, message);
	ShowMessage(title, message);
}

void Host::OpenURL(const std::string_view url)
{
	// no browser from here: the address is in the log
	INFO_LOG("OpenURL: {}", url);
}

bool Host::CopyTextToClipboard(const std::string_view text)
{
	std::lock_guard lock(s_slui_mutex);
	slui_clipboard_copy(text.data(), text.size());
	return true;
}

std::string Host::GetTextFromClipboard()
{
	// Starlight answers later (SLUI_EVENT_CLIPBOARD): Caps+S pastes as typed
	// text instead (HandleEventLocked)
	return std::string();
}

void Host::BeginTextInput()
{
}

void Host::EndTextInput()
{
}

std::optional<WindowInfo> Host::GetTopLevelWindowInfo()
{
	return GetWindowInfo();
}

// A controller that comes while pad 1 still has the keyboard's keys gets
// them (Big Picture's "Automatic Mapping", which the user had to find in the
// settings: 2026-11-30), as a console would: plug it in and play. A pad 1
// the user bound to something else is left alone. The CPU thread.
void Host::OnInputDeviceConnected(const std::string_view identifier, const std::string_view device_name)
{
	KeepPresenting(2000);
	if (!identifier.starts_with("SDL-"))
		return;
	bool mapped = false;
	{
		auto lock = Host::GetSettingsLock();
		const std::string cross = s_base_settings->GetStringValue("Pad1", "Cross", "");
		if (!cross.empty() && !cross.starts_with("Keyboard/"))
			return;
		mapped = Pad::MapController(*s_base_settings, 0, InputManager::GetGenericBindingMapping(identifier));
	}
	if (!mapped)
	{
		HOSTLOG("the controller {} ({}): no automatic mapping", identifier, device_name);
		return;
	}
	Host::CommitBaseSettingChanges();
	VMManager::ReloadInputBindings(true);
	HOSTLOG("the controller {} ({}) on pad 1", identifier, device_name);
	MTGS::RunOnGSThread([name = std::string(device_name)]() {
		ImGuiFullscreen::ShowToast(std::string(), fmt::format("Automatic mapping completed for {}.", name)); // PCSX2's own words
	});
}

void Host::OnInputDeviceDisconnected(const InputBindingKey key, const std::string_view identifier)
{
	KeepPresenting(2000);
}

void Host::SetMouseMode(bool relative_mode, bool hide_cursor)
{
	std::lock_guard lock(s_slui_mutex);
	if (hide_cursor == s_cursor_hidden)
		return;
	s_cursor_hidden = hide_cursor;
	slui_pixels_cursor(hide_cursor ? SLUI_CURSOR_NONE : SLUI_CURSOR_ARROW);
}

void Host::SetMouseLock(bool state)
{
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
	return GetWindowInfo();
}

void Host::ReleaseRenderWindow()
{
}

void Host::BeginPresentFrame()
{
}

void Host::RequestResizeHostDisplay(s32 width, s32 height)
{
	// Starlight decides the window's size
}

void Host::OnVMStarting()
{
}

void Host::OnVMStarted()
{
	HOSTLOG("the VM started");
}

void Host::OnVMDestroyed()
{
	HOSTLOG("the VM stopped");
	KeepPresenting(2000);
}

void Host::OnVMPaused()
{
	KeepPresenting(2000);
}

void Host::OnVMResumed()
{
}

void Host::OnGameChanged(const std::string& title, const std::string& elf_override, const std::string& disc_path,
	const std::string& disc_serial, u32 disc_crc, u32 current_crc)
{
}


void Host::OnPerformanceMetricsUpdated()
{
	std::lock_guard lock(s_perf_mutex);
	PerfWindow& w = s_perf_window;
	w.samples++;
	w.ee += PerformanceMetrics::GetCPUThreadUsage();
	w.gs += PerformanceMetrics::GetGSThreadUsage();
	w.vu += PerformanceMetrics::GetVUThreadUsage();
	w.gpu += PerformanceMetrics::GetGPUUsage();
	w.worst_ms = std::max(w.worst_ms, PerformanceMetrics::GetMaximumFrameTime());
	if (PerformanceMetrics::GetFPS() < 40.0f)
		w.slow++;
}

void Host::OnSaveStateLoading(const std::string_view filename)
{
}

void Host::OnSaveStateLoaded(const std::string_view filename, bool was_successful)
{
}

void Host::OnSaveStateSaved(const std::string_view filename)
{
}

void Host::RefreshGameListAsync(bool invalidate_cache)
{
	Host::CancelGameListRefresh();
	s_game_list_cancel.store(false);
	s_game_list_thread = std::thread([invalidate_cache]() {
		Threading::SetNameOfCurrentThread("Game List");
		GameList::Refresh(invalidate_cache);
		KeepPresenting(1000);
	});
}

void Host::CancelGameListRefresh()
{
	s_game_list_cancel.store(true);
	if (s_game_list_thread.joinable())
		s_game_list_thread.join();
}

bool Host::IsFullscreen()
{
	return true;
}

void Host::SetFullscreen(bool enabled)
{
}

void Host::OnCaptureStarted(const std::string& filename)
{
}

void Host::OnCaptureStopped()
{
}

void Host::RequestExitApplication(bool allow_confirm)
{
	s_quit.store(true);
	Wake();
}

void Host::RequestExitBigPicture()
{
	// Big Picture is the whole app
	Host::RequestExitApplication(false);
}

void Host::RequestVMShutdown(bool allow_confirm, bool allow_save_state, bool default_save_state)
{
	Host::RunOnCPUThread([save = allow_save_state && default_save_state]() {
		if (!VMManager::HasValidVM())
			return;
		s_save_state_on_shutdown = save;
		VMManager::SetState(VMState::Stopping);
	});
}

void Host::OnAchievementsLoginSuccess(const char* username, u32 points, u32 sc_points, u32 unread_messages)
{
}

void Host::OnAchievementsLoginRequested(Achievements::LoginRequestReason reason)
{
}

void Host::OnAchievementsHardcoreModeChanged(bool enabled)
{
}

void Host::OnAchievementsRefreshed()
{
}

bool Host::InBatchMode()
{
	return false;
}

bool Host::InNoGUIMode()
{
	return false;
}

bool Host::ShouldPreferHostFileSelector()
{
	// Starlight's window: it shows the whole disk, which PCSX2 does not see,
	// and what the user chooses there is what PCSX2 gets (paths= in app.ini
	// has only the sticks, /games and its own settings).
	return true;
}

void Host::OpenHostFileSelectorAsync(std::string_view title, bool select_directory, FileSelectorCallback callback,
	FileSelectorFilters filters, std::string_view initial_directory)
{
	std::string exts; // "*.iso" as ".iso", space apart
	for (const std::string& f : filters)
	{
		const size_t dot = f.find('.');
		if (dot == std::string::npos || f.find('*', dot) != std::string::npos)
		{
			exts.clear(); // every file
			break;
		}
		exts += (exts.empty() ? "" : " ") + f.substr(dot);
	}
	const std::string start(initial_directory);
	FileSelectorCallback before;
	{
		std::lock_guard lock(s_slui_mutex);
		before = std::move(s_file_asked); // one question at a time: the older one ends with nothing
		s_file_asked = std::move(callback);
		if (select_directory)
			slui_ask_folder(PEOS_PATH_READ, start.c_str());
		else
			slui_ask_file(PEOS_PATH_READ, exts.empty() ? nullptr : exts.c_str(), start.c_str());
	}
	if (before)
		before(std::string());
}

int Host::LocaleSensitiveCompare(std::string_view lhs, std::string_view rhs)
{
	const int res = std::strncmp(lhs.data(), rhs.data(), std::min(lhs.size(), rhs.size()));
	if (res != 0)
		return res;
	return lhs.size() > rhs.size() ? 1 : (lhs.size() < rhs.size() ? -1 : 0);
}

s32 Host::Internal::GetTranslatedStringImpl(
	const std::string_view context, const std::string_view msg, char* tbuf, size_t tbuf_space)
{
	// Big Picture in English: PCSX2's translations are Qt's (.ts)
	if (msg.size() > tbuf_space)
		return -1;
	else if (msg.empty())
		return 0;
	std::memcpy(tbuf, msg.data(), msg.size());
	return static_cast<s32>(msg.size());
}

std::string Host::TranslatePluralToString(const char* context, const char* msg, const char* disambiguation, int count)
{
	TinyString count_str = TinyString::from_format("{}", count);
	std::string ret(msg);
	for (;;)
	{
		const std::string::size_type pos = ret.find("%n");
		if (pos == std::string::npos)
			break;
		ret.replace(pos, 2, count_str.view());
	}
	return ret;
}

BEGIN_HOTKEY_LIST(g_host_hotkeys)
END_HOTKEY_LIST()
