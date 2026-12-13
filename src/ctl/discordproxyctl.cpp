// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 2sulraw
//
// discord-voice-proxy.exe - native Win32 control panel for Discord Voice Proxy.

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

#include "../ui/obsidian_ui.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")

#define REGKEY   "Software\\DiscordVoiceProxy"
#define DLLNAME  "discord_hook.dll"
static char g_dllPath[MAX_PATH];
static char g_logPath[MAX_PATH];

// Control IDs
#define IDC_TAB_CTRL    1001
#define IDC_TAB_LOG     1002
#define IDC_HELPBTN     1003
#define IDC_INJECT      1004
#define IDC_RESTART     1005
#define IDC_TOGGLE      1006
#define IDC_TGT_NORMAL  1007
#define IDC_TGT_PHOENIX 1008
#define IDC_UDP         1009
#define IDC_TUNNEL      1010
#define IDC_TCP         1011
#define IDC_AUTO        1012
#define IDC_SOCKSHOST   1020
#define IDC_SOCKSPORT   1021
#define IDC_FROMHOST    1022
#define IDC_FROMPORT    1023
#define IDC_TOHOST      1024
#define IDC_TOPORT      1025
#define IDC_APPLY       1026
#define IDC_RESET       1027
#define IDC_LOG         1028
#define IDC_LOG_COPY    1029
#define IDC_LOG_CLEAR   1030
#define IDC_HELP_TEXT   2001

#define TIMER_ID        1
#define WM_RESTARTED    (WM_APP + 1)

static const int WIN_W  = 548;
static const int WIN_H  = 536;
static const int HELP_W = 540;
static const int HELP_H = 516;

static obsidian::Context g_ui;

static HWND g_hwnd = NULL, g_helpHwnd = NULL;
static HWND hTabCtrl, hTabLog, hHelpBtn;
static HWND hInject, hRestart, hToggle, hTgtNormal, hTgtPhoenix;
static HWND hUdp, hTunnel, hTcp, hAuto;
static HWND hSocksHost, hSocksPort, hFromHost, hFromPort, hToHost, hToPort;
static HWND hApply, hReset, hLog, hLogCopy, hLogClear;
static HWND hHelpEdit = NULL, hHelpClose = NULL;

static DWORD  g_pid = 0;
static bool   g_loaded = false, g_master = true;
static int    g_total = 0, g_loadedN = 0;
static int    g_target = 0;
static int    g_activeTab = 0; // 0 = Control, 1 = Log
static DWORD  g_lastInject = 0;
static bool   g_restarting = false;
static std::string g_lastLog;
static std::string g_statusMsg = "Ready";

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
static bool PathIsTarget(const char* path) {
    if (g_target == 1) return IContains(path, "DiscordPhoenix");
    return IContains(path, "\\Discord\\app-");
}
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
    if (f == INVALID_HANDLE_VALUE) return "No log entries yet.";
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    long long n = sz.QuadPart, start = n > 12000 ? n - 12000 : 0;
    LARGE_INTEGER li; li.QuadPart = start; SetFilePointerEx(f, li, 0, FILE_BEGIN);
    static char buf[12001]; DWORD rd = 0;
    ReadFile(f, buf, 12000, &rd, 0); buf[rd] = 0; CloseHandle(f);
    return rd ? std::string(buf) : std::string("No log entries yet.");
}

static void SetStatus(const char* msg) {
    g_statusMsg = msg ? msg : "";
    if (g_hwnd) {
        RECT r = { 0, WIN_H - 32, WIN_W, WIN_H };
        InvalidateRect(g_hwnd, &r, FALSE);
    }
}

