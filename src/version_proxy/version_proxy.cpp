// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 2sulraw
//
// discord_hook.dll - per-process UDP voice proxy for Discord (injected via injector.exe)
//
// Injected into Discord.exe at runtime. Patches sendto / recvfrom / WSASendMsg in EVERY
// loaded module by comparing the bound IAT address (works for name AND ordinal imports,
// e.g. phoenix.dll imports ws2_32 by ordinal). Then relays *public IPv4 UDP* through a
// SOCKS5 UDP ASSOCIATE to 127.0.0.1:10952 (Hysteria).
//
// sendto/WSASendMsg(dest) -> send to 127.0.0.1:RELAY_PORT, remember dest for this socket
// recvfrom()              -> deliver reply, rewritten back to the original dest
// TCP, LAN, loopback, multicast and IPv6 are left completely alone.

#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cwchar>
#include <map>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "advapi32.lib")

// ---------------- config ----------------
static const int RELAY_BASE_DEFAULT = 17890; // local relay bind range (loopback)

// User-configurable endpoints (live from HKCU\Software\DiscordVoiceProxy, see ReadConfig):
//   g_tcpFrom -> the proxy Discord is configured to use (rewritten when voice dials it)
//   g_tcpTo   -> the HTTP proxy that actually allows the voice gateway's port
//   g_socksAddr -> the SOCKS5 proxy used for the media UDP relay
static sockaddr_in g_tcpFrom, g_tcpTo, g_socksAddr;
static int  g_relayBase = RELAY_BASE_DEFAULT;
static volatile LONG g_socksDirty = 0;
static char g_logPath[MAX_PATH];

// ---------------- logging ----------------
static void Log(const char* fmt, ...) {
    char b[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w; SetFilePointer(h, 0, NULL, FILE_END);
        WriteFile(h, b, (DWORD)strlen(b), &w, NULL);
        CloseHandle(h);
    }
}

// ---------------- relay state ----------------
static SOCKET g_ctrl = INVALID_SOCKET;   // TCP control connection (UDP ASSOCIATE)
static SOCKET g_socks = INVALID_SOCKET;  // UDP socket to SOCKS relay endpoint
static SOCKET g_relay = INVALID_SOCKET;  // UDP socket the app talks to (127.0.0.1:relayPort)
static sockaddr_in g_socksRelay;
static int  g_relayPort = 0;
static volatile LONG g_init = 0;         // 0=no 1=initing 2=ready 3=failed
static CRITICAL_SECTION g_lock;
static HANDLE g_thr = NULL;

static std::map<unsigned short, sockaddr_in> g_port2dest;        // app port -> original dest
static std::map<unsigned long long, unsigned short> g_dest2port; // dest key -> app port

static int (WSAAPI* real_sendto)(SOCKET, const char*, int, int, const sockaddr*, int) = NULL;
static int (WSAAPI* real_recvfrom)(SOCKET, char*, int, int, sockaddr*, int*) = NULL;
static int (WSAAPI* real_WSASendMsg)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED,
                                     LPWSAOVERLAPPED_COMPLETION_ROUTINE) = NULL;
static int (WSAAPI* real_WSASendTo)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*,
                                    int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE) = NULL;
static int (WSAAPI* real_WSARecvFrom)(SOCKET, LPWSABUF, DWORD, LPDWORD, LPDWORD, sockaddr*,
                                      LPINT, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE) = NULL;
static int (WSAAPI* real_connect)(SOCKET, const sockaddr*, int) = NULL;
static int (WSAAPI* real_WSAConnect)(SOCKET, const sockaddr*, int, LPWSABUF, LPWSABUF,
                                     LPQOS, LPQOS) = NULL;
static volatile LONG g_loggedRewrite = 0;

// Live kill-switches driven by HKCU\Software\DiscordVoiceProxy (refreshed once per second).
// Defaults are all ON so behaviour is unchanged when the registry key is absent.
static volatile LONG g_enabled = 1;   // master switch
static volatile LONG g_udpOn   = 1;   // media UDP relay
static volatile LONG g_tcpOn   = 1;   // proxy-port rewrite (10810 -> 10953)

