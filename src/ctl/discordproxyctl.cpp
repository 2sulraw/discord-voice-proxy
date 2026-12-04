// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 2sulraw
//
// discord-voice-proxy.exe - low-resource native Win32 control panel for the Discord voice hook.
//
// Controls the injected discord_hook.dll through HKCU\Software\DiscordVoiceProxy:
//   Enabled     (master on/off; the DLL checks this every second)
//   UdpRelay    (voice media UDP -> SOCKS5 relay)
//   TcpRewrite  (voice gateway: rewrite the "from" proxy to the "to" proxy)
//   AutoInject  (opt-in: if set, the DLL is injected automatically after a Discord restart)
// Proxy endpoints are user-editable from the "Proxy settings" section:
//   TcpFromHost/TcpFromPort  - the proxy Discord currently uses
//   TcpToHost/TcpToPort      - the HTTP proxy that actually allows the voice port
//   SocksHost/SocksPort      - the SOCKS5 proxy used for the media (UDP) relay

#define WIN32_LEAN_AND_MEAN
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <string>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")

#define REGKEY   "Software\\DiscordVoiceProxy"
#define DLLNAME  "discord_hook.dll"
static char g_dllPath[MAX_PATH];
static char g_logPath[MAX_PATH];

#define IDC_INJECT  1001
#define IDC_TOGGLE  1002
#define IDC_AUTO    1003
#define IDC_TCP     1004
#define IDC_UDP     1005
#define IDC_LOG     1006
#define IDC_RESTART 1007
#define IDC_ST_DISCORD 1010
#define IDC_ST_HOOK    1011
#define IDC_ST_MASTER  1012
#define IDC_ST_INFO    1013
#define IDC_FROMHOST   1020
#define IDC_FROMPORT   1021
#define IDC_TOHOST     1022
#define IDC_TOPORT     1023
#define IDC_SOCKSHOST  1024
#define IDC_SOCKSPORT  1025
#define IDC_APPLY      1026
#define IDC_RESET      1027
#define IDC_TGT_NORMAL  1030
#define IDC_TGT_PHOENIX 1031
#define IDC_HELPBTN     1008
#define IDC_TUNNEL      1009
#define IDD_HELP        2000
#define IDC_HELP_TEXT   2001
#define IDC_HELP_QUICK  2002
#define TIMER_ID 1
#define WM_RESTARTED (WM_APP + 1)

static HWND hInject, hToggle, hRestart, hAuto, hTcp, hUdp, hTunnel, hLog;
static HWND hTgtNormal, hTgtPhoenix;
static HWND hStDiscord, hStHook, hStMaster, hStInfo;
static HWND hFromHost, hFromPort, hToHost, hToPort, hSocksHost, hSocksPort, hApply, hReset;
static HFONT hFont, hMono;
static HBRUSH hWhite;
static DWORD  g_pid = 0;
static bool   g_loaded = false, g_master = true;
static int    g_total = 0, g_loadedN = 0;
static int    g_target = 0;
static DWORD  g_lastInject = 0;
static std::string g_lastLog;

// ---------------- registry ----------------
static DWORD RegGet(const char* name, DWORD def) {
    HKEY k; DWORD v = def, sz = sizeof(v), t = 0;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, REGKEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExA(k, name, 0, &t, (LPBYTE)&v, &sz) != ERROR_SUCCESS || t != REG_DWORD) v = def;
        RegCloseKey(k);
    }
    return v;
}
static void RegSet(const char* name, DWORD val) {
    HKEY k; DWORD disp = 0;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, REGKEY, 0, 0, 0, KEY_WRITE, 0, &k, &disp) == ERROR_SUCCESS) {
        RegSetValueExA(k, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
        RegCloseKey(k);
    }
}
static void RegGetStr(const char* name, char* out, DWORD outsz, const char* def) {
    HKEY k; bool ok = false;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, REGKEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        DWORD sz = outsz, t = 0;
        if (RegQueryValueExA(k, name, 0, &t, (LPBYTE)out, &sz) == ERROR_SUCCESS &&
            (t == REG_SZ || t == REG_EXPAND_SZ)) {
            out[outsz - 1] = 0; ok = true;
        }
        RegCloseKey(k);
    }
    if (!ok) { strncpy(out, def, outsz - 1); out[outsz - 1] = 0; }
}
static void RegSetStr(const char* name, const char* val) {
    HKEY k; DWORD disp = 0;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, REGKEY, 0, 0, 0, KEY_WRITE, 0, &k, &disp) == ERROR_SUCCESS) {
        RegSetValueExA(k, name, 0, REG_SZ, (const BYTE*)val, (DWORD)strlen(val) + 1);
        RegCloseKey(k);
    }
}

