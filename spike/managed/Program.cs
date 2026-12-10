using System;

// Spike: proves the native UWP host can start CoreCLR and call managed code.
public static class Program
{
	public static void Main() { }

	// Called from the UWP host via coreclr_create_delegate. Returns a magic value
	// that depends on JIT working (the generic/LINQ path forces real JIT compilation).
	public static int Run(IntPtr arg, int size)
	{
		var sum = 0;
		foreach (var i in System.Linq.Enumerable.Range(1, 8))
			sum += i;
		return sum + 6; // 36 + 6 = 42
	}
}
