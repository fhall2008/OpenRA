// OpenRA Xbox feasibility spike.
// 1. Create an ANGLE (GLES -> D3D11) context on the UWP CoreWindow.
// 2. Try to host CoreCLR (coreclr_initialize) from inside the app container and call managed code.
// Screen colour: red = GL failed, blue = GL ok but .NET failed, yellow = .NET ran but some stages failed, green = all stages passed.
// Also writes managed-log.txt (per-stage results from the managed side) next to spike-log.txt.
// A log is written to the app's LocalState\spike-log.txt (readable via Device Portal -> File explorer).

#define GL_GLEXT_PROTOTYPES 1
#define GL_GLES_PROTOTYPES 1
#define EGL_EGLEXT_PROTOTYPES 0
#include <windows.h>
#include <unknwn.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES3/gl3.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <thread>

using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::UI::Core;

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE 0x3208
#endif

static std::ofstream g_log;
static void Log(const std::string& s)
{
	if (g_log.is_open()) { g_log << s << std::endl; g_log.flush(); }
}

static std::string Narrow(const std::wstring& w)
{
	std::string s(w.size(), '?');
	for (size_t i = 0; i < w.size(); i++) s[i] = w[i] < 128 ? (char)w[i] : '?';
	return s;
}

static bool IsManagedAssembly(const std::filesystem::path& p)
{
	std::ifstream f(p, std::ios::binary);
	if (!f) return false;
	IMAGE_DOS_HEADER dos{};
	f.read((char*)&dos, sizeof(dos));
	if (dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
	f.seekg(dos.e_lfanew);
	DWORD sig = 0; f.read((char*)&sig, 4);
	if (sig != IMAGE_NT_SIGNATURE) return false;
	IMAGE_FILE_HEADER fh{}; f.read((char*)&fh, sizeof(fh));
	WORD magic = 0; f.read((char*)&magic, 2);
	f.seekg(-2, std::ios::cur);
	// AnyCPU managed assemblies (OpenRA, Hello) are PE32; framework ones are PE32+.
	if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
	{
		IMAGE_OPTIONAL_HEADER64 oh{}; f.read((char*)&oh, sizeof(oh));
		return oh.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR &&
			oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress != 0;
	}
	if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC)
	{
		IMAGE_OPTIONAL_HEADER32 oh{}; f.read((char*)&oh, sizeof(oh));
		return oh.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR &&
			oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress != 0;
	}
	return false;
}

// ---- CoreCLR hosting (coreclrhost.h signatures) ----
typedef int (__stdcall *coreclr_initialize_ptr)(const char*, const char*, int, const char**, const char**, void**, unsigned int*);
typedef int (__stdcall *coreclr_create_delegate_ptr)(void*, unsigned int, const char*, const char*, const char*, void**);
typedef int (__stdcall *coreclr_shutdown_ptr)(void*, unsigned int);
typedef int (__stdcall *managed_run_ptr)(void*, int);
static bool g_runGame = true;
static void (*g_beforeGame)() = nullptr;