static bool IsPublicIPv4(unsigned long ipNet) {
    unsigned char b[4]; memcpy(b, &ipNet, 4);
    if (b[0] == 0 || b[0] == 10 || b[0] == 127) return false;
    if (b[0] == 169 && b[1] == 254) return false;
    if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return false;
    if (b[0] == 192 && b[1] == 168) return false;
    if (b[0] >= 224) return false; // multicast / reserved / broadcast
    return true;
}

static bool RecvN(SOCKET s, char* b, int n) {
    int t = 0;
    while (t < n) {
        int r = recv(s, b + t, n - t, 0);
        if (r <= 0) return false;
        t += r;
    }
    return true;
}

static void SetAddr(sockaddr_in* a, const char* host, unsigned short port) {
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    if (!host || inet_pton(AF_INET, host, &a->sin_addr) != 1)
        a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a->sin_port = htons(port);
}

static void SetDefaultAddrs() {
    SetAddr(&g_tcpFrom, "127.0.0.1", 10810);
    SetAddr(&g_tcpTo,   "127.0.0.1", 10953);
    SetAddr(&g_socksAddr, "127.0.0.1", 10952);
}

// Establish (or re-establish) the SOCKS5 UDP ASSOCIATE. Caller holds g_lock or is init.
static bool SocksConnect() {
    if (g_ctrl != INVALID_SOCKET) { closesocket(g_ctrl); g_ctrl = INVALID_SOCKET; }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    if (connect(s, (sockaddr*)&g_socksAddr, sizeof(g_socksAddr)) != 0) { closesocket(s); return false; }

    char b[4];
    b[0] = 5; b[1] = 1; b[2] = 0;
    if (send(s, b, 3, 0) != 3) { closesocket(s); return false; }
    if (!RecvN(s, b, 2) || b[0] != 5 || b[1] != 0) { closesocket(s); return false; }

    char req[10] = { 5, 3, 0, 1, 0, 0, 0, 0, 0, 0 }; // UDP ASSOCIATE 0.0.0.0:0
    if (send(s, req, 10, 0) != 10) { closesocket(s); return false; }
    if (!RecvN(s, b, 4) || b[0] != 5 || b[1] != 0) { closesocket(s); return false; }

    int atyp = (unsigned char)b[3];
    sockaddr_in rl; memset(&rl, 0, sizeof(rl)); rl.sin_family = AF_INET;
    if (atyp == 1) {
        char a[4]; if (!RecvN(s, a, 4)) { closesocket(s); return false; }
        memcpy(&rl.sin_addr.s_addr, a, 4);
    } else if (atyp == 3) {
        char l; if (!RecvN(s, &l, 1)) { closesocket(s); return false; }
        char h[256]; if (!RecvN(s, h, (unsigned char)l)) { closesocket(s); return false; }
        closesocket(s); return false; // domain relay endpoint unsupported
    } else {
        closesocket(s); return false;
    }
    char pb[2]; if (!RecvN(s, pb, 2)) { closesocket(s); return false; }
    memcpy(&rl.sin_port, pb, 2);
    if (rl.sin_addr.s_addr == 0) rl.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    g_socksRelay = rl;
    g_ctrl = s;

    if (g_socks != INVALID_SOCKET) { closesocket(g_socks); g_socks = INVALID_SOCKET; }
    g_socks = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_socks == INVALID_SOCKET) return false;
    connect(g_socks, (sockaddr*)&g_socksRelay, sizeof(g_socksRelay));
    Log("[hook] socks associate ok, relay=%s:%d\n",
        inet_ntoa(g_socksRelay.sin_addr), ntohs(g_socksRelay.sin_port));
    return true;
}

