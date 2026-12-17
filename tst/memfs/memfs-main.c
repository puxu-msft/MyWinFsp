/**
 * @file memfs-main.c
 *
 * @copyright 2015-2026 Bill Zissimopoulos
 */
/*
 * This file is part of WinFsp.
 *
 * You can redistribute it and/or modify it under the terms of the GNU
 * General Public License version 3 as published by the Free Software
 * Foundation.
 *
 * Licensees holding a valid commercial license may use this software
 * in accordance with the commercial license agreement provided in
 * conjunction with the software.  The terms and conditions of any such
 * commercial license agreement shall govern, supersede, and render
 * ineffective any application of the GPLv3 license to this software,
 * notwithstanding of any reference thereto in the software or
 * associated repository.
 */

#include <winfsp/winfsp.h>
#include "memfs.h"

#define PROGNAME                        "memfs"

#define info(format, ...)               FspServiceLog(EVENTLOG_INFORMATION_TYPE, format, __VA_ARGS__)
#define warn(format, ...)               FspServiceLog(EVENTLOG_WARNING_TYPE, format, __VA_ARGS__)
#define fail(format, ...)               FspServiceLog(EVENTLOG_ERROR_TYPE, format, __VA_ARGS__)

#define argtos(v)                       if (arge > ++argp) v = *argp; else goto usage
#define argtol(v)                       if (arge > ++argp) v = wcstol_deflt(*argp, v); else goto usage

static ULONG wcstol_deflt(wchar_t *w, ULONG deflt)
{
    wchar_t *endp;
    ULONG ul = wcstol(w, &endp, 0);
    return L'\0' != w[0] && L'\0' == *endp ? ul : deflt;
}

static HANDLE g_StopEventHandle = 0;
static HANDLE g_StopWatcherThread = 0;

static DWORD WINAPI StopEventWatcherThread(PVOID Param)
{
    FSP_SERVICE *Service = (FSP_SERVICE *)Param;
    if (0 != g_StopEventHandle)
    {
        WaitForSingleObject(g_StopEventHandle, INFINITE);
        FspServiceStop(Service);
    }
    return 0;
}

