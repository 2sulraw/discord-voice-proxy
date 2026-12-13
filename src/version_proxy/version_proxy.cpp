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
#include <string>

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
static int (WSAAPI* real_getaddrinfo)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*) = NULL;
static int (WSAAPI* real_GetAddrInfoW)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*) = NULL;
static volatile LONG g_loggedRewrite = 0;

// Live kill-switches driven by HKCU\Software\DiscordVoiceProxy (refreshed once per second).
// Defaults are all ON so behaviour is unchanged when the registry key is absent.
static volatile LONG g_enabled = 1;   // master switch
static volatile LONG g_udpOn   = 1;   // media UDP relay
static volatile LONG g_tcpOn   = 1;   // proxy-port rewrite (10810 -> 10953)
static volatile LONG g_tunnelOn = 1;  // tunnel direct update/CDN TCP via the Discord proxy

// ---------------- update TCP tunnel ----------------
// Discord's updater dials updates.discord.com / *.discordapp.net *directly*, ignoring the
// Chromium proxy. Local DNS for these hosts is often poisoned, and the updater may connect
// with ConnectEx (which a plain connect() hook cannot see). So instead of intercepting the
// connect we rewrite the resolved address to a per-host loopback listener (127.0.0.1:<port>)
// inside getaddrinfo. Whatever API the app then uses - connect, WSAConnect, ConnectEx, plain
// or overlapped - it lands on our listener, which opens a SOCKS5/HTTP CONNECT tunnel through
// the Discord proxy to the real host:port (the proxy resolves DNS remotely).
struct TcpDest { sockaddr_in addr; char host[256]; };
static SOCKET g_tlsListen = INVALID_SOCKET;   // 127.0.0.1:443 update sink
static volatile LONG g_tlsListenInit = 0;      // 0 untried, 1 initing, 2 ready, 3 failed
static volatile LONG g_tunnelProto = 0;        // 0 unknown, 1 socks5, 2 http
static volatile LONG g_loggedTunnel = 0;

static bool EnsureReady();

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

// ---------------- update host matching / DNS capture ----------------
static bool AddrEq(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_family == b.sin_family && a.sin_addr.s_addr == b.sin_addr.s_addr &&
           a.sin_port == b.sin_port;
}

static bool EndsWithI(const char* s, const char* suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && _stricmp(s + n - m, suffix) == 0;
}

// Hosts we force through the proxy tunnel. The updater uses updates.discord.com (manifest)
// and *.discordapp.net (packages); discord.com is the main window/API, which in some networks
// is DNS-poisoned to a private IP (e.g. 10.10.34.36) the VPN's TUN route bypasses as "LAN",
// so the window hangs blank unless we resolve it remotely via the proxy.
static bool IsTunnelHost(const char* h) {
    if (!h || !*h) return false;
    if (_stricmp(h, "discord.com") == 0) return true;
    if (EndsWithI(h, ".discord.com")) return true;
    if (EndsWithI(h, ".discordapp.net")) return true;
    return false;
}

// ---------------- proxy CONNECT handshakes ----------------
static void SetSockTimeout(SOCKET s, int ms) {
    DWORD tv = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
}

static bool Socks5ConnectDest(SOCKET s, const sockaddr_in& dest, const char* host) {
    char b[4] = { 5, 1, 0 };
    if (send(s, b, 3, 0) != 3) return false;
    if (!RecvN(s, b, 2) || b[0] != 5 || b[1] != 0) return false;

    char req[512]; int n = 0;
    req[n++] = 5; req[n++] = 1; req[n++] = 0;
    unsigned long hostIp = 0;
    bool hostIsNum = host && *host && inet_pton(AF_INET, host, &hostIp) == 1;
    if (host && *host && !hostIsNum) {
        size_t l = strlen(host);
        if (l > 255) return false;
        req[n++] = 3; req[n++] = (char)l; memcpy(req + n, host, l); n += (int)l;
    } else {
        req[n++] = 1; memcpy(req + n, &dest.sin_addr.s_addr, 4); n += 4;
    }
    memcpy(req + n, &dest.sin_port, 2); n += 2;
    if (send(s, req, n, 0) != n) return false;

    char r[4];
    if (!RecvN(s, r, 4) || r[0] != 5 || r[1] != 0) return false;
    int atyp = (unsigned char)r[3];
    int extra;
    if (atyp == 1) extra = 4;
    else if (atyp == 4) extra = 16;
    else if (atyp == 3) {
        char l; if (!RecvN(s, &l, 1)) return false; extra = (unsigned char)l;
    } else return false;
    char skip[256 + 2];
    return RecvN(s, skip, extra + 2);
}