static DWORD WINAPI RelayThread(LPVOID) {
    char buf[65536];
    char out[65536 + 16];
    for (;;) {
        if (InterlockedExchange(&g_socksDirty, 0)) {
            EnterCriticalSection(&g_lock);
            Log("[hook] socks endpoint changed, re-associating\n");
            SocksConnect();
            LeaveCriticalSection(&g_lock);
        }
        fd_set rd; FD_ZERO(&rd);
        FD_SET(g_relay, &rd);
        if (g_socks != INVALID_SOCKET) FD_SET(g_socks, &rd);
        if (g_ctrl != INVALID_SOCKET) FD_SET(g_ctrl, &rd);
        timeval tv; tv.tv_sec = 1; tv.tv_usec = 0;
        int n = select(0, &rd, NULL, NULL, &tv);
        if (n <= 0) continue;

        if (g_ctrl != INVALID_SOCKET && FD_ISSET(g_ctrl, &rd)) {
            char t[64];
            int r = recv(g_ctrl, t, sizeof(t), 0);
            if (r <= 0) {
                EnterCriticalSection(&g_lock);
                Log("[hook] control closed, re-associating\n");
                SocksConnect();
                LeaveCriticalSection(&g_lock);
            }
        }

        if (FD_ISSET(g_relay, &rd)) {
            sockaddr_in from; int fl = sizeof(from);
            int r = recvfrom(g_relay, buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
            if (r > 0) {
                unsigned short appport = ntohs(from.sin_port);
                sockaddr_in dest; memset(&dest, 0, sizeof(dest));
                bool has = false;
                EnterCriticalSection(&g_lock);
                auto it = g_port2dest.find(appport);
                if (it != g_port2dest.end()) { dest = it->second; has = true; }
                LeaveCriticalSection(&g_lock);
                if (has && g_socks != INVALID_SOCKET) {
                    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
                    memcpy(out + 4, &dest.sin_addr.s_addr, 4);
                    memcpy(out + 8, &dest.sin_port, 2);
                    memcpy(out + 10, buf, r);
                    send(g_socks, out, 10 + r, 0);
                }
            }
        }

        if (g_socks != INVALID_SOCKET && FD_ISSET(g_socks, &rd)) {
            int r = recv(g_socks, buf, sizeof(buf), 0);
            if (r > 10) {
                int atyp = (unsigned char)buf[3];
                if (atyp == 1) {
                    sockaddr_in src; memset(&src, 0, sizeof(src)); src.sin_family = AF_INET;
                    memcpy(&src.sin_addr.s_addr, buf + 4, 4);
                    memcpy(&src.sin_port, buf + 8, 2);
                    const char* payload = buf + 10;
                    int plen = r - 10;
                    unsigned long long key =
                        ((unsigned long long)src.sin_addr.s_addr << 16) | ntohs(src.sin_port);
                    unsigned short appport = 0; bool has = false;
                    EnterCriticalSection(&g_lock);
                    auto it = g_dest2port.find(key);
                    if (it != g_dest2port.end()) { appport = it->second; has = true; }
                    LeaveCriticalSection(&g_lock);
                    if (has) {
                        sockaddr_in to; memset(&to, 0, sizeof(to));
                        to.sin_family = AF_INET;
                        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                        to.sin_port = htons(appport);
                        sendto(g_relay, payload, plen, 0, (sockaddr*)&to, sizeof(to));
                    }
                }
            }
        }
    }
    return 0;
}

static bool DoInit() {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return false;

    g_relay = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_relay == INVALID_SOCKET) return false;

    sockaddr_in ra; memset(&ra, 0, sizeof(ra));
    ra.sin_family = AF_INET;
    ra.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool bound = false;
    for (int i = 0; i < 20; i++) {
        ra.sin_port = htons((unsigned short)(g_relayBase + i));
        if (bind(g_relay, (sockaddr*)&ra, sizeof(ra)) == 0) { g_relayPort = g_relayBase + i; bound = true; break; }
    }
    if (!bound) { closesocket(g_relay); g_relay = INVALID_SOCKET; return false; }

    if (!SocksConnect()) { closesocket(g_relay); g_relay = INVALID_SOCKET; return false; }

    g_thr = CreateThread(NULL, 0, RelayThread, NULL, 0, NULL);
    Log("[hook] relay up on 127.0.0.1:%d (thread=%p)\n", g_relayPort, (void*)g_thr);
    return g_thr != NULL;
}

static bool EnsureReady() {
    if (g_init == 2) return true;
    if (InterlockedCompareExchange(&g_init, 1, 0) == 0) {
        bool ok = DoInit();
        InterlockedExchange(&g_init, ok ? 2 : 3);
        if (!ok) Log("[hook] init FAILED\n");
        return ok;
    }
    for (int i = 0; i < 300 && g_init == 1; i++) Sleep(10);
    return g_init == 2;
}

// ---------------- live config (registry) ----------------
static DWORD RegDword(const char* name, DWORD def) {
    HKEY k; DWORD v = def, sz = sizeof(v), type = 0;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\DiscordVoiceProxy", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExA(k, name, NULL, &type, (LPBYTE)&v, &sz) != ERROR_SUCCESS || type != REG_DWORD)
            v = def;
        RegCloseKey(k);
    }
    return v;
}