// ---------------- process / module helpers ----------------
static bool GetProcPath(DWORD pid, char* out, DWORD n) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD sz = n;
    bool ok = QueryFullProcessImageNameA(h, 0, out, &sz) != 0;
    CloseHandle(h);
    return ok;
}
static bool IContains(const char* hay, const char* needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return true;
    }
    return false;
}
// Normal client lives under ...\Discord\app-<ver>\Discord.exe; Phoenix under ...\DiscordPhoenix\...
static bool PathIsTarget(const char* path) {
    if (g_target == 1) return IContains(path, "DiscordPhoenix");
    return IContains(path, "\\Discord\\app-");
}
// Phoenix runs its media/voice engine in a separate out-of-process helper
// (discord_media.exe) that also needs the hook; normal Discord keeps voice in Discord.exe.
static bool IsTargetExe(const char* exe) {
    if (_stricmp(exe, "Discord.exe") == 0) return true;
    return g_target == 1 && _stricmp(exe, "discord_media.exe") == 0;
}

static std::vector<DWORD> FindDiscordPids() {
    std::vector<DWORD> pids;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32 pe; pe.dwSize = sizeof(pe);
    if (Process32First(s, &pe)) {
        do {
            if (IsTargetExe(pe.szExeFile)) {
                char path[MAX_PATH];
                if (GetProcPath(pe.th32ProcessID, path, sizeof(path)) && PathIsTarget(path))
                    pids.push_back(pe.th32ProcessID);
            }
        } while (Process32Next(s, &pe));
    }
    CloseHandle(s);
    return pids;
}
static DWORD FindDiscordPid() {
    std::vector<DWORD> v = FindDiscordPids();
    return v.empty() ? 0 : v[0];
}

