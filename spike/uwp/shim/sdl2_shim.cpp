// Minimal SDL2 ABI shim for UWP / Xbox.
//
// OpenRA's SDL2-CS binding P/Invokes a small subset of SDL2 (about 45 functions). This DLL exports
// exactly those functions, implemented on top of the UWP CoreWindow, ANGLE (EGL / GLES 3) and
// Windows.Gaming.Input. It must be loaded on the UWP UI thread's process; SDL_CreateWindow must be
// called from the UI thread (the thread that owns the CoreWindow), and SDL_PollEvent from that same
// thread so that it can pump the window's dispatcher.

#define GL_GLEXT_PROTOTYPES 1
#define GL_GLES_PROTOTYPES 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Devices.Input.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <condition_variable>
#include <cmath>
#include <cstdarg>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

using namespace winrt;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::System;

#define SDLCALL __cdecl
#define SDL_EXPORT extern "C" __declspec(dllexport)

// ---------------------------------------------------------------------------------------------
// SDL ABI types (must match SDL2 2.x headers / SDL2-CS layouts)
// ---------------------------------------------------------------------------------------------
enum : uint32_t
{
	SDL_QUIT = 0x100, SDL_WINDOWEVENT = 0x200,
	SDL_KEYDOWN = 0x300, SDL_KEYUP = 0x301, SDL_TEXTINPUT = 0x303,
	SDL_MOUSEMOTION = 0x400, SDL_MOUSEBUTTONDOWN = 0x401, SDL_MOUSEBUTTONUP = 0x402, SDL_MOUSEWHEEL = 0x403
};

enum : uint8_t
{
	SDL_WINDOWEVENT_SHOWN = 1, SDL_WINDOWEVENT_HIDDEN = 2, SDL_WINDOWEVENT_EXPOSED = 3, SDL_WINDOWEVENT_RESIZED = 5,
	SDL_WINDOWEVENT_SIZE_CHANGED = 6, SDL_WINDOWEVENT_MINIMIZED = 7, SDL_WINDOWEVENT_RESTORED = 9,
	SDL_WINDOWEVENT_FOCUS_GAINED = 12, SDL_WINDOWEVENT_FOCUS_LOST = 13, SDL_WINDOWEVENT_CLOSE = 14
};

enum { SDL_WINDOW_HIDDEN = 0x8 };

enum
{
	SDL_GL_RED_SIZE = 0, SDL_GL_GREEN_SIZE, SDL_GL_BLUE_SIZE, SDL_GL_ALPHA_SIZE, SDL_GL_BUFFER_SIZE, SDL_GL_DOUBLEBUFFER,
	SDL_GL_DEPTH_SIZE, SDL_GL_STENCIL_SIZE, SDL_GL_ACCUM_RED_SIZE, SDL_GL_ACCUM_GREEN_SIZE, SDL_GL_ACCUM_BLUE_SIZE,
	SDL_GL_ACCUM_ALPHA_SIZE, SDL_GL_STEREO, SDL_GL_MULTISAMPLEBUFFERS, SDL_GL_MULTISAMPLESAMPLES, SDL_GL_ACCELERATED_VISUAL,
	SDL_GL_RETAINED_BACKING, SDL_GL_CONTEXT_MAJOR_VERSION, SDL_GL_CONTEXT_MINOR_VERSION, SDL_GL_CONTEXT_EGL,
	SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_PROFILE_MASK
};

enum { SDL_GL_CONTEXT_PROFILE_CORE = 1, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY = 2, SDL_GL_CONTEXT_PROFILE_ES = 4 };

struct SDL_Keysym { int32_t scancode; int32_t sym; uint16_t mod; uint32_t unused; };

#pragma pack(push, 1)
struct SDL_Event
{
	union
	{
		uint32_t type;
		struct { uint32_t type, timestamp, windowID; uint8_t event, pad1, pad2, pad3; int32_t data1, data2; } window;
		struct { uint32_t type, timestamp, windowID; uint8_t state, repeat, pad2, pad3; SDL_Keysym keysym; } key;
		struct { uint32_t type, timestamp, windowID; char text[32]; } text;
		struct { uint32_t type, timestamp, windowID, which, state; int32_t x, y, xrel, yrel; } motion;
		struct { uint32_t type, timestamp, windowID, which; uint8_t button, state, clicks, pad; int32_t x, y; } button;
		struct { uint32_t type, timestamp, windowID, which; int32_t x, y; uint32_t direction; } wheel;
		uint8_t padding[56];
	};
};
#pragma pack(pop)
static_assert(sizeof(SDL_Event) == 56, "SDL_Event must be 56 bytes");

struct SDL_DisplayMode { uint32_t format; int32_t w, h, refresh_rate; void* driverdata; };
struct SDL_version { uint8_t major, minor, patch; };

// ---------------------------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------------------------
namespace
{
	std::mutex g_lock;
	std::deque<SDL_Event> g_events;
	thread_local std::string t_error;

	std::map<int, int> g_glAttr;
	std::string g_clipboard;
	uint16_t g_mod = 0;
	int g_mx = 0, g_my = 0;
	uint32_t g_buttons = 0;
	std::thread::id g_uiThread;
	bool g_handlersRegistered = false;
	float g_scale = 1.0f;
	int g_pixelW = 1920, g_pixelH = 1080;
	bool g_cursorVisible = true;
	std::atomic<unsigned> g_cPtrMove{0}, g_cPtrBtn{0}, g_cKey{0}, g_cChar{0}, g_cWheel{0}, g_cAct{0};

	EGLDisplay g_dpy = EGL_NO_DISPLAY;