static void RegStr(const char* name, char* out, DWORD outsz, const char* def) {
    HKEY k;
    bool ok = false;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\DiscordVoiceProxy", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        DWORD sz = outsz, type = 0;
        if (RegQueryValueExA(k, name, 0, &type, (LPBYTE)out, &sz) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            out[outsz - 1] = 0;
            ok = true;
        }
        RegCloseKey(k);
    }
    if (!ok) { strncpy(out, def, outsz - 1); out[outsz - 1] = 0; }
}

static void ReadConfig() {
    LONG e = RegDword("Enabled", 1) ? 1 : 0;
    LONG u = RegDword("UdpRelay", 1) ? 1 : 0;
    LONG t = RegDword("TcpRewrite", 1) ? 1 : 0;
    LONG oe = InterlockedExchange(&g_enabled, e);
    LONG ou = InterlockedExchange(&g_udpOn, u);
    LONG ot = InterlockedExchange(&g_tcpOn, t);
    if (oe != e || ou != u || ot != t)
        Log("[hook] config changed: enabled=%ld udp=%ld tcp=%ld\n", e, u, t);

    // User-configurable endpoints.
    char fh[64], th[64], sh[64];
    RegStr("TcpFromHost", fh, sizeof(fh), "127.0.0.1");
    RegStr("TcpToHost",   th, sizeof(th), "127.0.0.1");
    RegStr("SocksHost",   sh, sizeof(sh), "127.0.0.1");
    DWORD fp = RegDword("TcpFromPort", 10810);
    DWORD tp = RegDword("TcpToPort",   10953);
    DWORD sp = RegDword("SocksPort",   10952);
    if (!fp || fp > 65535) fp = 10810;
    if (!tp || tp > 65535) tp = 10953;
    if (!sp || sp > 65535) sp = 10952;

    sockaddr_in nf, nt, ns;
    SetAddr(&nf, fh, (unsigned short)fp);
    SetAddr(&nt, th, (unsigned short)tp);
    SetAddr(&ns, sh, (unsigned short)sp);

    bool socksChanged = (ns.sin_addr.s_addr != g_socksAddr.sin_addr.s_addr ||
                         ns.sin_port != g_socksAddr.sin_port);
    g_tcpFrom = nf;
    g_tcpTo   = nt;
    if (socksChanged) {
        g_socksAddr = ns;
        InterlockedExchange(&g_socksDirty, 1);
    }
}

static DWORD WINAPI ConfigThread(LPVOID) {
    for (;;) { ReadConfig(); Sleep(1000); }
    return 0;
}

// Record mapping and return the loopback relay address for a public IPv4 destination.
static bool MapAndRelayAddr(SOCKET s, const sockaddr_in& d, sockaddr_in* out) {
    if (!IsPublicIPv4(d.sin_addr.s_addr) || !EnsureReady() || !g_relayPort) return false;
    sockaddr_in local; int ll = sizeof(local);
    if (getsockname(s, (sockaddr*)&local, &ll) != 0) return false;
    unsigned short appport = ntohs(local.sin_port);
    unsigned long long key = ((unsigned long long)d.sin_addr.s_addr << 16) | ntohs(d.sin_port);
    EnterCriticalSection(&g_lock);
    g_port2dest[appport] = d;
    g_dest2port[key] = appport;
    LeaveCriticalSection(&g_lock);
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    out->sin_port = htons((unsigned short)g_relayPort);
    return true;
}

// ---------------- hooks ----------------
static int WSAAPI HookSendTo(SOCKET s, const char* buf, int len, int flags,
                             const sockaddr* to, int tolen) {
    if (!g_enabled || !g_udpOn) return real_sendto(s, buf, len, flags, to, tolen);
    if (to && to->sa_family == AF_INET && len > 0) {
        int type = 0; int tl = sizeof(type);
        if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char*)&type, &tl) == 0 && type == SOCK_DGRAM) {
            sockaddr_in r;
            if (MapAndRelayAddr(s, *(const sockaddr_in*)to, &r))
                return real_sendto(s, buf, len, flags, (sockaddr*)&r, sizeof(r));
        }
    }
    return real_sendto(s, buf, len, flags, to, tolen);
}