static void LoadProxyFields() {
    char b[64];
    RegGetStr("SocksHost",   b, sizeof(b), "127.0.0.1"); SetWindowTextA(hSocksHost, b);
    RegGetStr("TcpFromHost", b, sizeof(b), "127.0.0.1"); SetWindowTextA(hFromHost, b);
    RegGetStr("TcpToHost",   b, sizeof(b), "127.0.0.1"); SetWindowTextA(hToHost, b);
    wsprintfA(b, "%lu", RegGet("SocksPort",   10952)); SetWindowTextA(hSocksPort, b);
    wsprintfA(b, "%lu", RegGet("TcpFromPort", 10810)); SetWindowTextA(hFromPort, b);
    wsprintfA(b, "%lu", RegGet("TcpToPort",   10953)); SetWindowTextA(hToPort, b);
}

static void ApplyProxy() {
    char fh[64], th[64], sh[64], pb[16];
    GetWindowTextA(hFromHost,  fh, sizeof(fh));
    GetWindowTextA(hToHost,    th, sizeof(th));
    GetWindowTextA(hSocksHost, sh, sizeof(sh));
    GetWindowTextA(hFromPort,  pb, sizeof(pb)); DWORD fp = (DWORD)atoi(pb);
    GetWindowTextA(hToPort,    pb, sizeof(pb)); DWORD tp = (DWORD)atoi(pb);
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
    wsprintfA(pb, "%lu", sp); SetWindowTextA(hSocksPort, pb);
    wsprintfA(pb, "%lu", fp); SetWindowTextA(hFromPort, pb);
    wsprintfA(pb, "%lu", tp); SetWindowTextA(hToPort, pb);
    SetStatus("Proxy endpoints saved — hook reloads within ~1s");
}