	struct Window
	{
		bool hidden = false;
		bool real = false;
		EGLSurface surface = EGL_NO_SURFACE;
		EGLConfig config = nullptr;
		uint32_t id = 0;
	};
	uint32_t g_nextWindowId = 1;
	Window* g_mainWindow = nullptr;
	CoreWindow g_coreWindow{ nullptr };
	CoreDispatcher g_dispatcher{ nullptr };

	FILE* g_logf = nullptr;
	std::mutex g_logLock;
	void Logf(const char* fmt, ...)
	{
		std::lock_guard<std::mutex> l(g_logLock);
		if (!g_logf)
		{
			try
			{
				std::wstring p = std::wstring(Windows::Storage::ApplicationData::Current().LocalFolder().Path().c_str()) + L"\\shim-log.txt";
				g_logf = _wfopen(p.c_str(), L"w");
			}
			catch (...) {}
		}
		if (!g_logf) return;
		fprintf(g_logf, "[%llu] ", (unsigned long long)GetTickCount64());
		va_list ap; va_start(ap, fmt); vfprintf(g_logf, fmt, ap); va_end(ap);
		fputc('\n', g_logf); fflush(g_logf);
	}

	void SetError(const std::string& s) { t_error = s; Logf("SetError: %s", s.c_str()); }

	uint32_t Now() { return (uint32_t)GetTickCount64(); }

	// Run f on the UI thread and wait for it. The game runs on its own thread; anything that touches the
	// CoreWindow (surface creation, title, cursor) has to be marshalled to the UI thread, which must keep pumping.
	template <class F> void RunOnUi(F f)
	{
		if (!g_dispatcher || std::this_thread::get_id() == g_uiThread) { f(); return; }
		std::mutex m; std::condition_variable cv; bool done = false;
		g_dispatcher.RunAsync(CoreDispatcherPriority::Normal, [&]
		{
			try { f(); } catch (...) {}
			std::lock_guard<std::mutex> l(m); done = true; cv.notify_all();
		});
		std::unique_lock<std::mutex> l(m);
		cv.wait(l, [&] { return done; });
	}

	void Push(const SDL_Event& e)
	{
		std::lock_guard<std::mutex> l(g_lock);
		g_events.push_back(e);
	}

	void PushWindowEvent(uint8_t ev, int d1 = 0, int d2 = 0)
	{
		SDL_Event e{};
		e.window.type = SDL_WINDOWEVENT;
		e.window.timestamp = Now();
		e.window.windowID = g_mainWindow ? g_mainWindow->id : 1;
		e.window.event = ev;
		e.window.data1 = d1;
		e.window.data2 = d2;
		Push(e);
	}

	void UpdateMetrics()
	{
		// CoreWindow / DisplayInformation may only be used on the UI thread; other threads use the cached values.
		if (!g_coreWindow || std::this_thread::get_id() != g_uiThread) return;
		try
		{
			float scale = 1.0f;
			try { scale = (float)Windows::Graphics::Display::DisplayInformation::GetForCurrentView().RawPixelsPerViewPixel(); } catch (...) {}
			if (scale <= 0) scale = 1.0f;
			g_scale = scale;
			auto b = g_coreWindow.Bounds();
			g_pixelW = (int)(b.Width * scale + 0.5f);
			g_pixelH = (int)(b.Height * scale + 0.5f);
		}
		catch (...) {}
	}

	// ---- key mapping: UWP VirtualKey -> SDL keycode ----
	const int32_t SC = 1 << 30;

	int32_t MapKey(VirtualKey vk, uint16_t* modBit)
	{
		int v = (int)vk;
		*modBit = 0;
		if (v >= 0x41 && v <= 0x5A) return 'a' + (v - 0x41);
		if (v >= 0x30 && v <= 0x39) return '0' + (v - 0x30);
		if (v >= 0x70 && v <= 0x7B) return SC | (58 + (v - 0x70));   // F1-F12
		if (v >= 0x60 && v <= 0x69) return v == 0x60 ? (SC | 98) : (SC | (89 + (v - 0x61))); // keypad 0-9
		switch (v)
		{
		case 0x20: return ' ';
		case 0x0D: return '\r';
		case 0x1B: return 27;
		case 0x08: return 8;
		case 0x09: return 9;
		case 0x2E: return 127;
		case 0x27: return SC | 79;  // right
		case 0x25: return SC | 80;  // left
		case 0x28: return SC | 81;  // down
		case 0x26: return SC | 82;  // up
		case 0x2D: return SC | 73;  // insert
		case 0x24: return SC | 74;  // home
		case 0x21: return SC | 75;  // page up
		case 0x23: return SC | 77;  // end
		case 0x22: return SC | 78;  // page down
		case 0x14: return SC | 57;  // caps lock
		case 0x13: return SC | 72;  // pause
		case 0x91: return SC | 71;  // scroll lock
		case 0x2C: return SC | 70;  // print screen
		case 0xA0: *modBit = 0x0001; return SC | 225; // left shift
		case 0xA1: *modBit = 0x0002; return SC | 229; // right shift
		case 0x10: *modBit = 0x0001; return SC | 225; // shift (generic)
		case 0xA2: *modBit = 0x0040; return SC | 224; // left ctrl
		case 0xA3: *modBit = 0x0080; return SC | 228; // right ctrl
		case 0x11: *modBit = 0x0040; return SC | 224; // ctrl (generic)
		case 0xA4: *modBit = 0x0100; return SC | 226; // left alt
		case 0xA5: *modBit = 0x0200; return SC | 230; // right alt
		case 0x12: *modBit = 0x0100; return SC | 226; // alt (generic)
		case 0x5B: *modBit = 0x0400; return SC | 227; // left gui
		case 0x5C: *modBit = 0x0800; return SC | 231; // right gui
		case 0xBA: return ';';
		case 0xBB: return '=';
		case 0xBC: return ',';
		case 0xBD: return '-';
		case 0xBE: return '.';
		case 0xBF: return '/';
		case 0xC0: return '`';
		case 0xDB: return '[';
		case 0xDC: return '\\';
		case 0xDD: return ']';
		case 0xDE: return '\'';
		case 0x6A: return SC | 85;  // keypad *
		case 0x6B: return SC | 87;  // keypad +
		case 0x6D: return SC | 86;  // keypad -
		case 0x6E: return SC | 99;  // keypad .
		case 0x6F: return SC | 84;  // keypad /
		}
		return 0; // unknown, including gamepad virtual keys
	}

