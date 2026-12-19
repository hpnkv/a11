// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security;
using System.Text;

namespace A11.Windows {
    public static class CleanAccount {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct StartupInfo {
            public uint size;
            public string reserved;
            public string desktop;
            public string title;
            public uint x;
            public uint y;
            public uint width;
            public uint height;
            public uint charactersX;
            public uint charactersY;
            public uint fill;
            public uint flags;
            public ushort show;
            public ushort reservedSize;
            public IntPtr reservedPointer;
            public IntPtr input;
            public IntPtr output;
            public IntPtr error;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct ProcessInfo {
            public IntPtr process;
            public IntPtr thread;
            public uint pid;
            public uint tid;
        }

        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool CreateProcessWithLogonW(
            string user, string domain, IntPtr password, uint logonFlags,
            string application, StringBuilder command, uint creationFlags,
            IntPtr environment, string directory, ref StartupInfo startup,
            out ProcessInfo process);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern uint ResumeThread(IntPtr thread);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern uint WaitForSingleObject(IntPtr handle, uint timeout);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetExitCodeProcess(IntPtr process, out uint code);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool TerminateProcess(IntPtr process, uint code);
        [DllImport("kernel32.dll")]
        private static extern bool CloseHandle(IntPtr handle);

        public static uint Run(string user, string domain, SecureString password,
                string application, string script, string directory) {
            TaskProcessTree.ProtectCurrentProcess();
            StringBuilder command = new StringBuilder("\"" + application +
                "\" -NoProfile -ExecutionPolicy Bypass -File \"" + script + "\"");
            if (command.Length >= 1024) {
                throw new ArgumentException("The account launch command exceeds 1023 characters");
            }
            StartupInfo startup = new StartupInfo();
            startup.size = (uint)Marshal.SizeOf(typeof(StartupInfo));
            ProcessInfo child;
            IntPtr clear = Marshal.SecureStringToGlobalAllocUnicode(password);
            try {
                // Load the target profile and environment; keep credentials out
                // of command lines, files, inherited handles and transcripts.
                if (!CreateProcessWithLogonW(user, domain, clear, 1, application,
                        command, 0x414, IntPtr.Zero, directory, ref startup, out child)) {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
            } finally {
                Marshal.ZeroFreeGlobalAllocUnicode(clear);
            }
            try {
                TaskProcessTree.AdoptSuspendedProcess(child.process);
                if (ResumeThread(child.thread) != 1) {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
                if (WaitForSingleObject(child.process, UInt32.MaxValue) != 0) {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
                uint code;
                if (!GetExitCodeProcess(child.process, out code)) {
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                }
                return code;
            } finally {
                TerminateProcess(child.process, 1);
                WaitForSingleObject(child.process, UInt32.MaxValue);
                CloseHandle(child.thread);
                CloseHandle(child.process);
            }
        }
    }
}