static bool IsLoaded(DWORD pid) {
    if (!pid) return false;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (s == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32 me; me.dwSize = sizeof(me); bool found = false;
    if (Module32First(s, &me)) {
        do { if (_stricmp(me.szModule, DLLNAME) == 0) { found = true; break; } }
        while (Module32Next(s, &me));
    }
    CloseHandle(s);
    return found;
}

static void InitPaths() {
    char exe[MAX_PATH];
    if (!GetModuleFileNameA(NULL, exe, MAX_PATH)) { strcpy(g_dllPath, DLLNAME); strcpy(g_logPath, "voicehook.log"); return; }
    char* s = strrchr(exe, '\\');
    if (s) *s = 0;
    wsprintfA(g_dllPath, "%s\\%s", exe, DLLNAME);
    wsprintfA(g_logPath, "%s\\voicehook.log", exe);
}

static bool Inject(DWORD pid) {
    DWORD access = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                   PROCESS_VM_WRITE | PROCESS_VM_READ;
    HANDLE h = OpenProcess(access, FALSE, pid);
    if (!h) return false;
    size_t len = strlen(g_dllPath) + 1;
    void* mem = VirtualAllocEx(h, 0, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = false;
    if (mem && WriteProcessMemory(h, mem, g_dllPath, len, 0)) {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        LPTHREAD_START_ROUTINE ll = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryA");
        HANDLE t = CreateRemoteThread(h, 0, 0, ll, mem, 0, 0);
        if (t) {
            WaitForSingleObject(t, 5000);
            DWORD ec = 0; GetExitCodeThread(t, &ec);
            ok = (ec != 0);
            CloseHandle(t);
        }
        VirtualFreeEx(h, mem, 0, MEM_RELEASE);
    }
    CloseHandle(h);
    return ok;
}

// Inject into every Discord.exe process (main + renderers/utilities). Voice networking
// lives in a renderer for the official client, so injecting only the main process is not enough.
static int InjectAll() {
    int n = 0;
    std::vector<DWORD> pids = FindDiscordPids();
    for (size_t i = 0; i < pids.size(); i++)
        if (!IsLoaded(pids[i]) && Inject(pids[i])) n++;
    return n;
}

static std::string ReadTail() {
    HANDLE f = CreateFileA(g_logPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return "(no log yet)";
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    long long n = sz.QuadPart, start = n > 12000 ? n - 12000 : 0;
    LARGE_INTEGER li; li.QuadPart = start; SetFilePointerEx(f, li, 0, FILE_BEGIN);
    static char buf[12001]; DWORD rd = 0;
    ReadFile(f, buf, 12000, &rd, 0); buf[rd] = 0; CloseHandle(f);
    return std::string(buf);
}

static void SetChecked(HWND c, bool on) { SendMessageA(c, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
static bool IsChecked(HWND c) { return SendMessageA(c, BM_GETCHECK, 0, 0) == BST_CHECKED; }

static void LoadProxyFields() {
    char b[64];
    RegGetStr("TcpFromHost", b, sizeof(b), "127.0.0.1"); SetWindowTextA(hFromHost, b);
    RegGetStr("TcpToHost",   b, sizeof(b), "127.0.0.1"); SetWindowTextA(hToHost, b);
    RegGetStr("SocksHost",   b, sizeof(b), "127.0.0.1"); SetWindowTextA(hSocksHost, b);
    wsprintfA(b, "%lu", RegGet("TcpFromPort", 10810)); SetWindowTextA(hFromPort, b);
    wsprintfA(b, "%lu", RegGet("TcpToPort",   10953)); SetWindowTextA(hToPort, b);
    wsprintfA(b, "%lu", RegGet("SocksPort",   10952)); SetWindowTextA(hSocksPort, b);
}

static void ApplyProxy() {
    char fh[64], th[64], sh[64], pb[16];
    GetWindowTextA(hFromHost, fh, sizeof(fh));
    GetWindowTextA(hToHost,   th, sizeof(th));
    GetWindowTextA(hSocksHost, sh, sizeof(sh));
    GetWindowTextA(hFromPort, pb, sizeof(pb)); DWORD fp = (DWORD)atoi(pb);
    GetWindowTextA(hToPort,   pb, sizeof(pb)); DWORD tp = (DWORD)atoi(pb);
    GetWindowTextA(hSocksPort, pb, sizeof(pb)); DWORD sp = (DWORD)atoi(pb);
    if (fp < 1 || fp > 65535) fp = 10810;
    if (tp < 1 || tp > 65535) tp = 10953;
    if (sp < 1 || sp > 65535) sp = 10952;
    if (!fh[0]) strcpy(fh, "127.0.0.1");
    if (!th[0]) strcpy(th, "127.0.0.1");
    if (!sh[0]) strcpy(sh, "127.0.0.1");
    RegSetStr("TcpFromHost", fh);
    RegSetStr("TcpToHost",   th);
    RegSetStr("SocksHost",   sh);
    RegSet("TcpFromPort", fp);
    RegSet("TcpToPort",   tp);
    RegSet("SocksPort",   sp);
    wsprintfA(pb, "%lu", fp); SetWindowTextA(hFromPort, pb);
    wsprintfA(pb, "%lu", tp); SetWindowTextA(hToPort, pb);
    wsprintfA(pb, "%lu", sp); SetWindowTextA(hSocksPort, pb);
    SetWindowTextA(hStInfo, "Proxy settings applied (the DLL picks them up within ~1s).");
}

static void ResetProxy() {
    RegSetStr("TcpFromHost", "127.0.0.1");
    RegSetStr("TcpToHost",   "127.0.0.1");
    RegSetStr("SocksHost",   "127.0.0.1");
    RegSet("TcpFromPort", 10810);
    RegSet("TcpToPort",   10953);
    RegSet("SocksPort",   10952);
    LoadProxyFields();
    SetWindowTextA(hStInfo, "Proxy settings reset to defaults.");
}

static void Refresh(HWND hwnd) {
    g_target = (int)RegGet("TargetClient", 0);
    std::vector<DWORD> pids = FindDiscordPids();
    g_total = (int)pids.size();
    g_pid = pids.empty() ? 0 : pids[0];
    int loaded = 0;
    for (size_t i = 0; i < pids.size(); i++) if (IsLoaded(pids[i])) loaded++;
    g_loadedN = loaded;
    g_loaded = (loaded > 0);
    g_master = RegGet("Enabled", 1) != 0;

    char b[200];
    const char* tn = g_target ? "Discord Phoenix" : "Normal Discord";
    wsprintfA(b, "Target: %s   Discord:  %s", tn, g_total ? "running" : "not running");
    if (g_total) wsprintfA(b + strlen(b), " (%d process%s)", g_total, g_total == 1 ? "" : "es");
    SetWindowTextA(hStDiscord, b);
    if (g_total == 0) SetWindowTextA(hStHook, "Hook DLL:  not injected");
    else if (loaded == g_total) { wsprintfA(b, "Hook DLL:  loaded in all %d processes", g_total); SetWindowTextA(hStHook, b); }
    else { wsprintfA(b, "Hook DLL:  loaded in %d/%d processes", loaded, g_total); SetWindowTextA(hStHook, b); }
    SetWindowTextA(hStMaster, g_master ? "Master:  ENABLED"
                                        : "Master:  DISABLED");
    SetWindowTextA(hToggle, g_master ? "Disable" : "Enable");
    SetChecked(hTgtNormal, g_target == 0);
    SetChecked(hTgtPhoenix, g_target == 1);
    SetChecked(hTcp, RegGet("TcpRewrite", 1) != 0);
    SetChecked(hUdp, RegGet("UdpRelay", 1) != 0);
    SetChecked(hTunnel, RegGet("TcpTunnel", 1) != 0);

    std::string tail = ReadTail();
    if (tail != g_lastLog) {
        g_lastLog = tail;
        SetWindowTextA(hLog, tail.c_str());
        SendMessageA(hLog, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
        SendMessageA(hLog, EM_SCROLLCARET, 0, 0);
    }
}

static bool GetLaunchPath(char* out, DWORD n) {
    if (g_target == 1) {
        char base[MAX_PATH];
        if (GetEnvironmentVariableA("LOCALAPPDATA", base, MAX_PATH)) {
            snprintf(out, n, "%s\\DiscordPhoenix\\app\\Discord.exe", base);
            return true;
        }
        return false;
    }
    // Prefer a running normal-client process path.
    std::vector<DWORD> pids = FindDiscordPids();
    for (size_t i = 0; i < pids.size(); i++)
        if (GetProcPath(pids[i], out, n)) return true;
    // Else scan %LOCALAPPDATA%\Discord\app-* for the newest install.
    char base[MAX_PATH];
    if (GetEnvironmentVariableA("LOCALAPPDATA", base, MAX_PATH)) {
        char pat[MAX_PATH];
        snprintf(pat, sizeof(pat), "%s\\Discord\\app-*", base);
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            char best[MAX_PATH] = ""; FILETIME bt; memset(&bt, 0, sizeof(bt));
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    CompareFileTime(&fd.ftLastWriteTime, &bt) > 0) {
                    bt = fd.ftLastWriteTime;
                    strncpy(best, fd.cFileName, MAX_PATH - 1);
                    best[MAX_PATH - 1] = 0;
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
            if (best[0]) { snprintf(out, n, "%s\\Discord\\%s\\Discord.exe", base, best); return true; }
        }
    }
    return false;
}

static DWORD WINAPI RestartThread(LPVOID param) {
    HWND hwnd = (HWND)param;
    g_target = (int)RegGet("TargetClient", 0);
    SetWindowTextA(hStInfo, g_target ? "Restarting Discord Phoenix..." : "Restarting Discord...");
    char launch[MAX_PATH];
    if (!GetLaunchPath(launch, sizeof(launch))) {
        SetWindowTextA(hStInfo, g_target ? "Discord Phoenix not found" : "Discord not found");
        return 1;
    }
    const char* kill[] = { "Discord.exe", "discord_media.exe",
                           "Discord Phoenix Crash Handler.exe", "DiscordSystemHelper.exe" };
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe; pe.dwSize = sizeof(pe);
        if (Process32First(s, &pe)) {
            do {
                bool nameMatch = false;
                for (int i = 0; i < 4; i++)
                    if (_stricmp(pe.szExeFile, kill[i]) == 0) { nameMatch = true; break; }
                if (nameMatch) {
                    char path[MAX_PATH];
                    if (GetProcPath(pe.th32ProcessID, path, sizeof(path)) && PathIsTarget(path)) {
                        HANDLE h = OpenProcess(PROCESS_TERMINATE, 0, pe.th32ProcessID);
                        if (h) { TerminateProcess(h, 0); CloseHandle(h); }
                    }
                }
            } while (Process32Next(s, &pe));
        }
        CloseHandle(s);
    }
    Sleep(1800);
    STARTUPINFOA si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    // Route Chromium's own network stack (UI/API/gateway/CDN) through the SOCKS proxy.
    // Chromium ignores our getaddrinfo hook, so without this the main window dials the
    // poisoned/DPI-reset discord.com directly and stays blank.
    char cmd[MAX_PATH + 160];
    if (RegGet("Enabled", 1)) {
        char socksHost[64]; RegGetStr("SocksHost", socksHost, sizeof(socksHost), "127.0.0.1");
        snprintf(cmd, sizeof(cmd), "\"%s\" --proxy-server=socks5://%s:%lu",
                 launch, socksHost, (unsigned long)RegGet("SocksPort", 10952));
    } else {
        snprintf(cmd, sizeof(cmd), "\"%s\"", launch);
    }
    cmd[sizeof(cmd) - 1] = 0;
    if (CreateProcessA(launch, cmd, 0, 0, 0, 0, 0, 0, &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    Sleep(6000);
    // Only auto-inject when the user opted in via the Auto-inject toggle.
    if (RegGet("AutoInject", 0) && RegGet("Enabled", 1))
        InjectAll();
    PostMessage(hwnd, WM_RESTARTED, 0, 0);
    return 0;
}

// ---------------- window ----------------
static HWND Mk(const char* cls, const char* text, DWORD style, int x, int y, int w, int h,
               HWND parent, int id) {
    HWND c = CreateWindowExA(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                             parent, (HMENU)(INT_PTR)id, GetModuleHandleA(0), 0);
    SendMessageA(c, WM_SETFONT, (WPARAM)hFont, TRUE);
    return c;
}

static void BuildUI(HWND hwnd) {
    hStDiscord = Mk("STATIC", "Discord:  ...", SS_LEFT, 14, 12, 560, 20, hwnd, IDC_ST_DISCORD);
    hStHook    = Mk("STATIC", "Hook DLL:  ...", SS_LEFT, 14, 34, 560, 20, hwnd, IDC_ST_HOOK);
    hStMaster  = Mk("STATIC", "Master:  ...", SS_LEFT, 14, 56, 560, 20, hwnd, IDC_ST_MASTER);

    hInject  = Mk("BUTTON", "Inject",  BS_PUSHBUTTON, 14, 86, 110, 30, hwnd, IDC_INJECT);
    hToggle  = Mk("BUTTON", "Disable", BS_PUSHBUTTON, 132, 86, 110, 30, hwnd, IDC_TOGGLE);
    hRestart = Mk("BUTTON", "Restart Discord", BS_PUSHBUTTON, 250, 86, 150, 30, hwnd, IDC_RESTART);

    // ---- Target client selector ----
    Mk("STATIC", "Target client:", SS_LEFT, 14, 128, 92, 20, hwnd, 0);
    hTgtNormal  = Mk("BUTTON", "Normal Discord",  BS_AUTORADIOBUTTON | WS_GROUP, 108, 126, 150, 22, hwnd, IDC_TGT_NORMAL);
    hTgtPhoenix = Mk("BUTTON", "Discord Phoenix", BS_AUTORADIOBUTTON,            268, 126, 150, 22, hwnd, IDC_TGT_PHOENIX);

    hAuto = Mk("BUTTON", "Auto-inject after Discord restart  (opt-in, off by default)",
               BS_AUTOCHECKBOX | WS_GROUP, 14, 152, 560, 22, hwnd, IDC_AUTO);
    hTcp  = Mk("BUTTON", "Voice gateway via HTTP proxy (TCP rewrite: source -> destination)",
               BS_AUTOCHECKBOX, 14, 176, 560, 22, hwnd, IDC_TCP);
    hUdp  = Mk("BUTTON", "Voice media via SOCKS5 (UDP relay)",
               BS_AUTOCHECKBOX, 14, 200, 560, 22, hwnd, IDC_UDP);
    hTunnel = Mk("BUTTON", "Discord updates via proxy (update/CDN TCP tunnel through Discord proxy)",
                 BS_AUTOCHECKBOX, 14, 224, 560, 22, hwnd, IDC_TUNNEL);

    hStInfo = Mk("STATIC", "", SS_LEFT, 14, 250, 560, 18, hwnd, IDC_ST_INFO);

    // ---- Proxy settings group ----
    Mk("BUTTON", "Proxy settings  (registry: HKCU\\Software\\DiscordVoiceProxy)",
       BS_GROUPBOX, 10, 272, 574, 158, hwnd, 0);

    int ly = 294, hostx = 270, portx = 452;
    Mk("STATIC", "Discord proxy  (TCP address Discord dials)", SS_LEFT, 24, ly + 4, 240, 18, hwnd, 0);
    Mk("STATIC", "host:", SS_LEFT, hostx, ly + 4, 34, 18, hwnd, 0);
    hFromHost  = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL, hostx + 36, ly, 118, 22, hwnd, IDC_FROMHOST);
    Mk("STATIC", "port:", SS_LEFT, portx, ly + 4, 34, 18, hwnd, 0);
    hFromPort  = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER, portx + 36, ly, 74, 22, hwnd, IDC_FROMPORT);

    ly += 32;
    Mk("STATIC", "Voice HTTP proxy  (allows voice port)", SS_LEFT, 24, ly + 4, 240, 18, hwnd, 0);
    Mk("STATIC", "host:", SS_LEFT, hostx, ly + 4, 34, 18, hwnd, 0);
    hToHost    = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL, hostx + 36, ly, 118, 22, hwnd, IDC_TOHOST);
    Mk("STATIC", "port:", SS_LEFT, portx, ly + 4, 34, 18, hwnd, 0);
    hToPort    = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER, portx + 36, ly, 74, 22, hwnd, IDC_TOPORT);

    ly += 32;
    Mk("STATIC", "Media SOCKS5  (UDP relay)", SS_LEFT, 24, ly + 4, 240, 18, hwnd, 0);
    Mk("STATIC", "host:", SS_LEFT, hostx, ly + 4, 34, 18, hwnd, 0);
    hSocksHost = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL, hostx + 36, ly, 118, 22, hwnd, IDC_SOCKSHOST);
    Mk("STATIC", "port:", SS_LEFT, portx, ly + 4, 34, 18, hwnd, 0);
    hSocksPort = Mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER, portx + 36, ly, 74, 22, hwnd, IDC_SOCKSPORT);

    hApply = Mk("BUTTON", "Apply proxy settings", BS_PUSHBUTTON, 24, 388, 160, 28, hwnd, IDC_APPLY);
    hReset = Mk("BUTTON", "Reset defaults",       BS_PUSHBUTTON, 192, 388, 140, 28, hwnd, IDC_RESET);
    Mk("BUTTON", "Instructions...",               BS_PUSHBUTTON, 360, 388, 150, 28, hwnd, IDC_HELPBTN);

    Mk("STATIC", "Runtime log:", SS_LEFT, 14, 440, 200, 18, hwnd, 0);
    hLog = Mk("EDIT", "", WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
              14, 460, 550, 318, hwnd, IDC_LOG);
    SendMessageA(hLog, WM_SETFONT, (WPARAM)hMono, TRUE);
}

