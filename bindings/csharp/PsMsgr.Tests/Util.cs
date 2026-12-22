// SPDX-License-Identifier: Apache-2.0
using System.Diagnostics;
using System.Runtime.InteropServices;

namespace PsMsgr.Tests;

/// <summary>A test that gets its own channel directory.</summary>
public abstract class ChannelTest : IDisposable
{
    protected const string Chan = "chan";

    protected ChannelTest()
    {
        Dir = Directory.CreateTempSubdirectory("psmsgr-cs-").FullName;
    }

    protected string Dir { get; }

    protected string DataPath(string name = Chan) => Path.Combine(Dir, $"psmsgr.{name}.state");

    protected string LockPath(string name = Chan) => Path.Combine(Dir, $"psmsgr.{name}.lock");

    protected StateWriter OpenWriter(uint capacity, uint slotCount = 3, bool recreate = false, bool notify = true, uint payloadType = 0, string name = Chan)
        => StateWriter.Open(name, new StateOptions(capacity)
        {
            SlotCount = slotCount,
            Recreate = recreate,
            Notify = notify,
            PayloadType = payloadType,
            Directory = Dir,
        });

    protected StateReader OpenReader(string name = Chan) => StateReader.Open(name, Dir);

    public virtual void Dispose()
    {
        Directory.Delete(Dir, recursive: true);
        GC.SuppressFinalize(this);
    }

    /// <summary>The generation n publishes after gen: a new channel starts at a random one,
    /// and 0 is skipped on wrap.</summary>
    protected static uint GenAfter(uint gen, int n)
    {
        for (int i = 0; i < n; i++)
            gen = gen == uint.MaxValue ? 1 : gen + 1;
        return gen;
    }

    /// <summary>What tells a replaced file from a reused one: the inode, on Windows the file ID.</summary>
    protected static string FileId(string path) =>
        OperatingSystem.IsWindows() ? WindowsFile.Id(path) : Tools.Run("stat", "-c", "%i", path).Trim();
}

internal static class Tools
{
    public static string Run(string file, params string[] args) => Run(new ProcessStartInfo(file, args));

    public static string Run(ProcessStartInfo psi)
    {
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        using var p = Process.Start(psi)!;
        string stdout = p.StandardOutput.ReadToEnd();
        string stderr = p.StandardError.ReadToEnd();
        p.WaitForExit();
        Assert.True(p.ExitCode == 0, $"{psi.FileName} exited with {p.ExitCode}: {stderr}");
        return stdout;
    }

    public static void SkipWithoutSignals()
    {
        if (OperatingSystem.IsWindows())
            Assert.Skip("Windows has no signals: a wait is never interrupted");
    }

    /// <summary>tests/interop_helper, which the preset built next to <c>$PSMSGR_LIBRARY</c>.
    /// On Windows it finds psmsgr-1.dll through PATH.</summary>
    public static ProcessStartInfo InteropHelper(params string[] args)
    {
        string? library = Environment.GetEnvironmentVariable("PSMSGR_LIBRARY");
        if (string.IsNullOrEmpty(library))
            Assert.Skip("PSMSGR_LIBRARY is not set, so there is no build tree with the C helpers");
        string build = Path.GetDirectoryName(Path.GetFullPath(library))!;
        string path = Path.Combine(build, "tests", OperatingSystem.IsWindows() ? "interop_helper.exe" : "interop_helper");
        Assert.True(File.Exists(path), $"{path} is missing: build the preset that built {library}");
        var psi = new ProcessStartInfo(path, args);
        if (OperatingSystem.IsWindows())
            psi.Environment["PATH"] = build + Path.PathSeparator + Environment.GetEnvironmentVariable("PATH");
        return psi;
    }
}

internal static unsafe class WindowsFile
{
    private const int FileIdInfo = 18;

    public static string Id(string path)
    {
        using var file = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        byte* info = stackalloc byte[24]; // FILE_ID_INFO: the volume serial number, then the file ID
        Assert.True(GetFileInformationByHandleEx(file.DangerousGetHandle(), FileIdInfo, info, 24));
        return Convert.ToHexString(new ReadOnlySpan<byte>(info, 24));
    }

    [DllImport("kernel32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetFileInformationByHandleEx(IntPtr file, int infoClass, byte* info, uint size);
}

/// <summary>A C writer in a child process (tests/interop_helper, interop/README.md) that
/// publishes a <see cref="MotorStatus"/> per sequence and holds the channel until killed.</summary>
public sealed class ChildWriter : IDisposable
{
    private readonly Process _proc;

    public ChildWriter(string dir, params ulong[] sequences)
    {
        // The directory as ".": on Windows the helper takes its arguments in the ANSI code page.
        var psi = Tools.InteropHelper(["write", ".", "chan", "--hold", .. sequences.Select(s => s.ToString())]);
        psi.WorkingDirectory = dir;
        psi.RedirectStandardInput = true;
        psi.RedirectStandardOutput = true;
        _proc = Process.Start(psi)!;
        Assert.Equal("{\"opened\":true}", ReadLine());
        foreach (ulong _ in sequences)
            Assert.StartsWith("{\"generation\":", ReadLine());
    }

    private string ReadLine() => _proc.StandardOutput.ReadLine() ?? throw new InvalidOperationException("child exited");

    public void Kill()
    {
        _proc.Kill();
        _proc.WaitForExit();
    }

    public void Dispose()
    {
        if (!_proc.HasExited)
            Kill();
        _proc.Dispose();
    }
}

/// <summary>Shaped like the C <c>struct motor_status</c> of the documentation.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct MotorStatus
{
    public ulong Sequence;
    public float SpeedRpm;
    public float CurrentA;
    public float TemperatureC;
}

/// <summary>SIGUSR2 with a handler installed without SA_RESTART, so that it interrupts a
/// blocking futex wait with EINTR.</summary>
internal static class InterruptingSignal
{
    private const int SigUsr2 = 12;

    static InterruptingSignal()
    {
        // Any function that ignores its argument works as the handler; getpid does. It
        // stays installed: resetting it could kill the process with a signal still pending.
        IntPtr handler = dlsym(IntPtr.Zero, "getpid");
        Assert.NotEqual(IntPtr.Zero, handler);
        signal(SigUsr2, handler);
        Assert.Equal(0, siginterrupt(SigUsr2, 1));
    }

    public static int CurrentThreadId() => gettid();

    public static void Send(int tid) => Assert.Equal(0, tgkill(getpid(), tid, SigUsr2));

    [DllImport("libc.so.6")]
    private static extern IntPtr dlsym(IntPtr handle, string symbol);

    [DllImport("libc.so.6")]
    private static extern IntPtr signal(int signum, IntPtr handler);

    [DllImport("libc.so.6")]
    private static extern int siginterrupt(int sig, int flag);

    [DllImport("libc.so.6")]
    private static extern int gettid();

    [DllImport("libc.so.6")]
    private static extern int getpid();

    [DllImport("libc.so.6")]
    private static extern int tgkill(int tgid, int tid, int sig);
}