	void PushKey(int32_t sym, bool down, bool repeat)
	{
		SDL_Event e{};
		e.key.type = down ? SDL_KEYDOWN : SDL_KEYUP;
		e.key.timestamp = Now();
		e.key.windowID = g_mainWindow ? g_mainWindow->id : 1;
		e.key.state = down ? 1 : 0;
		e.key.repeat = repeat ? 1 : 0;
		e.key.keysym.scancode = 0;
		e.key.keysym.sym = sym;
		e.key.keysym.mod = g_mod;
		Push(e);
	}

	void OnKey(VirtualKey vk, bool down, bool repeat)
	{
		uint16_t modBit = 0;
		auto sym = MapKey(vk, &modBit);
		if (sym == 0) return;
		if (modBit) { if (down) g_mod |= modBit; else g_mod &= ~modBit; }
		PushKey(sym, down, repeat);
	}

	void PushText(uint32_t cp)
	{
		if (cp < 32 || cp == 127) return;
		SDL_Event e{};
		e.text.type = SDL_TEXTINPUT;
		e.text.timestamp = Now();
		e.text.windowID = g_mainWindow ? g_mainWindow->id : 1;
		char* o = e.text.text;
		if (cp < 0x80) *o++ = (char)cp;
		else if (cp < 0x800) { *o++ = (char)(0xC0 | (cp >> 6)); *o++ = (char)(0x80 | (cp & 0x3F)); }
		else if (cp < 0x10000) { *o++ = (char)(0xE0 | (cp >> 12)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
		else { *o++ = (char)(0xF0 | (cp >> 18)); *o++ = (char)(0x80 | ((cp >> 12) & 0x3F)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
		Push(e);
	}

	void PushMotion(int x, int y, int xrel, int yrel)
	{
		SDL_Event e{};
		e.motion.type = SDL_MOUSEMOTION;
		e.motion.timestamp = Now();
		e.motion.windowID = g_mainWindow ? g_mainWindow->id : 1;
		e.motion.state = g_buttons;
		e.motion.x = x; e.motion.y = y; e.motion.xrel = xrel; e.motion.yrel = yrel;
		Push(e);
	}

	void PushButton(int button, bool down)
	{
		if (button < 1 || button > 5) return;
		uint32_t bit = 1u << (button - 1);
		if (down) g_buttons |= bit; else g_buttons &= ~bit;
		SDL_Event e{};
		e.button.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
		e.button.timestamp = Now();
		e.button.windowID = g_mainWindow ? g_mainWindow->id : 1;
		e.button.button = (uint8_t)button;
		e.button.state = down ? 1 : 0;
		e.button.clicks = 1;
		e.button.x = g_mx; e.button.y = g_my;
		Push(e);
	}

	void PushWheel(int y)
	{
		SDL_Event e{};
		e.wheel.type = SDL_MOUSEWHEEL;
		e.wheel.timestamp = Now();
		e.wheel.windowID = g_mainWindow ? g_mainWindow->id : 1;
		e.wheel.x = 0; e.wheel.y = y;
		Push(e);
	}

	void OnPointer(Windows::UI::Core::PointerEventArgs const& a)
	{
		auto pt = a.CurrentPoint();
		auto pos = pt.Position();
		int x = (int)(pos.X * g_scale), y = (int)(pos.Y * g_scale);
		g_mx = x; g_my = y;
	}

	int ButtonFromKind(Windows::UI::Input::PointerUpdateKind k, bool* down)
	{
		using K = Windows::UI::Input::PointerUpdateKind;
		*down = true;
		switch (k)
		{
		case K::LeftButtonPressed: return 1;
		case K::MiddleButtonPressed: return 2;
		case K::RightButtonPressed: return 3;
		case K::XButton1Pressed: return 4;
		case K::XButton2Pressed: return 5;
		case K::LeftButtonReleased: *down = false; return 1;
		case K::MiddleButtonReleased: *down = false; return 2;
		case K::RightButtonReleased: *down = false; return 3;
		case K::XButton1Released: *down = false; return 4;
		case K::XButton2Released: *down = false; return 5;
		default: return 0;
		}
	}

	void RegisterHandlers(CoreWindow const& w)
	{
		if (g_handlersRegistered) return;
		g_handlersRegistered = true;

		w.PointerMoved([](auto&&, Windows::UI::Core::PointerEventArgs const& a)
		{
			int ox = g_mx, oy = g_my;
			OnPointer(a);
			if (++g_cPtrMove <= 5) Logf("INPUT pointer move dev=%d pos=%d,%d", (int)a.CurrentPoint().PointerDevice().PointerDeviceType(), g_mx, g_my);
			PushMotion(g_mx, g_my, g_mx - ox, g_my - oy);
		});
		w.PointerPressed([](auto&&, Windows::UI::Core::PointerEventArgs const& a)
		{
			OnPointer(a);
			bool down; int b = ButtonFromKind(a.CurrentPoint().Properties().PointerUpdateKind(), &down);
			if (++g_cPtrBtn <= 10) Logf("INPUT pointer pressed button=%d", b);
			if (b) PushButton(b, true);
			a.Handled(true);
		});
		w.PointerReleased([](auto&&, Windows::UI::Core::PointerEventArgs const& a)
		{
			OnPointer(a);
			bool down; int b = ButtonFromKind(a.CurrentPoint().Properties().PointerUpdateKind(), &down);
			if (b) PushButton(b, false);
			a.Handled(true);
		});
		w.PointerWheelChanged([](auto&&, Windows::UI::Core::PointerEventArgs const& a)
		{
			OnPointer(a);
			int delta = a.CurrentPoint().Properties().MouseWheelDelta();
			int notches = delta / 120;
			if (notches == 0) notches = delta > 0 ? 1 : -1;
			PushWheel(notches);
			a.Handled(true);
		});
		w.KeyDown([](auto&&, KeyEventArgs const& a)
		{
			if (++g_cKey <= 20) Logf("INPUT key down vk=0x%x", (unsigned)a.VirtualKey());
			OnKey(a.VirtualKey(), true, a.KeyStatus().WasKeyDown);
			a.Handled(true);
		});
		w.KeyUp([](auto&&, KeyEventArgs const& a)
		{
			OnKey(a.VirtualKey(), false, false);
			a.Handled(true);
		});
		w.CharacterReceived([](auto&&, CharacterReceivedEventArgs const& a)
		{
			if (++g_cChar <= 10) Logf("INPUT char 0x%x", (unsigned)a.KeyCode());
			PushText(a.KeyCode());
		});
		w.SizeChanged([](auto&&, WindowSizeChangedEventArgs const&)
		{
			UpdateMetrics();
			PushWindowEvent(SDL_WINDOWEVENT_RESIZED, g_pixelW, g_pixelH);
			PushWindowEvent(SDL_WINDOWEVENT_SIZE_CHANGED, g_pixelW, g_pixelH);
		});
		w.Activated([](auto&&, WindowActivatedEventArgs const& a)
		{
			Logf("INPUT activated state=%d", (int)a.WindowActivationState());
			PushWindowEvent(a.WindowActivationState() == CoreWindowActivationState::Deactivated
				? SDL_WINDOWEVENT_FOCUS_LOST : SDL_WINDOWEVENT_FOCUS_GAINED);
		});
		w.VisibilityChanged([](auto&&, VisibilityChangedEventArgs const& a)
		{
			if (a.Visible()) { PushWindowEvent(SDL_WINDOWEVENT_SHOWN); PushWindowEvent(SDL_WINDOWEVENT_EXPOSED); }
			else PushWindowEvent(SDL_WINDOWEVENT_HIDDEN);
		});
		w.Closed([](auto&&, CoreWindowEventArgs const&)
		{
			SDL_Event e{}; e.type = SDL_QUIT; Push(e);
		});
	}

	// ---- gamepad -> mouse / keyboard emulation (first-pass controls) ----
	struct PadState { uint32_t buttons = 0; bool up = false, down = false, left = false, right = false; bool lt = false, rt = false; };
	PadState g_pad;
	LARGE_INTEGER g_lastPoll{};

	void PadKey(bool& cur, bool now, int32_t sym)
	{
		if (cur != now) { cur = now; PushKey(sym, now, false); }
	}

	void PollGamepad()
	{
		using namespace Windows::Gaming::Input;
		try
		{
			auto pads = Gamepad::Gamepads();
			if (pads.Size() == 0) return;
			auto r = pads.GetAt(0).GetCurrentReading();

			LARGE_INTEGER now, freq;
			QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
			double dt = g_lastPoll.QuadPart ? (double)(now.QuadPart - g_lastPoll.QuadPart) / (double)freq.QuadPart : 0.0;
			g_lastPoll = now;
			if (dt > 0.1) dt = 0.1;

			// Left stick moves the cursor.
			const double dead = 0.18;
			double lx = r.LeftThumbstickX, ly = r.LeftThumbstickY;
			if (std::abs(lx) < dead) lx = 0;
			if (std::abs(ly) < dead) ly = 0;
			if (lx != 0 || ly != 0)
			{
				const double speed = 900.0; // pixels per second at full deflection
				int nx = g_mx + (int)(lx * speed * dt), ny = g_my - (int)(ly * speed * dt);
				if (nx < 0) nx = 0; if (ny < 0) ny = 0;
				if (nx >= g_pixelW) nx = g_pixelW - 1; if (ny >= g_pixelH) ny = g_pixelH - 1;
				if (nx != g_mx || ny != g_my) { int ox = g_mx, oy = g_my; g_mx = nx; g_my = ny; PushMotion(nx, ny, nx - ox, ny - oy); }
			}

			auto b = (uint32_t)r.Buttons;
			auto pressed = [&](GamepadButtons m) { return (b & (uint32_t)m) != 0; };
			auto was = [&](GamepadButtons m) { return (g_pad.buttons & (uint32_t)m) != 0; };

			if (pressed(GamepadButtons::A) != was(GamepadButtons::A)) PushButton(1, pressed(GamepadButtons::A));
			if (pressed(GamepadButtons::B) != was(GamepadButtons::B)) PushButton(3, pressed(GamepadButtons::B));
			if (pressed(GamepadButtons::X) != was(GamepadButtons::X)) PushButton(2, pressed(GamepadButtons::X));
			if (pressed(GamepadButtons::Menu) != was(GamepadButtons::Menu)) PushKey(27, pressed(GamepadButtons::Menu), false); // Escape
			if (pressed(GamepadButtons::View) != was(GamepadButtons::View)) PushKey('\r', pressed(GamepadButtons::View), false); // Return
			if (pressed(GamepadButtons::Y) != was(GamepadButtons::Y)) PushKey(' ', pressed(GamepadButtons::Y), false); // Space
			if (pressed(GamepadButtons::LeftShoulder) != was(GamepadButtons::LeftShoulder))
			{
				bool d = pressed(GamepadButtons::LeftShoulder);
				if (d) g_mod |= 0x0001; else g_mod &= ~0x0001;
				PushKey(SC | 225, d, false); // Left Shift
			}
			if (pressed(GamepadButtons::RightShoulder) != was(GamepadButtons::RightShoulder))
			{
				bool d = pressed(GamepadButtons::RightShoulder);
				if (d) g_mod |= 0x0040; else g_mod &= ~0x0040;
				PushKey(SC | 224, d, false); // Left Ctrl
			}
			g_pad.buttons = b;

			// D-pad and right stick scroll the map with the arrow keys.
			double rx = r.RightThumbstickX, ry = r.RightThumbstickY;
			PadKey(g_pad.up, pressed(GamepadButtons::DPadUp) || ry > 0.5, SC | 82);
			PadKey(g_pad.down, pressed(GamepadButtons::DPadDown) || ry < -0.5, SC | 81);
			PadKey(g_pad.left, pressed(GamepadButtons::DPadLeft) || rx < -0.5, SC | 80);
			PadKey(g_pad.right, pressed(GamepadButtons::DPadRight) || rx > 0.5, SC | 79);

			// Triggers zoom (mouse wheel), one step per press.
			bool lt = r.LeftTrigger > 0.6, rt = r.RightTrigger > 0.6;
			if (lt && !g_pad.lt) PushWheel(-1);
			if (rt && !g_pad.rt) PushWheel(1);
			g_pad.lt = lt; g_pad.rt = rt;
		}
		catch (...) {}
	}

	void PumpEvents()
	{
		if (g_dispatcher && std::this_thread::get_id() == g_uiThread)
		{
			try { g_dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent); } catch (...) {}
		}
		PollGamepad();
	}

	// ---- EGL ----
	bool EnsureDisplay()
	{
		if (g_dpy != EGL_NO_DISPLAY) return true;
		auto getPlatformDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
		const EGLint attribs[] = { 0x3203 /*EGL_PLATFORM_ANGLE_TYPE_ANGLE*/, 0x3208 /*..._D3D11_ANGLE*/, EGL_NONE };
		g_dpy = getPlatformDisplay ? getPlatformDisplay(0x3202 /*EGL_PLATFORM_ANGLE_ANGLE*/, EGL_DEFAULT_DISPLAY, attribs) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
		EGLint major = 0, minor = 0;
		if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, &major, &minor))
		{
			g_dpy = EGL_NO_DISPLAY;
			SetError("eglInitialize failed");
			return false;
		}
		return true;
	}

	int Attr(int a, int def) { auto it = g_glAttr.find(a); return it == g_glAttr.end() ? def : it->second; }
}

// ---------------------------------------------------------------------------------------------
// Exports: general
// ---------------------------------------------------------------------------------------------
static LONG CALLBACK CrashLogger(PEXCEPTION_POINTERS ep)
{
	auto code = ep->ExceptionRecord->ExceptionCode;
	if (code == 0xC0000005 || code == 0xC00000FD || code == 0xC0000374 || code == 0xC0000409 || code == 0xC000001D || code == 0xC0000094)
	{
		void* addr = ep->ExceptionRecord->ExceptionAddress;
		HMODULE mod = nullptr;
		wchar_t name[260] = L"?";
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &mod) && mod)
			GetModuleFileNameW(mod, name, 260);
		Logf("CRASH: code=0x%08x addr=%p module=%ls offset=0x%llx thread=%u info0=%llu info1=%llx", (unsigned)code, addr, name,
			(unsigned long long)((uintptr_t)addr - (uintptr_t)mod), (unsigned)GetCurrentThreadId(),
			(unsigned long long)(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
			(unsigned long long)(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static void StartDiagnostics()
{
	static bool started = false;
	if (started) return;
	started = true;
	typedef PVOID(WINAPI* AddVehFn)(ULONG, PVECTORED_EXCEPTION_HANDLER);
	HMODULE kb = LoadLibraryExW(L"kernelbase.dll", nullptr, 0);
	auto addVeh = kb ? (AddVehFn)GetProcAddress(kb, "AddVectoredExceptionHandler") : nullptr;
	if (addVeh) { addVeh(1, CrashLogger); Logf("Crash logger installed"); }
	else Logf("Crash logger unavailable (AddVectoredExceptionHandler not reachable)");
	std::thread([]
	{
		try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
		for (;;)
		{
			try
			{
				auto usage = Windows::System::MemoryManager::AppMemoryUsage();
				auto limit = Windows::System::MemoryManager::AppMemoryUsageLimit();
				Logf("mem usage=%llu MB limit=%llu MB level=%d", (unsigned long long)(usage >> 20), (unsigned long long)(limit >> 20),
					(int)Windows::System::MemoryManager::AppMemoryUsageLevel());
			}
			catch (...) { Logf("mem: query failed"); }
			{
				static unsigned last = 0;
				unsigned tot = g_cPtrMove + g_cPtrBtn + g_cKey + g_cChar;
				if (tot != last) { last = tot; Logf("input totals move=%u btn=%u key=%u char=%u", g_cPtrMove.load(), g_cPtrBtn.load(), g_cKey.load(), g_cChar.load()); }
			}
			Sleep(1000);
		}
	}).detach();
}


// Raw input probes (log only): independent of CoreWindow key/pointer events, to tell whether the OS exposes
// keyboard/mouse input to this app at all.
static void StartInputProbes()
{
	try
	{
		auto md = Windows::Devices::Input::MouseDevice::GetForCurrentView();
		md.MouseMoved([](auto&&, Windows::Devices::Input::MouseEventArgs const& a)
		{
			static std::atomic<unsigned> n{ 0 };
			if (++n <= 5) Logf("PROBE MouseDevice moved dx=%d dy=%d", (int)a.MouseDelta().X, (int)a.MouseDelta().Y);
		});
		Logf("PROBE MouseDevice registered");
	}
	catch (...) { Logf("PROBE MouseDevice unavailable"); }

	std::thread([]
	{
		try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
		static bool prev[256] = {};
		unsigned logged = 0;
		for (;;)
		{
			Sleep(50);
			if (!g_coreWindow) continue;
			RunOnUi([&]
			{
				try
				{
					for (int vk = 1; vk < 255; ++vk)
					{
						if (vk >= 0xC0 && vk <= 0xDA) continue; // skip gamepad virtual keys below
						bool d = (g_coreWindow.GetAsyncKeyState((Windows::System::VirtualKey)vk) & CoreVirtualKeyStates::Down) == CoreVirtualKeyStates::Down;
						if (d != prev[vk])
						{
							prev[vk] = d;
							if (logged++ < 60) Logf("PROBE async key vk=0x%x down=%d", vk, (int)d);
						}
					}
				}
				catch (...) {}
			});
		}
	}).detach();
}

// Called once by the host on the UI thread, before the game thread starts.
SDL_EXPORT void SDLCALL OpenRA_ShimInit()
{
	g_uiThread = std::this_thread::get_id();
	try
	{
		g_coreWindow = CoreWindow::GetForCurrentThread();
		g_dispatcher = g_coreWindow.Dispatcher();
		RegisterHandlers(g_coreWindow);
		UpdateMetrics();
		g_coreWindow.Activate();
		StartInputProbes();
		try
		{
			Logf("Input devices: keyboard=%d mouse=%d touch=%d",
				(int)Windows::Devices::Input::KeyboardCapabilities().KeyboardPresent(),
				(int)Windows::Devices::Input::MouseCapabilities().MousePresent(),
				(int)Windows::Devices::Input::TouchCapabilities().TouchPresent());
		}
		catch (...) { Logf("Input capability query failed"); }
		Logf("OpenRA_ShimInit on UI thread %u: pixel=%dx%d scale=%.2f", (unsigned)GetCurrentThreadId(), g_pixelW, g_pixelH, g_scale);
	}
	catch (...) { Logf("OpenRA_ShimInit failed"); }
}

SDL_EXPORT int SDLCALL SDL_Init(uint32_t f) { StartDiagnostics(); Logf("SDL_Init flags=0x%x", f); return 0; }
SDL_EXPORT void SDLCALL SDL_Quit() {}
SDL_EXPORT const char* SDLCALL SDL_GetError() { return t_error.c_str(); }
SDL_EXPORT void SDLCALL SDL_ClearError() { t_error.clear(); }
SDL_EXPORT int SDLCALL SDL_SetHint(const char*, const char*) { return 1; }
SDL_EXPORT void SDLCALL SDL_GetVersion(SDL_version* v) { if (v) { v->major = 2; v->minor = 30; v->patch = 8; } }
SDL_EXPORT void SDLCALL SDL_free(void* p) { free(p); }

SDL_EXPORT int SDLCALL SDL_OpenURL(const char* url)
{
	try
	{
		std::string s(url ? url : "");
		Windows::Foundation::Uri uri(to_hstring(s));
		Launcher::LaunchUriAsync(uri);
		return 0;
	}
	catch (...) { return -1; }
}

SDL_EXPORT int SDLCALL SDL_SetClipboardText(const char* text) { g_clipboard = text ? text : ""; return 0; }
SDL_EXPORT char* SDLCALL SDL_GetClipboardText()
{
	auto p = (char*)malloc(g_clipboard.size() + 1);
	memcpy(p, g_clipboard.c_str(), g_clipboard.size() + 1);
	return p;
}

// ---------------------------------------------------------------------------------------------
// Exports: video / window
// ---------------------------------------------------------------------------------------------
SDL_EXPORT int SDLCALL SDL_GetNumVideoDisplays() { return 1; }
SDL_EXPORT int SDLCALL SDL_GetWindowDisplayIndex(void*) { return 0; }

SDL_EXPORT int SDLCALL SDL_GetCurrentDisplayMode(int, SDL_DisplayMode* m)
{
	UpdateMetrics();
	if (m) { m->format = 0; m->w = g_pixelW; m->h = g_pixelH; m->refresh_rate = 60; m->driverdata = nullptr; }
	return 0;
}

SDL_EXPORT int SDLCALL SDL_GetDisplayDPI(int, float* ddpi, float* hdpi, float* vdpi)
{
	// All coordinates exposed by this shim are physical pixels, so OpenRA should apply no extra scaling.
	if (ddpi) *ddpi = 96.0f; if (hdpi) *hdpi = 96.0f; if (vdpi) *vdpi = 96.0f;
	return 0;
}

SDL_EXPORT void* SDLCALL SDL_CreateWindow(const char* title, int, int, int w, int h, uint32_t flags)
{
	auto win = new Window();
	win->id = g_nextWindowId++;
	win->hidden = (flags & SDL_WINDOW_HIDDEN) != 0;
	Logf("SDL_CreateWindow id=%u hidden=%d flags=0x%x req=%dx%d", win->id, (int)win->hidden, flags, w, h);

	if (!win->hidden)
	{
		win->real = true;
		if (!g_coreWindow) SetError("Shim not initialised: OpenRA_ShimInit must run on the UI thread first");
		Logf("Main window: coreWindow=%d pixel=%dx%d scale=%.2f", (int)(bool)g_coreWindow, g_pixelW, g_pixelH, g_scale);
		if (title && *title)
		{
			std::string t(title);
			RunOnUi([t] { try { Windows::UI::ViewManagement::ApplicationView::GetForCurrentView().Title(to_hstring(t)); } catch (...) {} });
		}
		g_mainWindow = win;
		PushWindowEvent(SDL_WINDOWEVENT_SHOWN);
		PushWindowEvent(SDL_WINDOWEVENT_FOCUS_GAINED);
	}
	(void)w; (void)h;
	return win;
}

SDL_EXPORT void SDLCALL SDL_DestroyWindow(void* wp)
{
	auto win = (Window*)wp;
	if (!win) return;
	if (win->surface != EGL_NO_SURFACE && g_dpy != EGL_NO_DISPLAY)
	{
		eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		eglDestroySurface(g_dpy, win->surface);
	}
	if (g_mainWindow == win) g_mainWindow = nullptr;
	delete win;
}

SDL_EXPORT void SDLCALL SDL_GetWindowSize(void* wp, int* w, int* h)
{
	auto win = (Window*)wp;
	UpdateMetrics();
	if (win && win->hidden) { if (w) *w = 1; if (h) *h = 1; return; }
	if (w) *w = g_pixelW; if (h) *h = g_pixelH;
}

SDL_EXPORT void SDLCALL SDL_SetWindowTitle(void*, const char* title)
{
	std::string t(title ? title : "");
	RunOnUi([t] { try { Windows::UI::ViewManagement::ApplicationView::GetForCurrentView().Title(to_hstring(t)); } catch (...) {} });
}
SDL_EXPORT void SDLCALL SDL_SetWindowBordered(void*, int) {}
SDL_EXPORT int SDLCALL SDL_SetWindowFullscreen(void*, uint32_t) { return 0; }
SDL_EXPORT void SDLCALL SDL_SetWindowGrab(void*, int) {}
SDL_EXPORT int SDLCALL SDL_GetWindowWMInfo(void*, void*) { return 0; }

// ---------------------------------------------------------------------------------------------
// Exports: GL (ANGLE / EGL, GLES 3.0)
// ---------------------------------------------------------------------------------------------
SDL_EXPORT int SDLCALL SDL_GL_SetAttribute(int attr, int value) { g_glAttr[attr] = value; return 0; }
SDL_EXPORT void SDLCALL SDL_GL_ResetAttributes() { g_glAttr.clear(); }

SDL_EXPORT void* SDLCALL SDL_GL_GetProcAddress(const char* name)
{
	auto p = (void*)eglGetProcAddress(name);
	if (!p)
	{
		static HMODULE gles = LoadLibraryW(L"libGLESv2.dll");
		if (gles) p = (void*)GetProcAddress(gles, name);
	}
	return p;
}

static bool EnsureSurface(Window* win)
{
	if (win->surface != EGL_NO_SURFACE) return true;
	if (win->hidden || !g_coreWindow)
	{
		const EGLint pb[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
		win->surface = eglCreatePbufferSurface(g_dpy, win->config, pb);
	}
	else
	{
		RunOnUi([&] { win->surface = eglCreateWindowSurface(g_dpy, win->config, (EGLNativeWindowType)get_abi(g_coreWindow), nullptr); });
	}
	if (win->surface == EGL_NO_SURFACE)
	{
		char b[96]; snprintf(b, sizeof(b), "EGL surface creation failed (eglError=0x%x, %s)", (unsigned)eglGetError(), win->hidden || !g_coreWindow ? "pbuffer" : "window");
		SetError(b);
		return false;
	}
	return true;
}

SDL_EXPORT void* SDLCALL SDL_GL_CreateContext(void* wp)
{
	auto win = (Window*)wp;
	Logf("SDL_GL_CreateContext win=%p profile=%d major=%d", wp, Attr(SDL_GL_CONTEXT_PROFILE_MASK, 0), Attr(SDL_GL_CONTEXT_MAJOR_VERSION, 0));
	if (!win) { SetError("null window"); return nullptr; }
	if (Attr(SDL_GL_CONTEXT_PROFILE_MASK, 0) == SDL_GL_CONTEXT_PROFILE_CORE)
	{
		SetError("Desktop OpenGL core profile is not available on this platform");
		return nullptr;
	}
	if (!EnsureDisplay()) return nullptr;

	const EGLint cfgAttribs[] = {
		EGL_RED_SIZE, Attr(SDL_GL_RED_SIZE, 8), EGL_GREEN_SIZE, Attr(SDL_GL_GREEN_SIZE, 8), EGL_BLUE_SIZE, Attr(SDL_GL_BLUE_SIZE, 8),
		EGL_ALPHA_SIZE, Attr(SDL_GL_ALPHA_SIZE, 0), EGL_DEPTH_SIZE, Attr(SDL_GL_DEPTH_SIZE, 0), EGL_STENCIL_SIZE, Attr(SDL_GL_STENCIL_SIZE, 0),
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
	EGLConfig cfg; EGLint n = 0;
	if (!eglChooseConfig(g_dpy, cfgAttribs, &cfg, 1, &n) || n < 1) { SetError("eglChooseConfig failed"); return nullptr; }
	win->config = cfg;

	const EGLint ctxAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, Attr(SDL_GL_CONTEXT_MAJOR_VERSION, 3), EGL_NONE };
	auto ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctxAttribs);
	if (ctx == EGL_NO_CONTEXT) { SetError("eglCreateContext failed"); return nullptr; }

	// The window surface must be created here, on the UI thread: OpenRA creates its context on the main
	// thread but binds it on a render thread, and ANGLE cannot create a CoreWindow surface from there.
	if (!EnsureSurface(win)) { eglDestroyContext(g_dpy, ctx); return nullptr; }
	Logf("Context created ctx=%p surface=%p", (void*)ctx, (void*)win->surface);
	return ctx;
}

SDL_EXPORT int SDLCALL SDL_GL_MakeCurrent(void* wp, void* ctx)
{
	auto win = (Window*)wp;
	Logf("SDL_GL_MakeCurrent win=%p ctx=%p thread=%u", wp, ctx, (unsigned)GetCurrentThreadId());
	if (!ctx || !win)
		return eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ? 0 : -1;
	if (!EnsureSurface(win)) return -1;
	if (!eglMakeCurrent(g_dpy, win->surface, win->surface, (EGLContext)ctx)) { SetError("eglMakeCurrent failed"); return -1; }
	return 0;
}

SDL_EXPORT void SDLCALL SDL_GL_DeleteContext(void* ctx)
{
	if (g_dpy == EGL_NO_DISPLAY || !ctx) return;
	eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(g_dpy, (EGLContext)ctx);
}

SDL_EXPORT void SDLCALL SDL_GL_SwapWindow(void* wp)
{
	auto win = (Window*)wp;
	static std::atomic<unsigned> frames{ 0 };
	auto n = ++frames;
	if (n <= 3 || n % 300 == 0) Logf("SwapWindow frame=%u", n);
	if (win && win->surface != EGL_NO_SURFACE) { if (!eglSwapBuffers(g_dpy, win->surface)) Logf("eglSwapBuffers failed 0x%x", (unsigned)eglGetError()); }
}

SDL_EXPORT int SDLCALL SDL_GL_SetSwapInterval(int interval) { return eglSwapInterval(g_dpy, interval) ? 0 : -1; }

SDL_EXPORT void SDLCALL SDL_GL_GetDrawableSize(void* wp, int* w, int* h)
{
	auto win = (Window*)wp;
	EGLint sw = 0, sh = 0;
	if (win && win->surface != EGL_NO_SURFACE && g_dpy != EGL_NO_DISPLAY)
	{
		eglQuerySurface(g_dpy, win->surface, EGL_WIDTH, &sw);
		eglQuerySurface(g_dpy, win->surface, EGL_HEIGHT, &sh);
	}
	if (sw <= 0 || sh <= 0) { UpdateMetrics(); sw = (win && win->hidden) ? 1 : g_pixelW; sh = (win && win->hidden) ? 1 : g_pixelH; }
	if (w) *w = sw; if (h) *h = sh;
}

SDL_EXPORT int SDLCALL SDL_GL_ExtensionSupported(const char* ext)
{
	auto s = (const char*)glGetString(GL_EXTENSIONS);
	if (!s || !ext) return 0;
	std::string all(" "); all += s; all += " ";
	std::string needle(" "); needle += ext; needle += " ";
	return all.find(needle) != std::string::npos ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------
// Exports: events and input
// ---------------------------------------------------------------------------------------------
SDL_EXPORT int SDLCALL SDL_PollEvent(SDL_Event* out)
{
	static std::atomic<unsigned> polls{ 0 };
	auto pn = ++polls;
	if (pn == 1 || pn % 2000 == 0) Logf("SDL_PollEvent poll=%u uiThread=%d", pn, (int)(std::this_thread::get_id() == g_uiThread));
	{
		std::lock_guard<std::mutex> l(g_lock);
		if (!g_events.empty() && out) { *out = g_events.front(); g_events.pop_front(); return 1; }
	}
	PumpEvents();
	std::lock_guard<std::mutex> l(g_lock);
	if (g_events.empty()) return 0;
	if (out) *out = g_events.front();
	g_events.pop_front();
	return 1;
}

SDL_EXPORT uint32_t SDLCALL SDL_GetMouseState(int* x, int* y)
{
	if (x) *x = g_mx; if (y) *y = g_my;
	return g_buttons;
}

SDL_EXPORT void SDLCALL SDL_WarpMouseInWindow(void*, int x, int y) { g_mx = x; g_my = y; } // UWP cannot move the system cursor
SDL_EXPORT int SDLCALL SDL_ShowCursor(int toggle)
{
	// -1 queries, 0 hides, 1 shows. Returns the previous state.
	int prev = g_cursorVisible ? 1 : 0;
	if (toggle == 0 || toggle == 1)
	{
		g_cursorVisible = toggle == 1;
		RunOnUi([]
		{
			try
			{
				if (g_coreWindow)
				{
					if (g_cursorVisible) g_coreWindow.PointerCursor(CoreCursor(CoreCursorType::Arrow, 0));
					/* never hide: Xbox may stop routing mouse input to a window without a cursor */
				}
			}
			catch (...) {}
		});
	}
	return prev;
}

SDL_EXPORT uint32_t SDLCALL SDL_GetModState() { return g_mod; }
SDL_EXPORT void SDLCALL SDL_SetModState(uint32_t m) { g_mod = (uint16_t)m; }

// ---------------------------------------------------------------------------------------------
// Exports: surfaces and cursors (hardware cursors are accepted but not displayed; use OpenRA's
// software cursor via Graphics.DisableHardwareCursors)
// ---------------------------------------------------------------------------------------------
SDL_EXPORT void* SDLCALL SDL_CreateRGBSurface(uint32_t, int w, int h, int, uint32_t, uint32_t, uint32_t, uint32_t)
{
	// SDL_Surface layout (64-bit): flags u32 @0, format* @8, w @16, h @20, pitch @24, pixels* @32 ... total 96+ bytes.
	auto mem = (uint8_t*)calloc(1, 160);
	auto pixels = calloc((size_t)w * h, 4);
	*(int*)(mem + 16) = w;
	*(int*)(mem + 20) = h;
	*(int*)(mem + 24) = w * 4;
	*(void**)(mem + 32) = pixels;
	return mem;
}

SDL_EXPORT void SDLCALL SDL_FreeSurface(void* s)
{
	if (!s) return;
	free(*(void**)((uint8_t*)s + 32));
	free(s);
}

SDL_EXPORT void* SDLCALL SDL_CreateColorCursor(void*, int, int) { return calloc(1, 8); }
SDL_EXPORT void SDLCALL SDL_FreeCursor(void* c) { free(c); }
SDL_EXPORT void SDLCALL SDL_SetCursor(void*) {}
