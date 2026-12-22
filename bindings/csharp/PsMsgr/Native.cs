// SPDX-License-Identifier: Apache-2.0
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace PsMsgr;

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeOptions
{
    public uint StructSize;
    public uint Capacity;
    public uint SlotCount;
    public uint PayloadType;
    public uint Mode;
    public uint Flags;
    public byte* Dir;
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeInfo
{
    public uint Generation;
    public uint Length;
    public ulong TimestampNs;
    public uint Flags;
    public uint Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeDesc
{
    public uint Capacity;
    public uint SlotCount;
    public uint PayloadType;
    public uint Flags;
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeWaitSetEvent
{
    public ulong Token;
    public int Status;
    public uint Generation;
    public int SysErrno;
    public uint Reserved;
}

/// <summary>
/// libpsmsgr.so.1, on Windows psmsgr-1.dll (include/psmsgr/psmsgr.h, state.h, waitset.h).
/// Blittable signatures only, so that neither the JIT nor Native AOT generates marshalling
/// code.
/// </summary>
internal static unsafe class Native
{
    public const string Library = "libpsmsgr.so.1";
#if NET
    private const string WindowsLibrary = "psmsgr-1.dll";
#endif
    public const uint VersionMajor = 1;
    public const uint MinVersionMinor = 1;

    public const int Ok = 0;
    public const int NameMax = 64;
    public const uint StateMaxCapacity = 16u << 20;
    public const uint StateDefaultSlots = 3;
    public const uint StateRecreate = 1u << 0;
    public const uint StateNoNotify = 1u << 1;
    public const uint InfoAttached = 1u << 0;
    public const int WaitSetMax = 127;

    // Runs before the first call into the library.
    static Native()
    {
        string? path = Environment.GetEnvironmentVariable("PSMSGR_LIBRARY");
        if (string.IsNullOrEmpty(path))
            path = null;
#if NET
        string library = path ?? (OperatingSystem.IsWindows() ? WindowsLibrary : Library);
        // The JIT asks for each function at its first call. The first of them, below, loads the
        // library, and the others get that copy: on Windows, loading a relative path again
        // would follow a change of the working directory.
        IntPtr loaded = IntPtr.Zero;
        NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, (name, assembly, searchPath) =>
        {
            if (name != Library)
                return IntPtr.Zero;
            if (loaded == IntPtr.Zero && path is not null)
                loaded = NativeLibrary.Load(path);
            else if (loaded == IntPtr.Zero && OperatingSystem.IsWindows())
                loaded = NativeLibrary.Load(WindowsLibrary, assembly, searchPath);
            return loaded; // zero: the default search, for the name in the DllImport
        });
#else
        string library = path ?? Library;
        if (path is not null)
            Preload(path);
#endif
        uint version;
        try
        {
            version = psmsgr_version();
        }
        // BadImageFormat: what Windows reports for another architecture, or not a DLL.
        catch (Exception e) when (e is DllNotFoundException or BadImageFormatException)
        {
            throw new DllNotFoundException(LoadError(path, e.Message), e);
        }
        catch (EntryPointNotFoundException e)
        {
            throw new DllNotFoundException($"PsMsgr: {library} is not libpsmsgr: {e.Message}", e);
        }
        CheckVersion(version, library);
    }

    private static string LoadError(string? path, string reason)
    {
#if NET
        if (path is not null)
            return $"PsMsgr cannot load {path} (PSMSGR_LIBRARY): {reason}";
        if (OperatingSystem.IsWindows())
        {
            return $"PsMsgr cannot load {WindowsLibrary}: {reason} (put it next to the executable, or set "
                + "PSMSGR_LIBRARY to its path)";
        }
#endif
        return $"PsMsgr cannot load {Library}: {reason} (install libpsmsgr1, or set "
            + "PSMSGR_LIBRARY to the path of libpsmsgr.so.1)";
    }

#if !NET
    private const int RtldNow = 0x2;
    private const int RtldGlobal = 0x100;

    // netstandard2.1 has no NativeLibrary: the library is loaded from PSMSGR_LIBRARY first,
    // and glibc then resolves the DllImport of the same SONAME to the loaded copy.
    private static void Preload(string path)
    {
        byte[] file = Utf8z(path);
        // Binds dlerror now: binding it after a failed dlopen would clear the error, and
        // so could managed code running in between.
        dlerror();
        IntPtr handle;
        byte* error = null;
        fixed (byte* p = file)
        {
            handle = dlopen(p, RtldNow | RtldGlobal);
            if (handle == IntPtr.Zero)
                error = dlerror();
        }
        if (handle == IntPtr.Zero)
            throw new DllNotFoundException($"PsMsgr cannot load {path} (PSMSGR_LIBRARY): {FromUtf8z(error)}");
    }

    [DllImport("libdl.so.2")]
    private static extern IntPtr dlopen(byte* file, int mode);

    [DllImport("libdl.so.2")]
    private static extern byte* dlerror();
#endif

    internal static void CheckVersion(uint version, string path)
    {
        uint major = version >> 16, minor = (version >> 8) & 0xFF, patch = version & 0xFF;
        if (major != VersionMajor || minor < MinVersionMinor)
        {
            throw new PsMsgrException(
                PsMsgrError.NotSup,
                $"PsMsgr needs libpsmsgr {VersionMajor}.{MinVersionMinor} or a later {VersionMajor}.x, "
                + $"but {path} is {major}.{minor}.{patch}");
        }
    }

    internal static byte[] Utf8z(string s)
    {
        var b = new byte[Encoding.UTF8.GetByteCount(s) + 1];
        Encoding.UTF8.GetBytes(s, 0, s.Length, b, 0);
        return b;
    }

    internal static string FromUtf8z(byte* s)
    {
        if (s == null)
            return "";
        int n = 0;
        while (s[n] != 0)
            n++;
        return Encoding.UTF8.GetString(s, n);
    }

    /// <summary>The system's text for an errno. Both variants also write a text for an
    /// unknown one, so callers check the buffer and not a result.</summary>
    internal static void StrError(int errnum, byte* buf, nuint size)
    {
#if NET
        if (OperatingSystem.IsWindows())
        {
            strerror_s(buf, size, errnum);
            return;
        }
#endif
        strerror_r(errnum, buf, size);
    }

    // The plain glibc symbol is the GNU variant, which may ignore the buffer.
    [DllImport("libc.so.6", EntryPoint = "__xpg_strerror_r")]
    private static extern int strerror_r(int errnum, byte* buf, nuint buflen);

#if NET
    // The CRT the library uses, whose errno values these are.
    [DllImport("ucrtbase.dll")]
    private static extern int strerror_s(byte* buf, nuint size, int errnum);
#endif

    [DllImport(Library)]
    internal static extern uint psmsgr_version();

    [DllImport(Library)]
    internal static extern byte* psmsgr_strerror(int code);

    [DllImport(Library)]
    internal static extern ulong psmsgr_now_ns();

    [DllImport(Library)]
    internal static extern void psmsgr_state_options_init_sized(NativeOptions* opt, uint size);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_writer_open(byte* name, NativeOptions* opt, IntPtr* w);

    [DllImport(Library)]
    internal static extern void psmsgr_state_writer_close(IntPtr w);

    [DllImport(Library)]
    internal static extern int psmsgr_state_publish(IntPtr w, void* data, uint len, uint* generation);

    [DllImport(Library)]
    internal static extern int psmsgr_state_begin(IntPtr w, void** buf);

    [DllImport(Library)]
    internal static extern int psmsgr_state_commit(IntPtr w, uint len, uint* generation);

    [DllImport(Library)]
    internal static extern int psmsgr_state_abort(IntPtr w);

    [DllImport(Library)]
    internal static extern uint psmsgr_state_writer_capacity(IntPtr w);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_reader_open(byte* name, byte* dir, IntPtr* r);

    [DllImport(Library)]
    internal static extern void psmsgr_state_reader_close(IntPtr r);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_read(IntPtr r, void* buf, uint size, NativeInfo* info);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_peek(IntPtr r, NativeInfo* info);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_wait(IntPtr r, uint lastGeneration, int timeoutMs);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_writer_alive(IntPtr r);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_describe_sized(IntPtr r, NativeDesc* desc, uint size);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_state_unlink(byte* name, byte* dir);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_waitset_open(IntPtr* ws);

    [DllImport(Library)]
    internal static extern void psmsgr_waitset_close(IntPtr ws);

    [DllImport(Library)]
    internal static extern int psmsgr_waitset_add(IntPtr ws, IntPtr r, uint lastGeneration, ulong token);

    [DllImport(Library)]
    internal static extern int psmsgr_waitset_remove(IntPtr ws, IntPtr r);

    [DllImport(Library, SetLastError = true)]
    internal static extern int psmsgr_waitset_wait(IntPtr ws, int timeoutMs, NativeWaitSetEvent* events, uint cap, uint* n);

    [DllImport(Library)]
    internal static extern void psmsgr_waitset_wake(IntPtr ws);
}

internal sealed class WriterHandle : SafeHandle
{
    public WriterHandle() : base(IntPtr.Zero, true) { }

    public override bool IsInvalid => handle == IntPtr.Zero;

    internal void Set(IntPtr w) => SetHandle(w);

    protected override bool ReleaseHandle()
    {
        Native.psmsgr_state_writer_close(handle);
        return true;
    }
}

internal sealed class ReaderHandle : SafeHandle
{
    public ReaderHandle() : base(IntPtr.Zero, true) { }

    public override bool IsInvalid => handle == IntPtr.Zero;

    internal void Set(IntPtr r) => SetHandle(r);

    protected override bool ReleaseHandle()
    {
        Native.psmsgr_state_reader_close(handle);
        return true;
    }
}
