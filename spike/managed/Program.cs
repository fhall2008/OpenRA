using System;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;

// Spike stage 2: runs inside the UWP host. Each stage is logged and isolated so one failure
// doesn't hide the next. Returns 42 if every stage passed, otherwise 10 + number of failed stages.
public static class Program
{
	static StreamWriter log;
	static int failures;

	public static void Main() { }

	static void Say(string s) { log?.WriteLine(s); log?.Flush(); }

	static void Stage(string name, Action a)
	{
		try { Say("[stage] " + name); a(); Say("[ok]    " + name); }
		catch (Exception e) { failures++; Say("[FAIL]  " + name + ": " + e.GetType().Name + ": " + e.Message); if (e.InnerException != null) Say("        inner: " + e.InnerException.Message); }
	}

	// ---- raw native bindings (cdecl) used only to prove the libraries work ----
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern IntPtr alcOpenDevice(IntPtr name);
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern IntPtr alcCreateContext(IntPtr dev, IntPtr attrs);
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern int alcMakeContextCurrent(IntPtr ctx);
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern IntPtr alGetString(int param);
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern IntPtr alcGetString(IntPtr dev, int param);
	[DllImport("soft_oal", CallingConvention = CallingConvention.Cdecl)] static extern void alcCloseDevice(IntPtr dev);
	[DllImport("freetype6", CallingConvention = CallingConvention.Cdecl)] static extern int FT_Init_FreeType(out IntPtr lib);
	[DllImport("freetype6", CallingConvention = CallingConvention.Cdecl)] static extern void FT_Library_Version(IntPtr lib, out int major, out int minor, out int patch);
	[DllImport("lua51", CallingConvention = CallingConvention.Cdecl)] static extern IntPtr luaL_newstate();
	[DllImport("lua51", CallingConvention = CallingConvention.Cdecl)] static extern void luaL_openlibs(IntPtr L);
	[DllImport("lua51", CallingConvention = CallingConvention.Cdecl)] static extern int luaL_loadstring(IntPtr L, [MarshalAs(UnmanagedType.LPStr)] string s);
	[DllImport("lua51", CallingConvention = CallingConvention.Cdecl)] static extern int lua_pcall(IntPtr L, int nargs, int nresults, int errfunc);
	[DllImport("lua51", CallingConvention = CallingConvention.Cdecl)] static extern double lua_tonumber(IntPtr L, int idx);

	public static int Run(IntPtr arg, int size)
	{
		var logPath = Marshal.PtrToStringUni(arg);
		try { log = new StreamWriter(logPath, false) { AutoFlush = true }; } catch { }
		var root = AppContext.BaseDirectory;
		Say("Managed host started. Runtime " + RuntimeInformation.FrameworkDescription + ", " + RuntimeInformation.OSDescription + ", " + RuntimeInformation.ProcessArchitecture);
		Say("BaseDirectory " + root);

		Stage("JIT sanity (LINQ)", () => { if (Enumerable.Range(1, 8).Sum() != 36) throw new Exception("bad sum"); });

		Stage("Load OpenRA.Game and enumerate types", () =>
		{
			var asm = typeof(OpenRA.Game).Assembly;
			Say("  " + asm.GetName());
			Say("  types: " + asm.GetTypes().Length);
		});

		Stage("Load OpenRA.Platforms.Default", () =>
		{
			var asm = Assembly.LoadFrom(Path.Combine(root, "OpenRA.Platforms.Default.dll"));
			Say("  types: " + asm.GetTypes().Length);
		});

		foreach (var lib in new[] { "soft_oal", "freetype6", "lua51", "libEGL", "libGLESv2" })
			Stage("NativeLibrary.Load " + lib, () =>
			{
				var h = NativeLibrary.Load(Path.Combine(root, lib + ".dll"));
				Say("  handle 0x" + h.ToInt64().ToString("x"));
			});

		Stage("OpenAL open device + context", () =>
		{
			var dev = alcOpenDevice(IntPtr.Zero);
			if (dev == IntPtr.Zero) throw new Exception("alcOpenDevice returned null (no audio device in sandbox?)");
			Say("  AL device: " + Marshal.PtrToStringAnsi(alcGetString(dev, 0x1005 /*ALC_DEVICE_SPECIFIER*/)));
			var ctx = alcCreateContext(dev, IntPtr.Zero);
			if (ctx == IntPtr.Zero || alcMakeContextCurrent(ctx) == 0) throw new Exception("could not create/make current AL context");
			Say("  AL_VERSION: " + Marshal.PtrToStringAnsi(alGetString(0xB002)));
			Say("  AL_RENDERER: " + Marshal.PtrToStringAnsi(alGetString(0xB003)));
			alcMakeContextCurrent(IntPtr.Zero);
			alcCloseDevice(dev);
		});

		Stage("FreeType init", () =>
		{
			if (FT_Init_FreeType(out var lib) != 0) throw new Exception("FT_Init_FreeType failed");
			FT_Library_Version(lib, out var a, out var b, out var c);
			Say("  FreeType " + a + "." + b + "." + c);
		});

		Stage("Lua state + script", () =>
		{
			var L = luaL_newstate();
			if (L == IntPtr.Zero) throw new Exception("luaL_newstate failed");
			luaL_openlibs(L);
			if (luaL_loadstring(L, "return 6*7") != 0 || lua_pcall(L, 0, 1, 0) != 0) throw new Exception("lua script failed");
			var v = lua_tonumber(L, -1);
			Say("  lua says " + v);
			if (v != 42) throw new Exception("wrong answer");
		});

		Say(failures == 0 ? "ALL STAGES PASSED" : failures + " STAGE(S) FAILED");
		try { log?.Dispose(); } catch { }
		return failures == 0 ? 42 : 10 + failures;
	}