NTSTATUS SvcStart(FSP_SERVICE *Service, ULONG argc, PWSTR *argv)
{
    wchar_t **argp, **arge;
    ULONG DebugFlags = 0;
    PWSTR DebugLogFile = 0;
    ULONG Flags = MemfsDisk;
    ULONG OtherFlags = 0;
    ULONG FileInfoTimeout = INFINITE;
    ULONG MaxFileNodes = 1024;
    ULONG MaxFileSize = 16 * 1024 * 1024;
    ULONG SlowioMaxDelay = 0;       /* -M: maximum slow IO delay in millis */
    ULONG SlowioPercentDelay = 0;   /* -P: percent of slow IO to make pending */
    ULONG SlowioRarefyDelay = 0;    /* -R: adjust the rarity of pending slow IO */
    PWSTR FileSystemName = 0;
    PWSTR MountPoint = 0;
    PWSTR VolumePrefix = 0;
    PWSTR RootSddl = 0;
    BOOLEAN EnableRing = FALSE;
    BOOLEAN EnableRingAsync = FALSE;
    ULONG RingAsyncDelayUs = 0;
    FSP_RING_CLIENT_CONFIG RingConfig = { 0 };
    PWSTR RingStatsPath = 0;
    PWSTR StopEventName = 0;
    HANDLE DebugLogHandle = INVALID_HANDLE_VALUE;
    MEMFS *Memfs = 0;
    NTSTATUS Result;

    for (argp = argv + 1, arge = argv + argc; arge > argp; argp++)
    {
        if (L'-' != argp[0][0])
            break;
        if (L'-' == argp[0][1])
        {
            if (0 == wcscmp(argp[0], L"--ring"))
                EnableRing = TRUE;
            else if (0 == wcscmp(argp[0], L"--ring-queues") || 0 == wcscmp(argp[0], L"--ring-workers"))
                argtol(RingConfig.QueueCount);
            else if (0 == wcsncmp(argp[0], L"--ring-queues=", 14))
                RingConfig.QueueCount = wcstol_deflt(argp[0] + 14, RingConfig.QueueCount);
            else if (0 == wcsncmp(argp[0], L"--ring-workers=", 15))
                RingConfig.QueueCount = wcstol_deflt(argp[0] + 15, RingConfig.QueueCount);
            else if (0 == wcscmp(argp[0], L"--ring-batch"))
                argtol(RingConfig.MaxPullBatch);
            else if (0 == wcsncmp(argp[0], L"--ring-batch=", 13))
                RingConfig.MaxPullBatch = wcstol_deflt(argp[0] + 13, RingConfig.MaxPullBatch);
            else if (0 == wcscmp(argp[0], L"--ring-depth"))
            {
                ULONG Depth = 0;
                argtol(Depth);
                RingConfig.SqDepth = Depth;
                RingConfig.CqDepth = Depth;
            }
            else if (0 == wcscmp(argp[0], L"--ring-small-slots"))
                argtol(RingConfig.SmallSlotCount);
            else if (0 == wcscmp(argp[0], L"--ring-large-slots"))
                argtol(RingConfig.LargeSlotCount);
            else if (0 == wcscmp(argp[0], L"--ring-aux-slots"))
                argtol(RingConfig.AuxSlotCount);
            else if (0 == wcscmp(argp[0], L"--ring-async"))
                EnableRingAsync = TRUE;
            else if (0 == wcscmp(argp[0], L"--ring-async-delay-us"))
                argtol(RingAsyncDelayUs);
            else if (0 == wcscmp(argp[0], L"--ring-stats"))
                argtos(RingStatsPath);
            else if (0 == wcscmp(argp[0], L"--ring-fi-bad-cqe"))
                RingConfig.FaultInjectBadCqe = 1;
            else if (0 == wcscmp(argp[0], L"--concurrent-write"))
                OtherFlags |= MemfsConcurrentNonCachedWrite;
            else if (0 == wcscmp(argp[0], L"--stop-event"))
                argtos(StopEventName);
            else
                goto usage;
            continue;
        }
        switch (argp[0][1])
        {
        case L'?':
            goto usage;
        case L'd':
            argtol(DebugFlags);
            break;
        case L'D':
            argtos(DebugLogFile);
            break;
        case L'f':
            OtherFlags |= MemfsFlushAndPurgeOnCleanup;
            break;
        case L'F':
            argtos(FileSystemName);
            break;
        case L'i':
            OtherFlags |= MemfsCaseInsensitive;
            break;
        case L'm':
            argtos(MountPoint);
            break;
        case L'M':
            argtol(SlowioMaxDelay);
            break;
        case L'n':
            argtol(MaxFileNodes);
            break;
        case L'P':
            argtol(SlowioPercentDelay);
            break;
        case L'R':
            argtol(SlowioRarefyDelay);
            break;
        case L'S':
            argtos(RootSddl);
            break;
        case L's':
            argtol(MaxFileSize);
            break;
        case L't':
            argtol(FileInfoTimeout);
            break;
        case L'u':
            argtos(VolumePrefix);
            if (0 != VolumePrefix && L'\0' != VolumePrefix[0])
                Flags = MemfsNet;
            break;
        default:
            goto usage;
        }
    }

    if (arge > argp)
        goto usage;

    if (MemfsDisk == Flags && 0 == MountPoint)
        goto usage;

    if (0 != DebugLogFile)
    {
        if (0 == wcscmp(L"-", DebugLogFile))
            DebugLogHandle = GetStdHandle(STD_ERROR_HANDLE);
        else
            DebugLogHandle = CreateFileW(
                DebugLogFile,
                FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                0,
                OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                0);
        if (INVALID_HANDLE_VALUE == DebugLogHandle)
        {
            fail(L"cannot open debug log file");
            goto usage;
        }

        FspDebugLogSetHandle(DebugLogHandle);
    }

    Result = MemfsCreateFunnel(
        Flags | OtherFlags,
        FileInfoTimeout,
        MaxFileNodes,
        MaxFileSize,
        SlowioMaxDelay,
        SlowioPercentDelay,
        SlowioRarefyDelay,
        FileSystemName,
        VolumePrefix,
        RootSddl,
        &Memfs);
    if (!NT_SUCCESS(Result))
    {
        fail(L"cannot create MEMFS");
        goto exit;
    }

    FspFileSystemSetDebugLog(MemfsFileSystem(Memfs), DebugFlags);

    if (EnableRing)
    {
        if (EnableRingAsync)
            MemfsConfigureRingAsync(Memfs, TRUE, RingAsyncDelayUs);
        Result = MemfsConfigureRing(Memfs, &RingConfig, RingStatsPath);
        if (!NT_SUCCESS(Result))
        {
            fail(L"cannot configure FSP-Ring on MEMFS");
            goto exit;
        }
    }

    if (0 != MountPoint && L'\0' != MountPoint[0])
    {
        Result = FspFileSystemSetMountPoint(MemfsFileSystem(Memfs),
            L'*' == MountPoint[0] && L'\0' == MountPoint[1] ? 0 : MountPoint);
        if (!NT_SUCCESS(Result))
        {
            fail(L"cannot mount MEMFS");
            goto exit;
        }
    }

    Result = MemfsStart(Memfs);
    if (!NT_SUCCESS(Result))
    {
        fail(L"cannot start MEMFS");
        goto exit;
    }

    MountPoint = FspFileSystemMountPoint(MemfsFileSystem(Memfs));

    info(L"%s -t %ld -n %ld -s %ld%s%s%s%s%s%s",
        L"" PROGNAME, FileInfoTimeout, MaxFileNodes, MaxFileSize,
        RootSddl ? L" -S " : L"", RootSddl ? RootSddl : L"",
        0 != VolumePrefix && L'\0' != VolumePrefix[0] ? L" -u " : L"",
            0 != VolumePrefix && L'\0' != VolumePrefix[0] ? VolumePrefix : L"",
        MountPoint ? L" -m " : L"", MountPoint ? MountPoint : L"");

    Service->UserContext = Memfs;
    if (0 != StopEventName && L'\0' != StopEventName[0])
    {
        g_StopEventHandle = CreateEventW(0, TRUE, FALSE, StopEventName);
        if (0 != g_StopEventHandle)
            g_StopWatcherThread = CreateThread(0, 0, StopEventWatcherThread, Service, 0, 0);
    }
    Result = STATUS_SUCCESS;

exit:
    if (!NT_SUCCESS(Result) && 0 != Memfs)
        MemfsDelete(Memfs);

    return Result;

usage:
    static wchar_t usage[] = L""
        "usage: %s OPTIONS\n"
        "\n"
        "options:\n"
        "    -d DebugFlags       [-1: enable all debug logs]\n"
        "    -D DebugLogFile     [file path; use - for stderr]\n"
        "    -i                  [case insensitive file system]\n"
        "    -f                  [flush and purge cache on cleanup]\n"
        "    -t FileInfoTimeout  [millis]\n"
        "    -n MaxFileNodes\n"
        "    -s MaxFileSize      [bytes]\n"
        "    -M MaxDelay         [maximum slow IO delay in millis]\n"
        "    -P PercentDelay     [percent of slow IO to make pending]\n"
        "    -R RarefyDelay      [adjust the rarity of pending slow IO]\n"
        "    -F FileSystemName\n"
        "    -S RootSddl         [file rights: FA, etc; NO generic rights: GA, etc.]\n"
        "    -u \\Server\\Share    [UNC prefix (single backslash)]\n"
        "    -m MountPoint       [X:|* (required if no UNC prefix)]\n"
        "    --ring              [enable FSP-Ring v1 shared-memory transport]\n"
        "    --ring-queues N     [SPSC queue count (1..16, default 4; also --ring-queues=N)]\n"
        "    --ring-depth N      [SQ/CQ ring depth per queue (power of 2, 16..1024)]\n"
        "    --ring-small-slots N [64 KiB data slot count per queue (1..256)]\n"
        "    --ring-large-slots N [1 MiB data slot count per queue (1..32)]\n"
        "    --ring-stats Path   [write JSON ring counters on clean stop]\n"
        "    --ring-fi-bad-cqe   [fault-inject 5 invalid/stale/dup CQEs once]\n";

    fail(usage, L"" PROGNAME);

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS SvcStop(FSP_SERVICE *Service)
{
    MEMFS *Memfs = Service->UserContext;

    MemfsStop(Memfs);
    MemfsDelete(Memfs);

    if (0 != g_StopEventHandle)
    {
        SetEvent(g_StopEventHandle);
        if (0 != g_StopWatcherThread && GetCurrentThreadId() != GetThreadId(g_StopWatcherThread))
        {
            WaitForSingleObject(g_StopWatcherThread, 2000);
            CloseHandle(g_StopWatcherThread);
            g_StopWatcherThread = 0;
        }
        CloseHandle(g_StopEventHandle);
        g_StopEventHandle = 0;
    }

    return STATUS_SUCCESS;
}

int wmain(int argc, wchar_t **argv)
{
    return FspServiceRun(L"" PROGNAME, SvcStart, SvcStop, 0);
}