static void ResetProxy() {
    RegSetStr("TcpFromHost", "127.0.0.1");
    RegSetStr("TcpToHost",   "127.0.0.1");
    RegSetStr("SocksHost",   "127.0.0.1");
    RegSet("TcpFromPort", 10810);
    RegSet("TcpToPort",   10953);
    RegSet("SocksPort",   10952);
    LoadProxyFields();
    SetStatus("Proxy endpoints reset to defaults");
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

    g_ui.SetChecked(hToggle, g_master);
    g_ui.SetChecked(hTgtNormal, g_target == 0);
    g_ui.SetChecked(hTgtPhoenix, g_target == 1);
    g_ui.SetChecked(hUdp, RegGet("UdpRelay", 1) != 0);
    g_ui.SetChecked(hTunnel, RegGet("TcpTunnel", 1) != 0);
    g_ui.SetChecked(hTcp, RegGet("TcpRewrite", 1) != 0);
    g_ui.SetChecked(hAuto, RegGet("AutoInject", 0) != 0);

    SetWindowTextA(hInject, (g_total > 0 && g_loadedN == g_total) ? "Hooked" : "Inject Hook");
    InvalidateRect(hInject, NULL, FALSE);

    std::string tail = ReadTail();
    if (tail != g_lastLog) {
        g_lastLog = tail;
        SetWindowTextA(hLog, tail.c_str());
        SendMessageA(hLog, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
        SendMessageA(hLog, EM_SCROLLCARET, 0, 0);
    }

    RECT rTop = { 0, 56, WIN_W, 195 };
    InvalidateRect(hwnd, &rTop, FALSE);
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
    std::vector<DWORD> pids = FindDiscordPids();
    for (size_t i = 0; i < pids.size(); i++)
        if (GetProcPath(pids[i], out, n)) return true;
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
    char launch[MAX_PATH];
    if (!GetLaunchPath(launch, sizeof(launch))) {
        g_restarting = false;
        PostMessage(hwnd, WM_RESTARTED, 1, 0);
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
    if (RegGet("AutoInject", 0) && RegGet("Enabled", 1))
        InjectAll();
    PostMessage(hwnd, WM_RESTARTED, 0, 0);
    return 0;
}

static void SetTab(int tab) {
    g_activeTab = tab;
    g_ui.SetChecked(hTabCtrl, tab == 0);
    g_ui.SetChecked(hTabLog, tab == 1);

    int showCtrl = (tab == 0) ? SW_SHOW : SW_HIDE;
    int showLog  = (tab == 1) ? SW_SHOW : SW_HIDE;

    HWND ctrlItems[] = {
        hInject, hRestart, hToggle, hTgtNormal, hTgtPhoenix,
        hUdp, hTunnel, hTcp, hAuto,
        hSocksHost, hSocksPort, hFromHost, hFromPort, hToHost, hToPort, hApply, hReset
    };
    for (size_t i = 0; i < sizeof(ctrlItems) / sizeof(ctrlItems[0]); i++)
        ShowWindow(ctrlItems[i], showCtrl);

    ShowWindow(hLog, showLog);
    ShowWindow(hLogCopy, showLog);
    ShowWindow(hLogClear, showLog);
    InvalidateRect(g_hwnd, NULL, TRUE);
}

static void BuildUI(HWND hwnd) {
    using obsidian::ControlKind;

    // Header
    hTabCtrl = g_ui.CreateTab(hwnd, IDC_TAB_CTRL, "Control", 344, 14, 78, 28, true);
    hTabLog  = g_ui.CreateTab(hwnd, IDC_TAB_LOG,  "Log",     426, 14, 66, 28, false);
    hHelpBtn = g_ui.CreateButton(hwnd, IDC_HELPBTN, "?", 500, 14, 30, 28, ControlKind::SubtleButton, true);

    // Card 1: Status & Actions
    hToggle     = g_ui.CreatePillToggle(hwnd, IDC_TOGGLE, 450, 82, 62, 24, "ON", "OFF", true);
    hInject     = g_ui.CreateButton(hwnd, IDC_INJECT,  "Inject Hook",     34, 142, 118, 32, ControlKind::PrimaryButton);
    hRestart    = g_ui.CreateButton(hwnd, IDC_RESTART, "Restart Discord",160, 142, 134, 32, ControlKind::SecondaryButton);
    hTgtNormal  = g_ui.CreateSegmentedOption(hwnd, IDC_TGT_NORMAL,  "Discord", 362, 144, 74, 28, true);
    hTgtPhoenix = g_ui.CreateSegmentedOption(hwnd, IDC_TGT_PHOENIX, "Phoenix", 438, 144, 74, 28, false);

    // Card 2: Proxy Endpoints
    hReset = g_ui.CreateButton(hwnd, IDC_RESET, "Reset", 456, 214, 56, 22, ControlKind::SubtleButton);

    int rx = 258, ry = 248, rowH = 30;
    hSocksHost = g_ui.CreateInput(hwnd, IDC_SOCKSHOST, rx,       ry, 138, 18);
    hSocksPort = g_ui.CreateInput(hwnd, IDC_SOCKSPORT, rx + 158, ry,  62, 18, ES_NUMBER);

    ry += rowH;
    hFromHost  = g_ui.CreateInput(hwnd, IDC_FROMHOST,  rx,       ry, 138, 18);
    hFromPort  = g_ui.CreateInput(hwnd, IDC_FROMPORT,  rx + 158, ry,  62, 18, ES_NUMBER);

    ry += rowH;
    hToHost    = g_ui.CreateInput(hwnd, IDC_TOHOST,    rx,       ry, 138, 18);
    hToPort    = g_ui.CreateInput(hwnd, IDC_TOPORT,    rx + 158, ry,  62, 18, ES_NUMBER);

    hApply = g_ui.CreateButton(hwnd, IDC_APPLY, "Save & Apply", 402, 338, 110, 28, ControlKind::PrimaryButton);

    // Card 3: Routing Options
    hUdp    = g_ui.CreateSwitchRow(hwnd, IDC_UDP,    "UDP Media Relay", "Voice via SOCKS5",  34, 426, 228, 28, true);
    hTunnel = g_ui.CreateSwitchRow(hwnd, IDC_TUNNEL, "Update Tunnel",   "Updates via proxy",286, 426, 228, 28, true);
    hTcp    = g_ui.CreateSwitchRow(hwnd, IDC_TCP,    "TCP Redirect",    "Gateway redirect",  34, 460, 228, 28, false);
    hAuto   = g_ui.CreateSwitchRow(hwnd, IDC_AUTO,   "Auto-Inject",     "Hook on restart",  286, 460, 228, 28, false);

    // Tab 2: Log view
    hLogCopy  = g_ui.CreateButton(hwnd, IDC_LOG_COPY,  "Copy",  390, 76, 60, 24, ControlKind::SubtleButton);
    hLogClear = g_ui.CreateButton(hwnd, IDC_LOG_CLEAR, "Clear", 456, 76, 60, 24, ControlKind::SubtleButton);
    hLog = g_ui.CreateTextBox(hwnd, IDC_LOG, 30, 110, WIN_W - 60, 374, true, "");
    ShowWindow(hLog, SW_HIDE);
    ShowWindow(hLogCopy, SW_HIDE);
    ShowWindow(hLogClear, SW_HIDE);
}

static void PaintMain(HDC dc, RECT) {
    const auto& pal = g_ui.pal;
    g_ui.DrawHeader(dc, WIN_W, "Discord Voice Proxy", "Voice & Update Tunnel  |  x64");

    if (g_activeTab == 0) {
        // Card 1: Status & Actions
        g_ui.DrawCard(dc, { 18, 66, WIN_W - 18, 190 });

        char dTxt[64];
        if (g_total > 0) wsprintfA(dTxt, "Discord: Running (%d)", g_total);
        else strcpy(dTxt, "Discord: Offline");
        g_ui.DrawStatusItem(dc, 34, 84, 176, g_total > 0 ? pal.green : pal.grayDot, dTxt);

        COLORREF hookCol = (g_total == 0) ? pal.grayDot :
                           (g_loadedN == g_total) ? pal.accent :
                           (g_loadedN > 0) ? pal.amber : pal.red;
        char hTxt[64];
        if (g_total == 0) strcpy(hTxt, "Hook: Standby");
        else if (g_loadedN == g_total) wsprintfA(hTxt, "Hook: Active (%d/%d)", g_loadedN, g_total);
        else if (g_loadedN > 0) wsprintfA(hTxt, "Hook: Partial (%d/%d)", g_loadedN, g_total);
        else strcpy(hTxt, "Hook: Not Injected");
        g_ui.DrawStatusItem(dc, 220, 84, 215, hookCol, hTxt);

        obsidian::DrawDivider(dc, 34, WIN_W - 34, 124, pal.divider);

        RECT rTgtLbl = { 306, 144, 358, 172 };
        obsidian::DrawTextClip(dc, "Client:", rTgtLbl, pal.muted, g_ui.fontSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        // Card 2: Proxy Endpoints
        g_ui.DrawCard(dc, { 18, 204, WIN_W - 18, 376 }, "Proxy Endpoints");

        const char* lbls[3]  = { "Media SOCKS5", "Discord Proxy", "Voice HTTP" };
        const char* hints[3] = { "Voice UDP & UI", "TCP & Updates", "Gateway redirect" };
        int ry = 246;
        for (int i = 0; i < 3; i++) {
            RECT rL  = { 34,  ry, 140, ry + 22 };
            RECT rHi = { 142, ry, 246, ry + 22 };
            RECT rCol = { 398, ry, 412, ry + 22 };
            obsidian::DrawTextClip(dc, lbls[i],  rL,   pal.text,  g_ui.fontNorm,  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            obsidian::DrawTextClip(dc, hints[i], rHi,  pal.muted, g_ui.fontSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            obsidian::DrawTextClip(dc, ":",      rCol, pal.muted, g_ui.fontBold,  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            ry += 30;
        }
        g_ui.DrawInputFrame(dc, g_hwnd, hSocksHost); g_ui.DrawInputFrame(dc, g_hwnd, hSocksPort);
        g_ui.DrawInputFrame(dc, g_hwnd, hFromHost);  g_ui.DrawInputFrame(dc, g_hwnd, hFromPort);
        g_ui.DrawInputFrame(dc, g_hwnd, hToHost);    g_ui.DrawInputFrame(dc, g_hwnd, hToPort);

        // Card 3: Routing Options
        g_ui.DrawCard(dc, { 18, 390, WIN_W - 18, 498 }, "Routing Options");
    } else {
        // Log Card
        g_ui.DrawCard(dc, { 18, 66, WIN_W - 18, 498 }, "Hook Activity Log");
        g_ui.DrawBoxFrame(dc, { 29, 109, WIN_W - 29, 485 });
    }

    RECT rSt = { 20, WIN_H - 30, WIN_W - 20, WIN_H - 6 };
    obsidian::DrawTextClip(dc, g_statusMsg.c_str(), rSt, pal.muted, g_ui.fontSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

// ---------------- Help modal window ----------------
static const char* QUICK_LINES[4] = {
    "1. Enter your SOCKS5 host:port in \"Media SOCKS5\" and \"Discord Proxy\".",
    "2. Leave \"Voice HTTP\" at default if \"TCP Redirect\" is OFF.",
    "3. Click \"Save & Apply\" to persist endpoints.",
    "4. Click \"Restart Discord\" (sets --proxy-server) or \"Inject Hook\"."
};

static const char* HELP_TEXT =
"1) Media SOCKS5 (UDP relay + UI)\r\n"
"Used by the UDP media relay (SOCKS5 UDP ASSOCIATE) and by 'Restart Discord' for Chromium's --proxy-server flag. Must be a SOCKS5 proxy with UDP enabled.\r\n"
"\r\n"
"2) Discord Proxy (TCP & Updates)\r\n"
"The proxy Discord dials for TCP, and the tunnel endpoint used for updates.discord.com / *.discordapp.net when 'Update Tunnel' is enabled. Supports SOCKS5 or HTTP CONNECT.\r\n"
"\r\n"
"3) Voice HTTP (Gateway redirect)\r\n"
"Optional. Only used when 'TCP Redirect' is ON: redirects TCP connections addressed to 'Discord Proxy' into this HTTP proxy (useful if your main HTTP proxy blocks Discord's voice gateway port 2083).\r\n"
"\r\n"
"Auto-Recovery\r\n"
"If your proxy server restarts or disconnects, the hook automatically re-establishes the SOCKS5 UDP association without restarting Discord.\r\n";

static LRESULT CALLBACK HelpWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_helpHwnd = hwnd;
        obsidian::EnableDarkTitleBar(hwnd);
        hHelpEdit  = g_ui.CreateTextBox(hwnd, IDC_HELP_TEXT, 30, 224, HELP_W - 60, 224, false, HELP_TEXT);
        hHelpClose = g_ui.CreateButton(hwnd, IDOK, "Close", HELP_W - 118, HELP_H - 42, 100, 28,
                                       obsidian::ControlKind::PrimaryButton, true);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        g_ui.PaintDoubleBuffered(hwnd, [](HDC dc, RECT) {
            g_ui.DrawHeader(dc, HELP_W, "Instructions & Setup Guide", "Quick start & how proxy routing works");
            g_ui.DrawCard(dc, { 18, 62, HELP_W - 18, 174 }, "Quick Setup (Single SOCKS5 Proxy)");
            for (int i = 0; i < 4; i++) {
                RECT rL = { 34, 95 + i * 18, HELP_W - 34, 113 + i * 18 };
                obsidian::DrawTextClip(dc, QUICK_LINES[i], rL, g_ui.pal.text, g_ui.fontSmall,
                                       DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            g_ui.DrawCard(dc, { 18, 186, HELP_W - 18, 462 }, "How Routing Works");
            g_ui.DrawBoxFrame(dc, { 29, 222, HELP_W - 29, 450 });
        });
        return 0;
    case WM_DRAWITEM:
        if (g_ui.HandleDrawItem((const DRAWITEMSTRUCT*)lp)) return TRUE;
        break;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
        if (HBRUSH br = g_ui.HandleCtlColor((HDC)wp, (HWND)lp)) return (LRESULT)br;
        break;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE || wp == VK_RETURN) { DestroyWindow(hwnd); return 0; }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) { DestroyWindow(hwnd); return 0; }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        EnableWindow(g_hwnd, TRUE);
        SetForegroundWindow(g_hwnd);
        g_helpHwnd = NULL; hHelpEdit = NULL; hHelpClose = NULL;
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void ShowHelpWindow(HWND parent) {
    if (g_helpHwnd && IsWindow(g_helpHwnd)) { SetForegroundWindow(g_helpHwnd); return; }
    static bool reg = false;
    if (!reg) {
        WNDCLASSA wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = HelpWndProc;
        wc.hInstance = GetModuleHandleA(0);
        wc.hCursor = LoadCursor(0, IDC_ARROW);
        wc.hbrBackground = g_ui.brBg;
        wc.lpszClassName = "DiscordVoiceProxyHelp";
        wc.hIcon = LoadIcon(0, IDI_APPLICATION);
        RegisterClassA(&wc);
        reg = true;
    }
    RECT pr; GetWindowRect(parent, &pr);
    RECT r = { 0, 0, HELP_W, HELP_H };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRect(&r, style, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    int x = pr.left + ((pr.right - pr.left) - ww) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - wh) / 2;

    EnableWindow(parent, FALSE);
    HWND hw = CreateWindowA("DiscordVoiceProxyHelp", "Instructions - Discord Voice Proxy",
                            style, x, y, ww, wh, parent, 0, GetModuleHandleA(0), 0);
    ShowWindow(hw, SW_SHOW);
    UpdateWindow(hw);
}

static void CopyLogToClipboard(HWND hwnd) {
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, g_lastLog.size() + 1);
    if (hg) {
        memcpy(GlobalLock(hg), g_lastLog.c_str(), g_lastLog.size() + 1);
        GlobalUnlock(hg);
        SetClipboardData(CF_TEXT, hg);
    }
    CloseClipboard();
    SetStatus("Log copied to clipboard");
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        g_ui.Init(hwnd);
        BuildUI(hwnd);

        RegSet("Enabled",      RegGet("Enabled", 1) != 0 ? 1 : 0);
        RegSet("TcpRewrite",   RegGet("TcpRewrite", 1) != 0 ? 1 : 0);
        RegSet("UdpRelay",     RegGet("UdpRelay", 1) != 0 ? 1 : 0);
        RegSet("TcpTunnel",    RegGet("TcpTunnel", 1) != 0 ? 1 : 0);
        RegSet("AutoInject",   RegGet("AutoInject", 0) ? 1 : 0);
        RegSet("TargetClient", RegGet("TargetClient", 0) ? 1 : 0);

        LoadProxyFields();
        Refresh(hwnd);
        SetTimer(hwnd, TIMER_ID, 1000, 0);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        g_ui.PaintDoubleBuffered(hwnd, PaintMain);
        return 0;
    case WM_DRAWITEM:
        if (g_ui.HandleDrawItem((const DRAWITEMSTRUCT*)lp)) return TRUE;
        break;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
        if (HBRUSH br = g_ui.HandleCtlColor((HDC)wp, (HWND)lp)) return (LRESULT)br;
        break;
    case WM_TIMER: {
        Refresh(hwnd);
        bool sticky = g_loadedN > 0;
        if (g_master && g_total > 0 && g_loadedN < g_total && (sticky || RegGet("AutoInject", 0) != 0)) {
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
        g_restarting = false;
        EnableWindow(hRestart, TRUE);
        SetWindowTextA(hRestart, "Restart Discord");
        SetStatus(wp ? "Discord executable not found" : "Discord restarted with proxy flag");
        Refresh(hwnd);
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDC_TAB_CTRL) {
            SetTab(0);
        } else if (id == IDC_TAB_LOG) {
            SetTab(1);
        } else if (id == IDC_INJECT) {
            Refresh(hwnd);
            int n = InjectAll();
            Refresh(hwnd);
            if (g_total == 0) SetStatus("Discord is not running");
            else if (n > 0) SetStatus("Hook injected into Discord");
            else SetStatus("All Discord processes already hooked");
        } else if (id == IDC_TOGGLE) {
            Refresh(hwnd);
            bool nv = !g_master;
            RegSet("Enabled", nv ? 1 : 0);
            if (nv) InjectAll();
            Refresh(hwnd);
            SetStatus(nv ? "Proxy hook enabled" : "Proxy hook disabled");
        } else if (id == IDC_UDP) {
            bool nv = RegGet("UdpRelay", 1) == 0;
            RegSet("UdpRelay", nv ? 1 : 0);
            g_ui.SetChecked(hUdp, nv);
        } else if (id == IDC_TUNNEL) {
            bool nv = RegGet("TcpTunnel", 1) == 0;
            RegSet("TcpTunnel", nv ? 1 : 0);
            g_ui.SetChecked(hTunnel, nv);
        } else if (id == IDC_TCP) {
            bool nv = RegGet("TcpRewrite", 1) == 0;
            RegSet("TcpRewrite", nv ? 1 : 0);
            g_ui.SetChecked(hTcp, nv);
        } else if (id == IDC_AUTO) {
            bool nv = RegGet("AutoInject", 0) == 0;
            RegSet("AutoInject", nv ? 1 : 0);
            g_ui.SetChecked(hAuto, nv);
        } else if (id == IDC_TGT_NORMAL) {
            RegSet("TargetClient", 0);
            Refresh(hwnd);
            SetStatus("Target set to Normal Discord");
        } else if (id == IDC_TGT_PHOENIX) {
            RegSet("TargetClient", 1);
            Refresh(hwnd);
            SetStatus("Target set to Discord Phoenix");
        } else if (id == IDC_APPLY) {
            ApplyProxy();
        } else if (id == IDC_RESET) {
            ResetProxy();
        } else if (id == IDC_HELPBTN) {
            ShowHelpWindow(hwnd);
        } else if (id == IDC_RESTART) {
            g_restarting = true;
            EnableWindow(hRestart, FALSE);
            SetWindowTextA(hRestart, "Restarting...");
            SetStatus("Restarting Discord with SOCKS5 proxy...");
            InvalidateRect(hRestart, NULL, FALSE);
            CreateThread(0, 0, RestartThread, hwnd, 0, 0);
        } else if (id == IDC_LOG_COPY) {
            CopyLogToClipboard(hwnd);
        } else if (id == IDC_LOG_CLEAR) {
            HANDLE f = CreateFileA(g_logPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   0, TRUNCATE_EXISTING, 0, 0);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            g_lastLog.clear();
            SetWindowTextA(hLog, "No log entries yet.");
            SetStatus("Log cleared");
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        RECT r = { 0, 0, WIN_W, WIN_H };
        AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
        mm->ptMinTrackSize.x = r.right - r.left;
        mm->ptMinTrackSize.y = r.bottom - r.top;
        mm->ptMaxTrackSize = mm->ptMinTrackSize;
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        g_ui.Shutdown();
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
    wc.hbrBackground = CreateSolidBrush(RGB(13, 13, 16));
    wc.lpszClassName = "DiscordVoiceProxyCtl";
    wc.hIcon = LoadIcon(0, IDI_APPLICATION);
    RegisterClassA(&wc);

    RECT r = { 0, 0, WIN_W, WIN_H };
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