static int TryHostDotnet(const std::filesystem::path& root, const std::filesystem::path& managedLog)
{
	{ std::ifstream bi(root / L"build-info.txt"); std::string line; if (bi && std::getline(bi, line)) Log("BUILD " + line); else Log("BUILD (no build-info.txt)"); }
	auto clrPath = root / L"coreclr.dll";
	Log("Loading " + clrPath.string());

	HMODULE clr = LoadLibraryExW(clrPath.c_str(), nullptr, 0);
	if (!clr)
	{
		Log("LoadLibraryExW failed, error " + std::to_string(GetLastError()));
		clr = LoadPackagedLibrary(L"coreclr.dll", 0);
		if (!clr) { Log("LoadPackagedLibrary failed, error " + std::to_string(GetLastError())); return -1; }
	}
	Log("coreclr.dll loaded");

	auto init = (coreclr_initialize_ptr)GetProcAddress(clr, "coreclr_initialize");
	auto createDelegate = (coreclr_create_delegate_ptr)GetProcAddress(clr, "coreclr_create_delegate");
	auto shutdown = (coreclr_shutdown_ptr)GetProcAddress(clr, "coreclr_shutdown");
	if (!init || !createDelegate || !shutdown) { Log("coreclr exports missing"); return -1; }

	// Trusted platform assemblies = every managed (CLR header present) dll in the package root.
	std::string tpa;
	for (auto& e : std::filesystem::directory_iterator(root))
	{
		auto ext = e.path().extension().wstring();
		if (_wcsicmp(ext.c_str(), L".dll") != 0) continue;
		if (!IsManagedAssembly(e.path())) continue;
		// OpenRA loads mod assemblies itself in its own load context; having them in the
		// default context too would create duplicate types (Mobile/Husk checks fail).
		if (_wcsnicmp(e.path().filename().c_str(), L"OpenRA.Mods.", 12) == 0) continue;
		if (!tpa.empty()) tpa += ";";
		tpa += e.path().string();
	}
	Log("TPA size " + std::to_string(tpa.size()));

	std::string rootStr = root.string();
	std::string baseDir = rootStr;
	if (!baseDir.empty() && baseDir.back() != '\\') baseDir += '\\';
	// No APP_PATHS: it would let the default context probe the package root and find
	// OpenRA.Mods.*.dll, giving mod assemblies a second type identity.
	const char* keys[] = { "TRUSTED_PLATFORM_ASSEMBLIES", "NATIVE_DLL_SEARCH_DIRECTORIES", "APP_CONTEXT_BASE_DIRECTORY" };
	const char* vals[] = { tpa.c_str(), rootStr.c_str(), baseDir.c_str() };

	void* host = nullptr;
	unsigned int domain = 0;
	std::string exe = (root / L"spike.exe").string();
	int hr = init(exe.c_str(), "OpenRASpike", 3, keys, vals, &host, &domain);
	Log("coreclr_initialize hr=0x" + [&]{ std::ostringstream o; o << std::hex << hr; return o.str(); }());
	if (hr < 0) return -1;

	void* fn = nullptr;
	hr = createDelegate(host, domain, "Hello", "Program", "Run", &fn);
	Log("coreclr_create_delegate hr=0x" + [&]{ std::ostringstream o; o << std::hex << hr; return o.str(); }());
	if (hr < 0 || !fn) return -1;

	std::wstring wlog = managedLog.wstring();
	int result = ((managed_run_ptr)fn)((void*)wlog.c_str(), (int)wlog.size());
	Log("Managed Run returned " + std::to_string(result));

	// Stage 3: hand the UI thread to OpenRA. Blocks until the game exits.
	void* gameFn = nullptr;
	hr = createDelegate(host, domain, "Hello", "Program", "RunGame", &gameFn);
	if (hr >= 0 && gameFn && g_runGame)
	{
		std::wstring wdir = managedLog.parent_path().wstring();
		Log("Starting OpenRA (RunGame)");
		int gr = ((managed_run_ptr)gameFn)((void*)wdir.c_str(), (int)wdir.size());
		Log("RunGame returned " + std::to_string(gr));
	}
	else Log("RunGame not started (hr=" + std::to_string(hr) + ")");
	return result;
}

// ---- App ----
struct App;
static App* g_app = nullptr;
struct App : implements<App, IFrameworkViewSource, IFrameworkView>
{
	CoreWindow m_window{ nullptr };
	EGLDisplay m_display = EGL_NO_DISPLAY;
	EGLSurface m_surface = EGL_NO_SURFACE;
	EGLContext m_context = EGL_NO_CONTEXT;
	float m_rgb[3] = { 1.f, 0.f, 0.f };