static bool HttpConnectDest(SOCKET s, const sockaddr_in& dest, const char* host) {
    char target[256];
    if (host && *host) { strncpy(target, host, sizeof(target) - 1); target[sizeof(target) - 1] = 0; }
    else inet_ntop(AF_INET, (void*)&dest.sin_addr, target, sizeof(target));
    int port = ntohs(dest.sin_port);
    char req[600];
    int n = snprintf(req, sizeof(req),
                     "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\nProxy-Connection: keep-alive\r\n\r\n",
                     target, port, target, port);
    if (n <= 0 || send(s, req, n, 0) != n) return false;

    char resp[1024]; int total = 0;
    while (total < (int)sizeof(resp) - 1) {
        int r = recv(s, resp + total, (int)sizeof(resp) - 1 - total, 0);
        if (r <= 0) return false;
        total += r; resp[total] = 0;
        if (strstr(resp, "\r\n\r\n")) break;
    }
    if (!strncmp(resp, "HTTP/", 5) && (strstr(resp, " 200 ") || strstr(resp, " 200\r")))
        return true;
    return false;
}

// Open a tunnel through the Discord proxy (g_tcpFrom) to dest, using the captured hostname
// so the proxy resolves DNS (bypasses poisoned/filtered local DNS). Protocol is detected
// once (SOCKS5 first, then HTTP CONNECT) and cached.
static SOCKET OpenProxyTunnel(const sockaddr_in& dest, const char* host) {
    LONG proto = g_tunnelProto;
    bool trySocks = (proto == 0 || proto == 1);
    bool tryHttp  = (proto == 0 || proto == 2);

    if (trySocks) {
        SOCKET up = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (up == INVALID_SOCKET) return INVALID_SOCKET;
        SetSockTimeout(up, 8000);
        if (connect(up, (sockaddr*)&g_tcpFrom, sizeof(g_tcpFrom)) == 0 &&
            Socks5ConnectDest(up, dest, host)) {
            InterlockedExchange(&g_tunnelProto, 1);
            SetSockTimeout(up, 0); // blocking pump from here on
            return up;
        }
        closesocket(up);
        if (proto == 1) {
            InterlockedExchange(&g_tunnelProto, 0); // allow re-detection if proxy switched/restarted
            return INVALID_SOCKET;
        }
    }

    if (tryHttp) {
        SOCKET up = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (up == INVALID_SOCKET) return INVALID_SOCKET;
        SetSockTimeout(up, 8000);
        if (connect(up, (sockaddr*)&g_tcpFrom, sizeof(g_tcpFrom)) == 0 &&
            HttpConnectDest(up, dest, host)) {
            InterlockedExchange(&g_tunnelProto, 2);
            SetSockTimeout(up, 0); // blocking pump from here on
            return up;
        }
        closesocket(up);
    }
    return INVALID_SOCKET;
}