static const char* QUICK_TEXT =
"Quick setup - one SOCKS5 proxy that supports UDP:\r\n"
"  1) Put that host:port in \"Media SOCKS5\" and in \"Discord proxy\".\r\n"
"  2) Leave \"Voice HTTP proxy\" at its default.\r\n"
"     (It is ignored when TCP rewrite is off.)\r\n"
"  3) Turn OFF \"Voice gateway via HTTP proxy (TCP rewrite)\".\r\n"
"  4) Click \"Apply proxy settings\".\r\n"
"  5) Click \"Restart Discord\" - it launches Discord with\r\n"
"     --proxy-server=socks5://<Media SOCKS5>, so the UI/API/gateway/CDN go\r\n"
"     through the proxy too (fixes a blank window stuck on \"Starting\").\r\n"
"     The Discord shortcut carries the same flag for normal launches.";

static const char* HELP_TEXT =
"How the three proxy fields work\r\n"
"================================\r\n"
"\r\n"
"'Hysteria' below is only an example. Any TCP proxy that allows the voice\r\n"
"port (an HTTP proxy via CONNECT, or a SOCKS5 proxy) can be used for the\r\n"
"gateway. UDP media is different: it needs a SOCKS5 proxy - HTTP proxies are\r\n"
"TCP-only (CONNECT) and cannot carry UDP.\r\n"
"\r\n"
"These are NOT three separate proxies. Each field has a different job:\r\n"
"\r\n"
"1) Discord proxy  (TcpFrom)\r\n"
"   The proxy address Discord is configured to dial for TCP. A SOCKS5 proxy\r\n"
"   works fine here: TCP works, and UDP works too (SOCKS5 supports UDP), so\r\n"
"   it will not cause any problem. UDP media is handled by the Media SOCKS5\r\n"
"   relay below, so this field does not affect UDP.\r\n"
"   (If you enable 'TCP rewrite', keep Voice HTTP proxy = the same address;\r\n"
"   pointing it elsewhere would redirect Discord's SOCKS5 connection and\r\n"
"   break TCP.)\r\n"
"\r\n"
"2) Voice HTTP proxy  (TcpTo)\r\n"
"   If a TCP connect matches TcpFrom, it is redirected here.\r\n"
"   Must be an HTTP proxy (Discord speaks HTTP CONNECT to it). This is TCP\r\n"
"   only - an HTTP proxy cannot carry UDP.\r\n"
"\r\n"
"3) Media SOCKS5\r\n"
"   Used by the UDP relay (SOCKS5 UDP ASSOCIATE). Must be a SOCKS5 proxy.\r\n"
"   This is the field that actually carries Discord's voice media (UDP).\r\n"
"\r\n"
"Example: one SOCKS5 proxy (e.g. Hysteria2) at 127.0.0.1:10952:\r\n"
"  - Media SOCKS5 = 127.0.0.1 : 10952\r\n"
"  - Turn OFF 'Voice gateway via HTTP proxy (TCP rewrite)'\r\n"
"  - Point Discord's own proxy (or the system proxy) to the same SOCKS5,\r\n"
"    so Discord's TCP voice gateway also goes through it.\r\n"
"    The hook only tunnels the UDP media; it does not proxy Discord's TCP.\r\n"
"\r\n"
"Is it safe to put 127.0.0.1:10952 in all three fields?\r\n"
"  Yes - when Discord proxy == Voice HTTP proxy the redirect is a no-op, so\r\n"
"  nothing breaks. But it is pointless: only Media SOCKS5 actually acts as a\r\n"
"  proxy. The two TCP fields only matter when Discord uses an HTTP proxy that\r\n"
"  blocks the voice port (2083) and you redirect it to an HTTP proxy that\r\n"
"  allows that port.\r\n"
"\r\n"
"Avoid these combinations:\r\n"
"  - Discord proxy = the SOCKS5 port, but Voice HTTP proxy = a DIFFERENT port.\r\n"
"    This redirects Discord's real SOCKS5 connections to a non-SOCKS endpoint\r\n"
"    and breaks voice.\r\n"
"  - Putting an HTTP proxy address in the Media SOCKS5 field: the UDP relay\r\n"
"    handshake will fail.\r\n"
"\r\n"
"Example values (a VPN client's HTTP proxy + Hysteria):\r\n"
"  Discord proxy    127.0.0.1:10810  (HTTP proxy Discord dials for TCP)\r\n"
"  Voice HTTP proxy 127.0.0.1:10953  (e.g. Hysteria HTTP, allows port 2083)\r\n"
"  Media SOCKS5     127.0.0.1:10952  (e.g. Hysteria SOCKS5, UDP relay)\r\n"
"\r\n"
"Discord updates\r\n"
"===============\r\n"
"Discord's updater (updater.node) downloads from updates.discord.com and\r\n"
"*.discordapp.net DIRECTLY, ignoring Discord's own proxy - this is why updates\r\n"
"fail in filtered countries even when chat/voice work. When 'Discord updates\r\n"
"via proxy' is ticked, the hook tunnels those direct TCP connections through\r\n"
"the 'Discord proxy' endpoint (SOCKS5 CONNECT, or HTTP CONNECT if it is an\r\n"
"HTTP proxy). Update hostnames are resolved to 127.0.0.1 and a local :443\r\n"
"sink recovers the real host from the TLS SNI, so the tunnel still works when\r\n"
"local DNS returns a poisoned/private IP and regardless of which connect API\r\n"
"the updater uses (the proxy resolves the real hostname). Only update/CDN\r\n"
"hosts are tunneled; all other Discord TCP is untouched.\r\n"
"So: just make sure 'Discord proxy' points to the proxy that works when your\r\n"
"VPN is OFF (e.g. your Hysteria SOCKS5), and updates download without a VPN.\r\n"
"\r\n"
"Discord UI / main window (blank or stuck on 'Starting')\r\n"
"======================================================\r\n"
"Discord's main window, API and CDN load from discord.com, which is\r\n"
"DNS-poisoned (e.g. 10.10.34.36) or DPI-reset in filtered countries.\r\n"
"Chromium's network stack uses its own async DNS and ignores the hook's\r\n"
"getaddrinfo rewrite, so that traffic never reaches the tunnel and the\r\n"
"window stays blank. The fix is to point Chromium itself at the SOCKS5 proxy:\r\n"
"'Restart Discord' launches it with\r\n"
"  --proxy-server=socks5://<Media SOCKS5>\r\n"
"which routes the UI/API/gateway/CDN through the proxy (remote DNS, QUIC off).\r\n"
"To make normal shortcut launches work too, add the same switch to the\r\n"
"shortcut's target arguments, e.g.:\r\n"
"  Discord.exe --processStart Discord.exe --proxy-server=socks5://127.0.0.1:10952\r\n";