	// Stage 3: run the real game on the UWP UI thread. Called after Run(); blocks until the game exits.
	public static int RunGame(IntPtr arg, int size)
	{
		var localState = Marshal.PtrToStringUni(arg, size);
		var errPath = Path.Combine(localState, "game-error.txt");
		void Fail(string what, Exception e)
		{
			try { File.AppendAllText(errPath, what + "\n" + e + "\n\n"); } catch { }
		}

		AppDomain.CurrentDomain.UnhandledException += (_, e) => Fail("UnhandledException", e.ExceptionObject as Exception);

		try
		{
			File.WriteAllText(errPath, "RunGame started " + DateTime.Now + "\n");
			try
			{
				var cw = new StreamWriter(Path.Combine(localState, "console.txt"), false) { AutoFlush = true };
				Console.SetOut(cw);
				Console.SetError(cw);
			}
			catch { }
			var hb = new System.Threading.Thread(() =>
			{
				var n = 0;
				var path = Path.Combine(localState, "heartbeat.txt");
				try { File.WriteAllText(path, ""); } catch { }
				while (true)
				{
					try
					{
						var gc = GC.GetGCMemoryInfo();
						File.AppendAllText(path, "alive " + (++n) + " " + DateTime.Now.ToString("HH:mm:ss") +
							" managed=" + (GC.GetTotalMemory(false) >> 20) + "MB workingSet=" + (Environment.WorkingSet >> 20) +
							"MB heapCommitted=" + (gc.TotalCommittedBytes >> 20) + "MB gen2=" + GC.CollectionCount(2) + "\n");
					}
					catch { }
					System.Threading.Thread.Sleep(2000);
				}
			}) { IsBackground = true };
			hb.Start();
			var support = Path.Combine(localState, "OpenRA") + Path.DirectorySeparatorChar;
			Directory.CreateDirectory(support);
			OpenRA.Platform.OverrideSupportDir(support);

			var settings = Path.Combine(support, "settings.yaml");
			if (!File.Exists(settings))
				File.WriteAllText(settings, "Graphics:\n\tMode: PseudoFullscreen\n\tDisableHardwareCursors: True\n");

			Environment.CurrentDirectory = AppContext.BaseDirectory;
			var status = OpenRA.Game.InitializeAndRun(new[] { "Game.Mod=ra" });
			File.AppendAllText(errPath, "Game exited with " + status + "\n");
			return (int)status;
		}
		catch (Exception e)
		{
			Fail("RunGame exception", e);
			return -1;
		}
	}
}