static int WSAAPI HookRecvFrom(SOCKET s, char* buf, int len, int flags,
                               sockaddr* from, int* fromlen) {
    int r = real_recvfrom(s, buf, len, flags, from, fromlen);
    if (g_enabled && g_udpOn && r >= 0 && from && from->sa_family == AF_INET) {
        sockaddr_in f = *(sockaddr_in*)from;
        if (f.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
            g_relayPort && (int)ntohs(f.sin_port) == g_relayPort) {
            sockaddr_in local; int ll = sizeof(local);
            if (getsockname(s, (sockaddr*)&local, &ll) == 0) {
                unsigned short appport = ntohs(local.sin_port);
                sockaddr_in orig; bool has = false;
                EnterCriticalSection(&g_lock);
                auto it = g_port2dest.find(appport);
                if (it != g_port2dest.end()) { orig = it->second; has = true; }
                LeaveCriticalSection(&g_lock);
                if (has) {
                    *(sockaddr_in*)from = orig;
                    if (fromlen) *fromlen = sizeof(orig);
                }
            }
        }
    }
    return r;
}

static int WSAAPI HookWSASendMsg(SOCKET s, LPWSAMSG msg, DWORD flags, LPDWORD sent,
                                 LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    if (!g_enabled || !g_udpOn) return real_WSASendMsg(s, msg, flags, sent, ov, cr);
    if (msg && msg->name && msg->name->sa_family == AF_INET) {
        int type = 0; int tl = sizeof(type);
        if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char*)&type, &tl) == 0 && type == SOCK_DGRAM) {
            sockaddr_in d = *(sockaddr_in*)msg->name;
            sockaddr_in r;
            if (MapAndRelayAddr(s, d, &r)) {
                sockaddr_in saved = d;
                *(sockaddr_in*)msg->name = r;
                int ret = real_WSASendMsg(s, msg, flags, sent, ov, cr);
                *(sockaddr_in*)msg->name = saved;
                return ret;
            }
        }
    }
    return real_WSASendMsg(s, msg, flags, sent, ov, cr);
}

// Chromium/WebRTC (used by the official Discord client's renderer) sends/receives voice
// media through WSASendTo / WSARecvFrom (event-driven, non-overlapped), not WSASendMsg.
static int WSAAPI HookWSASendTo(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount,
                                LPDWORD lpNumberOfBytesSent, DWORD dwFlags,
                                const sockaddr* lpTo, int iTolen,
                                LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    if (!g_enabled || !g_udpOn)
        return real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen, ov, cr);
    if (lpTo && lpTo->sa_family == AF_INET && dwBufferCount > 0) {
        int type = 0; int tl = sizeof(type);
        if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char*)&type, &tl) == 0 && type == SOCK_DGRAM) {
            sockaddr_in r;
            if (MapAndRelayAddr(s, *(const sockaddr_in*)lpTo, &r))
                return real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags,
                                      (const sockaddr*)&r, sizeof(r), ov, cr);
        }
    }
    return real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen, ov, cr);
}

static int WSAAPI HookWSARecvFrom(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount,
                                  LPDWORD lpNumberOfBytesRecvd, LPDWORD lpFlags,
                                  sockaddr* lpFrom, LPINT lpFromlen,
                                  LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    int r = real_WSARecvFrom(s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags,
                             lpFrom, lpFromlen, ov, cr);
    if (g_enabled && g_udpOn && r == 0 && lpFrom && lpFrom->sa_family == AF_INET) {
        sockaddr_in f = *(sockaddr_in*)lpFrom;
        if (f.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
            g_relayPort && (int)ntohs(f.sin_port) == g_relayPort) {
            sockaddr_in local; int ll = sizeof(local);
            if (getsockname(s, (sockaddr*)&local, &ll) == 0) {
                unsigned short appport = ntohs(local.sin_port);
                sockaddr_in orig; bool has = false;
                EnterCriticalSection(&g_lock);
                auto it = g_port2dest.find(appport);
                if (it != g_port2dest.end()) { orig = it->second; has = true; }
                LeaveCriticalSection(&g_lock);
                if (has) {
                    *(sockaddr_in*)lpFrom = orig;
                    if (lpFromlen) *lpFromlen = sizeof(orig);
                }
            }
        }
    }
    return r;
}

