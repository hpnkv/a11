// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;

namespace A11.Windows {
    // The task owns this non-inheritable handle until process exit. Closing it
    // then terminates the entire nested job, including on forced task stop.
    public static class TaskProcessTree {
        private static IntPtr ownedJob;

        [StructLayout(LayoutKind.Sequential)]
        private struct BasicLimits {
            public long processTime;
            public long jobTime;
            public uint flags;
            public UIntPtr minimumWorkingSet;
            public UIntPtr maximumWorkingSet;
            public uint activeProcesses;
            public UIntPtr affinity;
            public uint priority;
            public uint scheduling;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct IoCounters {
            public ulong readOperations;
            public ulong writeOperations;
            public ulong otherOperations;
            public ulong readBytes;
            public ulong writeBytes;
            public ulong otherBytes;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct ExtendedLimits {
            public BasicLimits basic;
            public IoCounters io;
            public UIntPtr processMemory;
            public UIntPtr jobMemory;
            public UIntPtr peakProcessMemory;
            public UIntPtr peakJobMemory;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateJobObject(IntPtr security, string name);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetInformationJobObject(
            IntPtr job, int kind, ref ExtendedLimits limits, uint size);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool IsProcessInJob(
            IntPtr process, IntPtr job, out bool member);
        [DllImport("kernel32.dll")]
        private static extern IntPtr GetCurrentProcess();
        [DllImport("kernel32.dll")]
        private static extern bool CloseHandle(IntPtr handle);

        public static void ProtectCurrentProcess() {
            if (ownedJob != IntPtr.Zero) return;
            IntPtr job = CreateJobObject(IntPtr.Zero, null);
            if (job == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error());
            ExtendedLimits limits = new ExtendedLimits();
            limits.basic.flags = 0x2000; // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if (!SetInformationJobObject(job, 9, ref limits,
                    (uint)Marshal.SizeOf(typeof(ExtendedLimits))) ||
                    !AssignProcessToJobObject(job, GetCurrentProcess())) {
                int error = Marshal.GetLastWin32Error();
                CloseHandle(job);
                throw new Win32Exception(error);
            }
            ownedJob = job;
        }

        public static void AdoptSuspendedProcess(IntPtr process) {
            if (ownedJob == IntPtr.Zero) {
                throw new InvalidOperationException("Protect the launcher first");
            }
            bool member;
            if (!IsProcessInJob(process, ownedJob, out member) ||
                    (!member && !AssignProcessToJobObject(ownedJob, process))) {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
        }
    }

    // Arm before starting the producer. Publication is an atomic rename into
    // this directory; callbacks never need a PowerShell thread or runspace.
    public sealed class ResultWaiter : IDisposable {
        private readonly object gate = new object();
        private readonly ManualResetEvent ready = new ManualResetEvent(false);
        private readonly FileSystemWatcher watcher;
        private readonly string path;
        private Exception error;
        private bool disposed;

        public ResultWaiter(string directory, string name) {
            path = Path.Combine(directory, name);
            watcher = new FileSystemWatcher(directory, name);
            watcher.NotifyFilter = NotifyFilters.FileName;
            watcher.Created += OnPublished;
            watcher.Renamed += OnPublished;
            watcher.Error += OnError;
            watcher.EnableRaisingEvents = true;
        }

        private void OnPublished(object sender, FileSystemEventArgs args) {
            lock (gate) {
                if (!disposed) ready.Set();
            }
        }

        private void OnError(object sender, ErrorEventArgs args) {
            lock (gate) {
                if (!disposed) {
                    error = args.GetException();
                    ready.Set();
                }
            }
        }

        public bool Wait(int milliseconds) {
            if (File.Exists(path)) return true;
            if (!ready.WaitOne(milliseconds)) return File.Exists(path);
            lock (gate) {
                if (error != null) throw new IOException("Result notification failed", error);
            }
            return File.Exists(path);
        }

        public void Dispose() {
            lock (gate) {
                if (disposed) return;
                disposed = true;
            }
            watcher.Dispose();
            ready.Dispose();
        }
    }

    public static class ProcessResources {
        [DllImport("kernel32.dll")]
        private static extern uint SetErrorMode(uint mode);

        public static void SuppressCrashDialogs() {
            uint previous = SetErrorMode(3);
            SetErrorMode(previous | 3);
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct MemoryPriority {
            public uint priority;
        }

        [DllImport("kernel32.dll")]
        private static extern IntPtr GetCurrentProcess();

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetProcessInformation(
            IntPtr process, int informationClass, out MemoryPriority priority,
            uint size);

        public static uint CurrentMemoryPriority() {
            MemoryPriority priority;
            // ProcessMemoryPriority is zero in PROCESS_INFORMATION_CLASS.
            if (!GetProcessInformation(GetCurrentProcess(), 0, out priority,
                    (uint)Marshal.SizeOf(typeof(MemoryPriority)))) {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
            return priority.priority;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct MemoryCounters {
            public uint size;
            public uint faults;
            public UIntPtr peakWorkingSet;
            public UIntPtr workingSet;
            public UIntPtr peakPagedPool;
            public UIntPtr pagedPool;
            public UIntPtr peakNonpagedPool;
            public UIntPtr nonpagedPool;
            public UIntPtr pagefile;
            public UIntPtr peakPagefile;
        }

        [DllImport("psapi.dll", SetLastError = true)]
        private static extern bool GetProcessMemoryInfo(
            IntPtr process, out MemoryCounters counters, uint size);

        // Windows retains these kernel peak counters while a process handle
        // remains open, including after the exit notification.
        public static ulong[] ReadPeaks(IntPtr process) {
            MemoryCounters counters;
            if (!GetProcessMemoryInfo(process, out counters,
                    (uint)Marshal.SizeOf(typeof(MemoryCounters)))) {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
            return new ulong[] {
                counters.peakWorkingSet.ToUInt64(),
                counters.peakPagefile.ToUInt64()
            };
        }
    }
}