	IFrameworkView CreateView() { return *this; }
	void Initialize(CoreApplicationView const&) {}
	void Load(hstring const&) {}
	void Uninitialize() {}
	void Run()
	{
		m_window.Activate();
		try { Windows::UI::ViewManagement::ApplicationView::GetForCurrentView().SetDesiredBoundsMode(Windows::UI::ViewManagement::ApplicationViewBoundsMode::UseCoreWindow); } catch (...) {}

		// Quick graphics self-test on the UI thread, then release the window for the SDL shim.
		InitGL();
		g_app = this;
		TeardownGL();

		// Initialise the shim on this (UI) thread so it can own the window's events and surface.
		auto root = std::filesystem::path(std::wstring(Windows::ApplicationModel::Package::Current().InstalledLocation().Path()));
		HMODULE shim = LoadLibraryExW((root / L"SDL2.dll").c_str(), nullptr, 0);
		auto shimInit = shim ? (void (__cdecl*)())GetProcAddress(shim, "OpenRA_ShimInit") : nullptr;
		if (shimInit) shimInit(); else Log("OpenRA_ShimInit not found (SDL2.dll shim missing?)");

		// The game runs on its own thread so this thread stays responsive and keeps pumping window events.
		auto dispatcher = m_window.Dispatcher();
		g_runGame = true;
		std::thread([this, dispatcher]
		{
			init_apartment();
			RunDotnet();
			Log("Game thread finished");
			dispatcher.RunAsync(CoreDispatcherPriority::Normal, [] { CoreApplication::Exit(); });
		}).detach();

		dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessUntilQuit);
	}
	void SetWindow(CoreWindow const& w) { m_window = w; }

	void TeardownGL()
	{
		// The SDL shim creates its own EGL display/surface on the CoreWindow, so release ours first.
		if (m_display == EGL_NO_DISPLAY) return;
		eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (m_surface != EGL_NO_SURFACE) eglDestroySurface(m_display, m_surface);
		if (m_context != EGL_NO_CONTEXT) eglDestroyContext(m_display, m_context);
		eglTerminate(m_display);
		m_display = EGL_NO_DISPLAY; m_surface = EGL_NO_SURFACE; m_context = EGL_NO_CONTEXT;
		Log("Host GL released for OpenRA");
	}

	void InitGL()
	{
		auto getPlatformDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
		const EGLint dispAttribs[] = { EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE, EGL_NONE };
		m_display = getPlatformDisplay ? getPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, dispAttribs) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
		EGLint major = 0, minor = 0;
		if (m_display == EGL_NO_DISPLAY || !eglInitialize(m_display, &major, &minor)) { Log("eglInitialize failed"); m_display = EGL_NO_DISPLAY; return; }
		Log("EGL " + std::to_string(major) + "." + std::to_string(minor));

		const EGLint cfgAttribs[] = { EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
		EGLConfig cfg; EGLint n = 0;
		if (!eglChooseConfig(m_display, cfgAttribs, &cfg, 1, &n) || n < 1) { Log("eglChooseConfig failed (GLES3)"); m_display = EGL_NO_DISPLAY; return; }

		const EGLint ctxAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
		m_context = eglCreateContext(m_display, cfg, EGL_NO_CONTEXT, ctxAttribs);
		m_surface = eglCreateWindowSurface(m_display, cfg, (EGLNativeWindowType)get_abi(m_window), nullptr);
		if (m_context == EGL_NO_CONTEXT || m_surface == EGL_NO_SURFACE || !eglMakeCurrent(m_display, m_surface, m_surface, m_context))
		{ Log("EGL context/surface failed, err 0x" + std::to_string(eglGetError())); m_display = EGL_NO_DISPLAY; return; }

		Log(std::string("GL_RENDERER: ") + (const char*)glGetString(GL_RENDERER));
		Log(std::string("GL_VERSION: ") + (const char*)glGetString(GL_VERSION));
		m_rgb[0] = 0.f; m_rgb[1] = 0.f; m_rgb[2] = 1.f; // blue = GL ok
	}

	void RunDotnet()
	{
		try
		{
			auto root = std::filesystem::path(std::wstring(Windows::ApplicationModel::Package::Current().InstalledLocation().Path()));
			auto local = std::filesystem::path(std::wstring(Windows::Storage::ApplicationData::Current().LocalFolder().Path()));
			int r = TryHostDotnet(root, local / L"managed-log.txt");
			if (r == 42) { m_rgb[0] = 0.f; m_rgb[1] = 1.f; m_rgb[2] = 0.f; Log("RESULT: ALL STAGES OK"); }
			else if (r >= 10) { m_rgb[0] = 1.f; m_rgb[1] = 1.f; m_rgb[2] = 0.f; Log("RESULT: PARTIAL, failed stages = " + std::to_string(r - 10)); }
			else Log("RESULT: .NET FAILED");
		}
		catch (...) { Log("RESULT: exception in .NET host"); }
	}
};

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	init_apartment();
	try
	{
		auto folder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
		g_log.open(std::filesystem::path(std::wstring(folder)) / L"spike-log.txt", std::ios::trunc);
	}
	catch (...) {}
	Log("Spike started");
	CoreApplication::Run(make<App>());
}