// Rewrite Discord's TCP connect to the configured "from" proxy into the configured
// "to" proxy. (Example: the VPN client's HTTP proxy 127.0.0.1:10810 -> Hysteria
// 127.0.0.1:10953, because that HTTP proxy only tunnels ports 80/443/8080/8443 and
// 403s the voice gateway on 2083, while Hysteria tunnels any port. Result: the voice
// gateway connects.)
static bool RewriteProxyAddr(const sockaddr* in, sockaddr_storage* out, int* outlen) {
    if (!in || in->sa_family != AF_INET) return false;
    const sockaddr_in* a = (const sockaddr_in*)in;
    if (a->sin_addr.s_addr != g_tcpFrom.sin_addr.s_addr || a->sin_port != g_tcpFrom.sin_port)
        return false;
    memcpy(out, in, sizeof(sockaddr_in));
    ((sockaddr_in*)out)->sin_addr = g_tcpTo.sin_addr;
    ((sockaddr_in*)out)->sin_port = g_tcpTo.sin_port;
    *outlen = sizeof(sockaddr_in);
    if (InterlockedCompareExchange(&g_loggedRewrite, 1, 0) == 0) {
        char fh[32], th[32];
        inet_ntop(AF_INET, &g_tcpFrom.sin_addr, fh, sizeof(fh));
        inet_ntop(AF_INET, &g_tcpTo.sin_addr, th, sizeof(th));
        Log("[hook] rewriting TCP connect %s:%d -> %s:%d (voice gateway via HTTP proxy)\n",
            fh, ntohs(g_tcpFrom.sin_port), th, ntohs(g_tcpTo.sin_port));
    }
    return true;
}

static int WSAAPI HookConnect(SOCKET s, const sockaddr* name, int namelen) {
    if (!g_enabled || !g_tcpOn) return real_connect(s, name, namelen);
    sockaddr_storage ss; int sl = 0;
    if (RewriteProxyAddr(name, &ss, &sl))
        return real_connect(s, (const sockaddr*)&ss, sl);
    return real_connect(s, name, namelen);
}

static int WSAAPI HookWSAConnect(SOCKET s, const sockaddr* name, int namelen,
                                 LPWSABUF cd, LPWSABUF ce, LPQOS sq, LPQOS gq) {
    if (!g_enabled || !g_tcpOn) return real_WSAConnect(s, name, namelen, cd, ce, sq, gq);
    sockaddr_storage ss; int sl = 0;
    if (RewriteProxyAddr(name, &ss, &sl))
        return real_WSAConnect(s, (const sockaddr*)&ss, sl, cd, ce, sq, gq);
    return real_WSAConnect(s, name, namelen, cd, ce, sq, gq);
}

// ---------------- IAT patch (by resolved address; covers ordinal imports) ----------------
static bool PatchModuleIATByAddr(HMODULE hMod, ULONG_PTR target, void* hook) {
    PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)hMod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE*)hMod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (rva == 0) return false;
    PIMAGE_IMPORT_DESCRIPTOR desc = (PIMAGE_IMPORT_DESCRIPTOR)((BYTE*)hMod + rva);
    bool patched = false;
    while (desc->Name) {
        PIMAGE_THUNK_DATA func = (PIMAGE_THUNK_DATA)((BYTE*)hMod + desc->FirstThunk);
        if (func) {
            while (func->u1.Function) {
                if ((ULONG_PTR)func->u1.Function == target) {
                    DWORD old;
                    if (VirtualProtect(&func->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &old)) {
                        func->u1.Function = (ULONG_PTR)hook;
                        VirtualProtect(&func->u1.Function, sizeof(ULONG_PTR), old, &old);
                        patched = true;
                    }
                }
                func++;
            }
        }
        desc++;
    }
    return patched;
}

static int PatchFunction(const char* funcName, void* hook, void** realOut) {
    HMODULE ws = GetModuleHandleA("ws2_32.dll");
    if (!ws) ws = LoadLibraryA("ws2_32.dll");
    if (!ws) return 0;
    void* target = (void*)GetProcAddress(ws, funcName);
    if (!target) return 0;
    *realOut = target;                       // set original before any hook can fire
    HMODULE hSelf = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)hook, &hSelf);
    HMODULE mods[1024]; DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return 0;
    DWORD n = need / sizeof(HMODULE);
    int count = 0;
    for (DWORD i = 0; i < n; i++) {
        if (hSelf && mods[i] == hSelf) continue;
        if (PatchModuleIATByAddr(mods[i], (ULONG_PTR)target, hook)) count++;
    }
    return count;
}

