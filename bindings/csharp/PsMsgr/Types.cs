// SPDX-License-Identifier: Apache-2.0
using System;

namespace PsMsgr;

/// <summary>How <see cref="StateWriter.Open"/> creates a channel, or which geometry it
/// expects of an existing one.</summary>
public sealed class StateOptions
{
    /// <summary>Options for a channel of up to <paramref name="capacity"/> payload bytes
    /// (0 to 16 MiB; 0 is a heartbeat channel).</summary>
    public StateOptions(uint capacity) { Capacity = capacity; }

    /// <summary>Maximum payload size in bytes.</summary>
    public uint Capacity { get; }

    /// <summary>Slots in the channel, 2 to 16.</summary>
    public uint SlotCount { get; set; } = Native.StateDefaultSlots;

    /// <summary>Application tag that readers check with <see cref="StateReader.Describe"/>.</summary>
    public uint PayloadType { get; set; }

    /// <summary>File mode of the channel files; the default is 0644. Validated, then ignored on
    /// Windows, where the files inherit the directory's access control list.</summary>
    public uint Mode { get; set; } = 0x1A4;

    /// <summary>Replace an existing channel of another geometry instead of failing with
    /// <see cref="PsMsgrError.Mismatch"/>.</summary>
    public bool Recreate { get; set; }

    /// <summary>Wake waiting readers on each publish. Without it, publishing makes no
    /// syscall and <see cref="StateReader.Wait"/> fails with <see cref="PsMsgrError.NotSup"/>.</summary>
    public bool Notify { get; set; } = true;

    /// <summary>Directory of the channel files; null: <c>$PSMSGR_DIR</c>, else <c>/dev/shm</c>.
    /// Windows has no default: without either, opening fails with <see cref="PsMsgrError.Inval"/>.</summary>
    public string? Directory { get; set; }
}

/// <summary>Result of a read or peek.</summary>
/// <param name="Generation">Change token, never 0.</param>
/// <param name="Length">Payload length in bytes.</param>
/// <param name="TimestampNs">The library's clock at publish (<see cref="Clock.NowNs"/>).</param>
/// <param name="Attached">First result since the reader (re)attached to a channel file. Never
/// use its value: check <see cref="ChannelDesc.PayloadType"/>, then read again.</param>
public readonly record struct StateInfo(uint Generation, uint Length, ulong TimestampNs, bool Attached)
{
    /// <summary>Time since the value was published; zero if its timestamp is ahead of
    /// <see cref="Clock.NowNs"/>, which can happen on Windows.</summary>
    public TimeSpan Age
    {
        get
        {
            ulong now = Clock.NowNs();
            return now > TimestampNs ? TimeSpan.FromTicks((long)(now - TimestampNs) / 100) : TimeSpan.Zero;
        }
    }
}

/// <summary>Constant properties of an attached channel.</summary>
/// <param name="Capacity">Maximum payload size in bytes.</param>
/// <param name="SlotCount">Slots in the channel.</param>
/// <param name="PayloadType">The writer's application tag.</param>
/// <param name="Notify">Whether <see cref="StateReader.Wait"/> is supported.</param>
public readonly record struct ChannelDesc(uint Capacity, uint SlotCount, uint PayloadType, bool Notify);

/// <summary>The library's clock.</summary>
public static class Clock
{
    /// <summary>The clock of <see cref="StateInfo.TimestampNs"/>, in nanoseconds:
    /// <c>CLOCK_MONOTONIC</c>, on Windows the unbiased interrupt time.</summary>
    public static ulong NowNs() => Native.psmsgr_now_ns();
}

/// <summary>Channel management.</summary>
public static class Channel
{
    /// <summary>Retires and deletes a channel; readers see it disappear. False if it
    /// does not exist. Fails with <see cref="PsMsgrError.WriterExists"/> while a writer holds it.</summary>
    public static unsafe bool Unlink(string name, string? directory = null)
    {
        byte[] n = Strings.Name(name);
        byte[]? d = Strings.Directory(directory);
        int rc;
        fixed (byte* pn = n, pd = d)
            rc = Native.psmsgr_state_unlink(pn, pd);
        if (rc == Native.Ok)
            return true;
        if (rc == (int)PsMsgrError.NoData)
            return false;
        throw PsMsgrException.FromResult(rc, name, Strings.NoDirectory(rc, directory));
    }
}

internal static class Strings
{
    public static byte[] Name(string name)
    {
        if (name is null)
            throw new ArgumentNullException(nameof(name));
        if (name.IndexOf('\0') >= 0)
            throw new ArgumentException("embedded null character in name", nameof(name));
        return Native.Utf8z(name);
    }

    private const string DirectoryVariable = "PSMSGR_DIR";

    public static byte[]? Directory(string? directory)
    {
        directory ??= FromEnvironment();
        if (directory is null)
            return null;
        if (directory.IndexOf('\0') >= 0)
            throw new ArgumentException("embedded null character in directory", nameof(directory));
        return Native.Utf8z(directory);
    }

    // The library's getenv does not see what Environment.SetEnvironmentVariable set, so the
    // binding passes the variable on. Null leaves it to the library.
    private static string? FromEnvironment()
    {
#if NET
        if (OperatingSystem.IsWindows())
            return null; // one environment, which the library reads itself
#endif
        return Usable(Environment.GetEnvironmentVariable(DirectoryVariable));
    }

    /// <summary>The variable's value, or null if it is empty, or not UTF-8: .NET then has
    /// U+FFFD in it, and only the library reads the bytes.</summary>
    internal static string? Usable(string? value) =>
        string.IsNullOrEmpty(value) || value!.IndexOf('\uFFFD') >= 0 ? null : value;

    /// <summary>The text for a failed open or unlink without a directory, else null. Windows has
    /// no default, and the library's <c>Inval</c> does not say that one is missing.</summary>
    internal static string? NoDirectory(int rc, string? directory)
    {
#if NET
        if (rc == (int)PsMsgrError.Inval && directory is null && OperatingSystem.IsWindows()
            && string.IsNullOrEmpty(Environment.GetEnvironmentVariable(DirectoryVariable)))
        {
            return $"no channel directory (set {DirectoryVariable} or pass a directory)";
        }
#endif
        return null;
    }
}