static HFONT g_helpBold = NULL;
static INT_PTR CALLBACK HelpProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        SetDlgItemTextA(dlg, IDC_HELP_TEXT, HELP_TEXT);
        SetDlgItemTextA(dlg, IDC_HELP_QUICK, QUICK_TEXT);
        HFONT base = (HFONT)SendMessageA(dlg, WM_GETFONT, 0, 0);
        LOGFONTA lf;
        if (base && GetObjectA(base, sizeof(lf), &lf)) {
            lf.lfWeight = FW_BOLD;
            g_helpBold = CreateFontIndirectA(&lf);
            if (g_helpBold)
                SendDlgItemMessageA(dlg, IDC_HELP_QUICK, WM_SETFONT, (WPARAM)g_helpBold, TRUE);
        }
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    case WM_CLOSE:
        EndDialog(dlg, 0);
        return TRUE;
    case WM_DESTROY:
        if (g_helpBold) { DeleteObject(g_helpBold); g_helpBold = NULL; }
        break;
    }
    return FALSE;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        hFont = CreateFontA(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                            CLEARTYPE_QUALITY, 0, "Segoe UI");
        hMono = CreateFontA(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                            CLEARTYPE_QUALITY, 0, "Consolas");
        hWhite = CreateSolidBrush(RGB(255, 255, 255));
        BuildUI(hwnd);
        // Seed defaults so the DLL always has explicit values.
        RegSet("Enabled",    RegGet("Enabled", 1) != 0 ? 1 : 0);
        RegSet("TcpRewrite", RegGet("TcpRewrite", 1) != 0 ? 1 : 0);
        RegSet("UdpRelay",   RegGet("UdpRelay", 1) != 0 ? 1 : 0);
        RegSet("TcpTunnel",  RegGet("TcpTunnel", 1) != 0 ? 1 : 0);
        // Auto-inject is OPT-IN: default off, persisted across runs.
        RegSet("AutoInject", RegGet("AutoInject", 0) ? 1 : 0);
        SetChecked(hAuto, RegGet("AutoInject", 0) != 0);
        // Target client: 0 = Normal Discord, 1 = Discord Phoenix (persisted).
        RegSet("TargetClient", RegGet("TargetClient", 0) ? 1 : 0);
        SetChecked(hTgtNormal,  RegGet("TargetClient", 0) == 0);
        SetChecked(hTgtPhoenix, RegGet("TargetClient", 0) == 1);
        LoadProxyFields();
        Refresh(hwnd);
        SetTimer(hwnd, TIMER_ID, 1000, 0);
        return 0;
    }
    case WM_TIMER: {
        Refresh(hwnd);
        // Keep every target process hooked once injection is active: Phoenix spawns its
        // voice engine (discord_media.exe) only when a call starts, after the user clicked
        // Inject. Also honor the explicit Auto-inject-after-restart opt-in.
        bool sticky = g_loadedN > 0;
        if (g_master && g_total > 0 && g_loadedN < g_total && (sticky || IsChecked(hAuto))) {
            DWORD now = GetTickCount();
            if (now - g_lastInject > 3000) {
                g_lastInject = now;
                InjectAll();
                Refresh(hwnd);
            }
        }
        return 0;
    }
    case WM_RESTARTED:
        Refresh(hwnd);
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDC_INJECT) {
            Refresh(hwnd);
            InjectAll();
            Refresh(hwnd);
        } else if (id == IDC_TOGGLE) {
            Refresh(hwnd);
            bool nv = !g_master;
            RegSet("Enabled", nv ? 1 : 0);
            if (nv) InjectAll();
            Refresh(hwnd);
        } else if (id == IDC_TCP) {
            RegSet("TcpRewrite", IsChecked(hTcp) ? 1 : 0);
        } else if (id == IDC_UDP) {
            RegSet("UdpRelay", IsChecked(hUdp) ? 1 : 0);
        } else if (id == IDC_TUNNEL) {
            RegSet("TcpTunnel", IsChecked(hTunnel) ? 1 : 0);
        } else if (id == IDC_AUTO) {
            RegSet("AutoInject", IsChecked(hAuto) ? 1 : 0);
        } else if (id == IDC_TGT_NORMAL) {
            RegSet("TargetClient", 0);
            Refresh(hwnd);
        } else if (id == IDC_TGT_PHOENIX) {
            RegSet("TargetClient", 1);
            Refresh(hwnd);
        } else if (id == IDC_APPLY) {
            ApplyProxy();
        } else if (id == IDC_RESET) {
            ResetProxy();
        } else if (id == IDC_HELPBTN) {
            DialogBoxA(GetModuleHandleA(0), MAKEINTRESOURCEA(IDD_HELP), hwnd, HelpProc);
        } else if (id == IDC_RESTART) {
            EnableWindow(hRestart, FALSE);
            CreateThread(0, 0, RestartThread, hwnd, 0, 0);
        }
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        if ((HWND)lp == hLog) {
            SetBkColor(dc, RGB(255, 255, 255));
            return (LRESULT)hWhite;
        }
        break;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = 600;
        mm->ptMinTrackSize.y = 814;
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    InitPaths();
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSA wc; memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "DiscordVoiceProxyCtl";
    wc.hIcon = LoadIcon(0, IDI_APPLICATION);
    RegisterClassA(&wc);

    RECT r = { 0, 0, 600, 792 };
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    HWND hwnd = CreateWindowA("DiscordVoiceProxyCtl", "Discord Voice Proxy",
                              WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top, 0, 0, inst, 0);
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG m;
    while (GetMessage(&m, 0, 0, 0)) { TranslateMessage(&m); DispatchMessage(&m); }
    return 0;
}