// Continuously patch modules that load AFTER injection. Some Discord builds (notably the
// official client) load their voice engine (discord_voice.node / media) lazily when you
// join a voice channel, so a one-shot IAT patch at inject time misses it. This thread
// scans for modules it has not seen yet and patches their ws2_32 imports once.
static DWORD WINAPI RepatchThread(LPVOID) {
    HMODULE ws = GetModuleHandleA("ws2_32.dll");
    if (!ws) ws = LoadLibraryA("ws2_32.dll");
    const char* names[7] = { "sendto", "recvfrom", "WSASendMsg", "connect", "WSAConnect", "WSASendTo", "WSARecvFrom" };
    void* hooks[7] = { (void*)HookSendTo, (void*)HookRecvFrom, (void*)HookWSASendMsg,
                       (void*)HookConnect, (void*)HookWSAConnect, (void*)HookWSASendTo, (void*)HookWSARecvFrom };
    void* targets[7];
    for (int i = 0; i < 7; i++) targets[i] = ws ? (void*)GetProcAddress(ws, names[i]) : NULL;

    HMODULE hSelf = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)HookConnect, &hSelf);

    static ULONG_PTR seen[4096]; int seenN = 0;
    for (;;) {
        HMODULE mods[1024]; DWORD need = 0;
        if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
            DWORD n = need / sizeof(HMODULE);
            int newly = 0;
            for (DWORD m = 0; m < n; m++) {
                if (hSelf && mods[m] == hSelf) continue;
                bool s = false;
                for (int k = 0; k < seenN; k++) if (seen[k] == (ULONG_PTR)mods[m]) { s = true; break; }
                if (s) continue;
                for (int i = 0; i < 7; i++)
                    if (targets[i] && PatchModuleIATByAddr(mods[m], (ULONG_PTR)targets[i], hooks[i])) newly++;
                if (seenN < 4096) seen[seenN++] = (ULONG_PTR)mods[m];
            }
            if (newly > 0) Log("[hook] repatched %d late-loaded IAT entr(ies)\n", newly);
        }
        Sleep(1000);
    }
    return 0;
}

static DWORD WINAPI InitWorker(LPVOID) {
    int a = PatchFunction("sendto", (void*)HookSendTo, (void**)&real_sendto);
    int b = PatchFunction("recvfrom", (void*)HookRecvFrom, (void**)&real_recvfrom);
    int c = PatchFunction("WSASendMsg", (void*)HookWSASendMsg, (void**)&real_WSASendMsg);
    int d = PatchFunction("connect", (void*)HookConnect, (void**)&real_connect);
    int e = PatchFunction("WSAConnect", (void*)HookWSAConnect, (void**)&real_WSAConnect);
    int f = PatchFunction("WSASendTo", (void*)HookWSASendTo, (void**)&real_WSASendTo);
    int g = PatchFunction("WSARecvFrom", (void*)HookWSARecvFrom, (void**)&real_WSARecvFrom);
    ReadConfig();
    CreateThread(NULL, 0, ConfigThread, NULL, 0, NULL);
    CreateThread(NULL, 0, RepatchThread, NULL, 0, NULL);
    Log("[hook] injected pid=%lu patched modules: sendto=%d recvfrom=%d WSASendMsg=%d connect=%d WSAConnect=%d WSASendTo=%d WSARecvFrom=%d\n",
        GetCurrentProcessId(), a, b, c, d, e, f, g);
    return 0;
}

// ---------------- entry ----------------
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(hModule);
    InitializeCriticalSection(&g_lock);

    // Log next to the DLL so the app folder stays portable.
    char dll[MAX_PATH]; GetModuleFileNameA(hModule, dll, MAX_PATH);
    char* ds = strrchr(dll, '\\'); if (ds) *ds = 0;
    snprintf(g_logPath, MAX_PATH, "%s\\voicehook.log", dll);

    // Only act inside Discord's main executable.
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    const wchar_t* name = slash ? slash + 1 : exe;
    if (_wcsicmp(name, L"Discord.exe") != 0) return TRUE;

    // Do all work off the loader lock.
    SetDefaultAddrs(); // safe defaults until ReadConfig() runs
    CreateThread(NULL, 0, InitWorker, NULL, 0, NULL);
    return TRUE;
}