// Send an entire buffer, looping over partial sends and retrying on WSAEWOULDBLOCK (the
// app's socket may be non-blocking). Critical for multi-MB package downloads.
static bool SendAll(SOCKET s, const char* buf, int len) {
    int off = 0;
    while (off < len) {
        int n = send(s, buf + off, len - off, 0);
        if (n > 0) { off += n; continue; }
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wr; FD_ZERO(&wr); FD_SET(s, &wr);
            timeval tv = { 30, 0 };
            if (select(0, NULL, &wr, NULL, &tv) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

struct TcpConn { SOCKET app; TcpDest dest; };

// Minimal TLS ClientHello parser: extract the SNI hostname. reqwest/hyper keep the URL
// hostname for TLS (and force the URL port 443); only the IP is taken from the resolver.
// So the sink on 127.0.0.1:443 uses the SNI to recover which real host:443 to tunnel to.
static bool ParseSni(const unsigned char* p, int n, char* out, size_t outsz) {
    if (n < 5 || p[0] != 0x16) return false;             // TLS handshake record
    int i = 5;                                           // skip record header
    if (i + 4 > n || p[i] != 0x01) return false;         // ClientHello
    int hsLen = (p[i + 1] << 16) | (p[i + 2] << 8) | p[i + 3];
    int hsEnd = i + 4 + hsLen; if (hsEnd > n) hsEnd = n;
    i += 4;
    if (i + 34 > hsEnd) return false; i += 34;           // client_version(2) + random(32)
    if (i + 1 > hsEnd) return false;
    int sidLen = p[i]; i += 1;
    if (i + sidLen > hsEnd) return false; i += sidLen;
    if (i + 2 > hsEnd) return false;
    int csLen = (p[i] << 8) | p[i + 1]; i += 2;
    if (i + csLen > hsEnd) return false; i += csLen;
    if (i + 1 > hsEnd) return false;
    int compLen = p[i]; i += 1;
    if (i + compLen > hsEnd) return false; i += compLen;
    if (i + 2 > hsEnd) return false;
    int extLen = (p[i] << 8) | p[i + 1]; i += 2;
    int extEnd = i + extLen; if (extEnd > hsEnd) extEnd = hsEnd;
    while (i + 4 <= extEnd) {
        int type = (p[i] << 8) | p[i + 1];
        int len = (p[i + 2] << 8) | p[i + 3];
        i += 4;
        if (i + len > extEnd) return false;
        if (type == 0x0000) {                            // server_name extension
            int j = i;
            if (j + 2 > i + len) return false;
            int listLen = (p[j] << 8) | p[j + 1]; j += 2;
            int listEnd = j + listLen; if (listEnd > i + len) listEnd = i + len;
            while (j + 3 <= listEnd) {
                int nameType = p[j];
                int nameLen = (p[j + 1] << 8) | p[j + 2];
                j += 3;
                if (j + nameLen > listEnd) return false;
                if (nameType == 0 && nameLen > 0) {
                    size_t cp = (size_t)nameLen; if (cp >= outsz) cp = outsz - 1;
                    memcpy(out, p + j, cp); out[cp] = 0;
                    return true;
                }
                j += nameLen;
            }
            return false;
        }
        i += len;
    }
    return false;
}

// One connection to 127.0.0.1:443: read the ClientHello to learn the SNI host, open a proxy
// tunnel to host:443, replay the ClientHello, then pump both directions (partial/non-blocking
// safe, so multi-MB package downloads transfer intact).
static DWORD WINAPI TlsConnThread(LPVOID param) {
    TcpConn* c = (TcpConn*)param;
    int cap = 16384;
    char* buf = (char*)malloc(cap);
    if (!buf) { closesocket(c->app); delete c; return 0; }

    DWORD to = 10000;
    setsockopt(c->app, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
    int have = 0, want = 0;
    while (have < cap) {
        int r = recv(c->app, buf + have, cap - have, 0);
        if (r <= 0) break;
        have += r;
        if (want == 0 && have >= 5) {
            int recLen = (((unsigned char)buf[3]) << 8) | (unsigned char)buf[4];
            want = 5 + recLen;
            if (want > cap) want = cap;
        }
        if (want > 0 && have >= want) break;
    }
    to = 0;
    setsockopt(c->app, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));

    char host[256] = { 0 };
    if (have <= 0 || !ParseSni((const unsigned char*)buf, have, host, sizeof(host)) ||
        !IsTunnelHost(host)) {
        Log("[hook] tls sink: no valid tunnel SNI, closing\n");
        free(buf); closesocket(c->app); delete c;
        return 0;
    }

    c->dest.addr.sin_family = AF_INET;
    c->dest.addr.sin_port = htons(443);
    strncpy(c->dest.host, host, sizeof(c->dest.host) - 1);
    c->dest.host[sizeof(c->dest.host) - 1] = 0;

    SOCKET up = OpenProxyTunnel(c->dest.addr, c->dest.host);
    if (up == INVALID_SOCKET) {
        Log("[hook] tcp tunnel failed for %s\n", c->dest.host);
        free(buf); closesocket(c->app); delete c;
        return 0;
    }
    LONG id = InterlockedIncrement(&g_loggedTunnel);
    Log("[hook] tunnel #%ld open %s:443\n", id, c->dest.host);

    long toProxy = 0, toApp = 0;
    bool ok = SendAll(up, buf, have);
    if (ok) toProxy += have;

    bool appOpen = true, upOpen = true;
    while (ok && (appOpen || upOpen)) {
        fd_set rd; FD_ZERO(&rd);
        if (appOpen) FD_SET(c->app, &rd);
        if (upOpen) FD_SET(up, &rd);
        int n = select(0, &rd, NULL, NULL, NULL);
        if (n == SOCKET_ERROR) break;
        if (n == 0) continue;
        if (appOpen && FD_ISSET(c->app, &rd)) {
            int r = recv(c->app, buf, cap, 0);
            if (r > 0) { ok = SendAll(up, buf, r); if (ok) toProxy += r; }
            else if (r == 0) { appOpen = false; shutdown(up, SD_SEND); }
            else if (WSAGetLastError() != WSAEWOULDBLOCK) { appOpen = false; shutdown(up, SD_SEND); }
        }
        if (upOpen && FD_ISSET(up, &rd)) {
            int r = recv(up, buf, cap, 0);
            if (r > 0) { ok = SendAll(c->app, buf, r); if (ok) toApp += r; }
            else if (r == 0) { upOpen = false; shutdown(c->app, SD_SEND); }
            else if (WSAGetLastError() != WSAEWOULDBLOCK) { upOpen = false; shutdown(c->app, SD_SEND); }
        }
    }
    Log("[hook] tunnel #%ld close %s:443 to_proxy=%ld to_app=%ld ok=%d\n",
        id, c->dest.host, toProxy, toApp, (int)ok);
    free(buf);
    closesocket(up);
    closesocket(c->app);
    delete c;
    return 0;
}

static DWORD WINAPI TlsAcceptThread(LPVOID) {
    for (;;) {
        sockaddr_in from; int fl = sizeof(from);
        SOCKET app = accept(g_tlsListen, (sockaddr*)&from, &fl);
        if (app == INVALID_SOCKET) { Sleep(20); continue; }
        TcpConn* c = new TcpConn;
        c->app = app;
        memset(&c->dest, 0, sizeof(c->dest));
        HANDLE t = CreateThread(NULL, 0, TlsConnThread, c, 0, NULL);
        if (t) CloseHandle(t);
        else { closesocket(app); delete c; }
    }
    return 0;
}

// Start the single 127.0.0.1:443 sink once. Every update host resolves to loopback and the
// real target is recovered from the ClientHello SNI, so one listener serves them all. If the
// port is already taken (an earlier injected process owns the sink), that instance handles
// the connection, so treat ADDRINUSE as ready.
static bool EnsureTlsListener() {
    if (g_tlsListenInit == 2) return true;
    if (InterlockedCompareExchange(&g_tlsListenInit, 1, 0) == 0) {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bool ok = false, inUse = false;
        if (ls != INVALID_SOCKET) {
            sockaddr_in a; memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(443);
            if (bind(ls, (sockaddr*)&a, sizeof(a)) == 0 && listen(ls, SOMAXCONN) == 0) {
                g_tlsListen = ls;
                CreateThread(NULL, 0, TlsAcceptThread, NULL, 0, NULL);
                Log("[hook] update TLS sink up on 127.0.0.1:443\n");
                ok = true;
            } else if (WSAGetLastError() == WSAEADDRINUSE) {
                inUse = true;
            }
            if (!ok) closesocket(ls);
        }
        if (!ok && inUse) Log("[hook] update TLS sink already running in another process\n");
        else if (!ok) Log("[hook] update TLS sink bind 127.0.0.1:443 FAILED\n");
        InterlockedExchange(&g_tlsListenInit, (ok || inUse) ? 2 : 3);
        return ok || inUse;
    }
    for (int i = 0; i < 300 && g_tlsListenInit == 1; i++) Sleep(10);
    return g_tlsListenInit == 2;
}

// Establish (or re-establish) the SOCKS5 UDP ASSOCIATE. Caller holds g_lock or is init.
static bool SocksConnect(bool quiet = false) {
    if (g_ctrl != INVALID_SOCKET) { closesocket(g_ctrl); g_ctrl = INVALID_SOCKET; }
    if (g_socks != INVALID_SOCKET) { closesocket(g_socks); g_socks = INVALID_SOCKET; }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    SetSockTimeout(s, 3000);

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

    SetSockTimeout(s, 0);
    g_socksRelay = rl;
    g_ctrl = s;

    g_socks = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_socks == INVALID_SOCKET) {
        closesocket(g_ctrl); g_ctrl = INVALID_SOCKET;
        return false;
    }
    connect(g_socks, (sockaddr*)&g_socksRelay, sizeof(g_socksRelay));
    if (!quiet) {
        Log("[hook] socks associate ok, relay=%s:%d\n",
            inet_ntoa(g_socksRelay.sin_addr), ntohs(g_socksRelay.sin_port));
    }
    return true;
}

static DWORD WINAPI RelayThread(LPVOID) {
    char buf[65536];
    char out[65536 + 16];
    ULONGLONG lastRetry = 0;
    bool downLogged = (g_ctrl == INVALID_SOCKET);
    for (;;) {
        if (InterlockedExchange(&g_socksDirty, 0)) {
            EnterCriticalSection(&g_lock);
            Log("[hook] socks endpoint changed, re-associating\n");
            bool ok = SocksConnect();
            downLogged = !ok;
            lastRetry = GetTickCount64();
            LeaveCriticalSection(&g_lock);
        }

        // Automatically recover if the proxy disconnected or was offline at startup.
        if (g_ctrl == INVALID_SOCKET || g_socks == INVALID_SOCKET) {
            ULONGLONG now = GetTickCount64();
            if (now - lastRetry >= 1500) {
                lastRetry = now;
                EnterCriticalSection(&g_lock);
                bool ok = SocksConnect();
                if (!ok && !downLogged) {
                    Log("[hook] socks proxy unreachable, retrying automatically...\n");
                    downLogged = true;
                } else if (ok) {
                    downLogged = false;
                }
                LeaveCriticalSection(&g_lock);
            }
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
                lastRetry = GetTickCount64();
                bool ok = SocksConnect();
                downLogged = !ok;
                if (!ok) Log("[hook] socks proxy unreachable, retrying automatically...\n");
                LeaveCriticalSection(&g_lock);
            }
        }

        if (FD_ISSET(g_relay, &rd)) {
            sockaddr_in from; int fl = sizeof(from);
            int r = recvfrom(g_relay, buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
            if (r > 0) {
                if (g_ctrl == INVALID_SOCKET || g_socks == INVALID_SOCKET) {
                    ULONGLONG now = GetTickCount64();
                    if (now - lastRetry >= 500) {
                        lastRetry = now;
                        EnterCriticalSection(&g_lock);
                        bool ok = SocksConnect();
                        downLogged = !ok;
                        LeaveCriticalSection(&g_lock);
                    }
                }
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
                    if (send(g_socks, out, 10 + r, 0) == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
                        EnterCriticalSection(&g_lock);
                        Log("[hook] socks udp send error (%d), resetting association\n", WSAGetLastError());
                        if (g_ctrl != INVALID_SOCKET) { closesocket(g_ctrl); g_ctrl = INVALID_SOCKET; }
                        if (g_socks != INVALID_SOCKET) { closesocket(g_socks); g_socks = INVALID_SOCKET; }
                        downLogged = true;
                        LeaveCriticalSection(&g_lock);
                    }
                }
            }
        }

        if (g_socks != INVALID_SOCKET && FD_ISSET(g_socks, &rd)) {
            int r = recv(g_socks, buf, sizeof(buf), 0);
            if (r == SOCKET_ERROR) {
                int err = WSAGetLastError();
                if (err == WSAECONNRESET) {
                    EnterCriticalSection(&g_lock);
                    Log("[hook] socks udp relay reset, re-associating\n");
                    lastRetry = GetTickCount64();
                    bool ok = SocksConnect();
                    downLogged = !ok;
                    LeaveCriticalSection(&g_lock);
                }
            } else if (r > 10) {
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

    if (!SocksConnect()) {
        Log("[hook] initial socks associate failed, relay thread will keep retrying\n");
    }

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
    LONG tu = RegDword("TcpTunnel", 1) ? 1 : 0;
    LONG oe = InterlockedExchange(&g_enabled, e);
    LONG ou = InterlockedExchange(&g_udpOn, u);
    LONG ot = InterlockedExchange(&g_tcpOn, t);
    LONG otu = InterlockedExchange(&g_tunnelOn, tu);
    if (oe != e || ou != u || ot != t || otu != tu)
        Log("[hook] config changed: enabled=%ld udp=%ld tcp=%ld tunnel=%ld\n", e, u, t, tu);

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

    bool proxyChanged = (nf.sin_addr.s_addr != g_tcpFrom.sin_addr.s_addr ||
                         nf.sin_port != g_tcpFrom.sin_port);
    bool socksChanged = (ns.sin_addr.s_addr != g_socksAddr.sin_addr.s_addr ||
                         ns.sin_port != g_socksAddr.sin_port);
    if (proxyChanged) InterlockedExchange(&g_tunnelProto, 0); // re-detect proxy protocol
    g_tcpFrom = nf;
    g_tcpTo   = nt;
    if (socksChanged) {
        g_socksAddr = ns;
        InterlockedExchange(&g_socksDirty, 1);
    }
    // When the Discord proxy is the same endpoint as the media SOCKS5, it is known SOCKS5.
    if (AddrEq(nf, ns)) InterlockedExchange(&g_tunnelProto, 1);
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
    if (local.sin_port == 0) {
        // Not bound yet: connect()/sendto() would bind an ephemeral port implicitly, so do
        // it now to learn the port the relay must deliver replies to.
        sockaddr_in any; memset(&any, 0, sizeof(any));
        any.sin_family = AF_INET;
        any.sin_addr.s_addr = htonl(INADDR_ANY);
        any.sin_port = 0;
        if (bind(s, (sockaddr*)&any, sizeof(any)) != 0) return false;
        ll = sizeof(local);
        if (getsockname(s, (sockaddr*)&local, &ll) != 0) return false;
    }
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

// A connected UDP socket sends with send/WSASend/WSASendMsg(NULL name), which carry no
// destination a per-send hook could rewrite. Point the connection itself at the relay;
// replies then arrive from the relay address the socket is connected to, as the app expects.
static bool RedirectUdpConnect(SOCKET s, const sockaddr* name, int namelen,
                               sockaddr_storage* out, int* outlen) {
    if (!g_enabled || !g_udpOn) return false;
    if (!name || name->sa_family != AF_INET || namelen < (int)sizeof(sockaddr_in)) return false;
    int type = 0; int tl = sizeof(type);
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char*)&type, &tl) != 0 || type != SOCK_DGRAM) return false;
    sockaddr_in r;
    if (!MapAndRelayAddr(s, *(const sockaddr_in*)name, &r)) return false;
    memcpy(out, &r, sizeof(r));
    *outlen = sizeof(r);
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
    if (!g_enabled) return real_connect(s, name, namelen);
    if (g_tcpOn) {
        sockaddr_storage ss; int sl = 0;
        if (RewriteProxyAddr(name, &ss, &sl))
            return real_connect(s, (const sockaddr*)&ss, sl);
    }
    sockaddr_storage us; int ul = 0;
    if (RedirectUdpConnect(s, name, namelen, &us, &ul))
        return real_connect(s, (const sockaddr*)&us, ul);
    return real_connect(s, name, namelen);
}

static int WSAAPI HookWSAConnect(SOCKET s, const sockaddr* name, int namelen,
                                 LPWSABUF cd, LPWSABUF ce, LPQOS sq, LPQOS gq) {
    if (!g_enabled) return real_WSAConnect(s, name, namelen, cd, ce, sq, gq);
    if (g_tcpOn) {
        sockaddr_storage ss; int sl = 0;
        if (RewriteProxyAddr(name, &ss, &sl))
            return real_WSAConnect(s, (const sockaddr*)&ss, sl, cd, ce, sq, gq);
    }
    sockaddr_storage us; int ul = 0;
    if (RedirectUdpConnect(s, name, namelen, &us, &ul))
        return real_WSAConnect(s, (const sockaddr*)&us, ul, cd, ce, sq, gq);
    return real_WSAConnect(s, name, namelen, cd, ce, sq, gq);
}

// Rewrite the resolved address of update/CDN hosts to 127.0.0.1 so the updater's connection
// reaches our :443 sink no matter which winsock API it uses (connect, WSAConnect, ConnectEx,
// overlapped...). The URL port (443) is left to the client; the real host comes from the TLS
// SNI. The proxy then resolves the original hostname remotely, bypassing poisoned local DNS.
// IPv6 results become ::ffff:127.0.0.1 so a dual-stack client still reaches the IPv4 sink.
static void RewriteOneAddr(void* ai_addr, int family, int addrlen) {
    if (family == AF_INET && ai_addr && addrlen >= (int)sizeof(sockaddr_in)) {
        ((sockaddr_in*)ai_addr)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (family == AF_INET6 && ai_addr && addrlen >= (int)sizeof(sockaddr_in6)) {
        inet_pton(AF_INET6, "::ffff:127.0.0.1", &((sockaddr_in6*)ai_addr)->sin6_addr);
    }
}

static void RewriteUpdateHost(const char* host, void* res, int wide) {
    if (!g_enabled || !g_tunnelOn) return;
    if (!host || !*host || !IsTunnelHost(host)) return;
    if (!EnsureTlsListener()) return;
    if (wide) {
        for (PADDRINFOW ai = (PADDRINFOW)res; ai; ai = ai->ai_next)
            RewriteOneAddr(ai->ai_addr, ai->ai_family, ai->ai_addrlen);
    } else {
        for (PADDRINFOA ai = (PADDRINFOA)res; ai; ai = ai->ai_next)
            RewriteOneAddr(ai->ai_addr, ai->ai_family, ai->ai_addrlen);
    }
}

static int WSAAPI HookGetAddrInfo(PCSTR node, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* res) {
    if (!real_getaddrinfo) return EAI_FAIL;
    int r = real_getaddrinfo(node, service, hints, res);
    if (r == 0 && res) RewriteUpdateHost(node, *res, 0);
    return r;
}

static int WSAAPI HookGetAddrInfoW(PCWSTR node, PCWSTR service, const ADDRINFOW* hints, PADDRINFOW* res) {
    if (!real_GetAddrInfoW) return EAI_FAIL;
    int r = real_GetAddrInfoW(node, service, hints, res);
    if (r == 0 && res && node) {
        char name[256];
        if (WideCharToMultiByte(CP_UTF8, 0, node, -1, name, sizeof(name), NULL, NULL) > 0)
            RewriteUpdateHost(name, *res, 1);
    }
    return r;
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
    const char* names[9] = { "sendto", "recvfrom", "WSASendMsg", "connect", "WSAConnect",
                             "WSASendTo", "WSARecvFrom", "getaddrinfo", "GetAddrInfoW" };
    void* hooks[9] = { (void*)HookSendTo, (void*)HookRecvFrom, (void*)HookWSASendMsg,
                       (void*)HookConnect, (void*)HookWSAConnect, (void*)HookWSASendTo,
                       (void*)HookWSARecvFrom, (void*)HookGetAddrInfo, (void*)HookGetAddrInfoW };
    void* targets[9];
    for (int i = 0; i < 9; i++) targets[i] = ws ? (void*)GetProcAddress(ws, names[i]) : NULL;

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
                for (int i = 0; i < 9; i++)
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
    int h = PatchFunction("getaddrinfo", (void*)HookGetAddrInfo, (void**)&real_getaddrinfo);
    int i = PatchFunction("GetAddrInfoW", (void*)HookGetAddrInfoW, (void**)&real_GetAddrInfoW);
    ReadConfig();
    CreateThread(NULL, 0, ConfigThread, NULL, 0, NULL);
    CreateThread(NULL, 0, RepatchThread, NULL, 0, NULL);
    Log("[hook] injected pid=%lu patched modules: sendto=%d recvfrom=%d WSASendMsg=%d connect=%d WSAConnect=%d WSASendTo=%d WSARecvFrom=%d getaddrinfo=%d GetAddrInfoW=%d\n",
        GetCurrentProcessId(), a, b, c, d, e, f, g, h, i);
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

    // Only act inside Discord's executables. Normal Discord runs voice in a renderer
    // (Discord.exe); Discord Phoenix runs its media/voice engine in a separate
    // out-of-process helper, discord_media.exe, so it must be hooked too.
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    const wchar_t* name = slash ? slash + 1 : exe;
    if (_wcsicmp(name, L"Discord.exe") != 0 &&
        _wcsicmp(name, L"discord_media.exe") != 0) return TRUE;

    // Do all work off the loader lock.
    SetDefaultAddrs(); // safe defaults until ReadConfig() runs
    CreateThread(NULL, 0, InitWorker, NULL, 0, NULL);
    return TRUE;
}
