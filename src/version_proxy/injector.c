// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 2sulraw
//
// injector.exe - loads discord_hook.dll into the running Discord.exe process.
// Usage: injector.exe [dll_path] [pid]
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static DWORD FindPid(const char* exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe; pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, exe) == 0) { pid = pe.th32ProcessID; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

int main(int argc, char** argv) {
    char dllbuf[MAX_PATH];
    if (argc > 1) {
        snprintf(dllbuf, MAX_PATH, "%s", argv[1]);
    } else {
        char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
        char* s = strrchr(exe, '\\'); if (s) *s = 0;
        snprintf(dllbuf, MAX_PATH, "%s\\discord_hook.dll", exe);
    }
    const char* dll = dllbuf;
    DWORD pid = argc > 2 ? (DWORD)strtoul(argv[2], NULL, 10) : FindPid("Discord.exe");
    if (!pid) { printf("Discord.exe not found\n"); return 1; }
    printf("target pid=%lu dll=%s\n", pid, dll);

    HANDLE h = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!h) { printf("OpenProcess failed %lu\n", GetLastError()); return 1; }

    SIZE_T len = strlen(dll) + 1;
    LPVOID mem = VirtualAllocEx(h, NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { printf("VirtualAllocEx failed %lu\n", GetLastError()); return 1; }
    if (!WriteProcessMemory(h, mem, dll, len, NULL)) { printf("WriteProcessMemory failed %lu\n", GetLastError()); return 1; }

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    LPTHREAD_START_ROUTINE lla = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryA");
    HANDLE t = CreateRemoteThread(h, NULL, 0, lla, mem, 0, NULL);
    if (!t) { printf("CreateRemoteThread failed %lu\n", GetLastError()); return 1; }
    WaitForSingleObject(t, 10000);
    DWORD ec = 0; GetExitCodeThread(t, &ec);
    printf("remote LoadLibrary base=0x%lx\n", ec);
    if (ec == 0) { printf("injection failed (module base 0)\n"); return 2; }
    printf("injection OK\n");
    return 0;
}
