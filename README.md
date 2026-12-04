# Discord Voice Proxy

A lightweight, Discord-only voice proxy for Windows. It routes Discord's voice traffic through a local or remote proxy **without** a system-wide
TUN adapter and without touching any other application (For example using v2ray proxy).

The official Discord client runs voice networking in a **renderer process** and uses
Chromium/WebRTC sockets (`WSASendTo` / `WSARecvFrom`) for media, so this project injects a
small hook DLL into **every** `Discord.exe` process and patches the socket APIs in place.

## Features

- Discord-only: no TUN, no system proxy changes, no other processes affected.
- TCP voice gateway rewrite (`connect` / `WSAConnect`).
- UDP voice media relay through a SOCKS5 proxy (`UDP ASSOCIATE`).
- **Discord updates through the proxy**: the updater (`updater.node`) dials
  `updates.discord.com` / `*.discordapp.net` directly and ignores Discord's own proxy, so the
  hook tunnels those direct TCP connections through the **Discord proxy** (SOCKS5 or HTTP
  CONNECT), letting updates download without a VPN.
- **Discord UI through the proxy**: the main window/API load from `discord.com`, which is
  DNS-poisoned or DPI-reset in filtered countries. Chromium uses its own async DNS and ignores
  the hook, so **Restart Discord** launches the client with
  `--proxy-server=socks5://<Media SOCKS5>`. Add the same switch to the shortcut to fix normal
  launches (the root launcher forwards it).
- Works with the **official Discord** client and **Discord Phoenix**. Phoenix runs voice in a
  separate out-of-process engine (`discord_media.exe`), which the control panel injects too.
- Low resource use (native Win32 control panel, no Electron/Node).
- All endpoints editable in the UI and persisted in the registry.
- Auto-inject is **opt-in** (off by default).

## Requirements

- Windows 10/11 (UCRT).
- A **SOCKS5** proxy that supports `UDP ASSOCIATE` for voice media
  (Hysteria2, sing-box, etc. all work).
- Optionally an HTTP proxy that allows the voice gateway port (Discord uses **2083**).
  Many HTTP proxies only permit 80/443/8080/8443 and will reject the voice gateway.

> HTTP proxies are TCP-only (`CONNECT`) and **cannot carry UDP**. Voice media therefore
> requires the SOCKS5 field.

## Quick start

1. Start your proxy (e.g. Hysteria2) and note its SOCKS5 and HTTP ports.
2. Keep `discord-voice-proxy.exe` and `discord_hook.dll` in the same folder.
3. Run `discord-voice-proxy.exe`.
4. Fill in the three endpoint groups (see below).
5. Pick the target client (Normal Discord / Discord Phoenix).
6. Click **Inject** (or enable **Auto-inject after Discord restart**).
7. In Discord, set its proxy to the same address as **Discord proxy**.
8. Join a voice channel.

After replacing `discord_hook.dll`, **restart Discord** before injecting again.

## Fields

| UI field | Registry | Meaning |
|---|---|---|
| Discord proxy (TCP address Discord dials) | `TcpFromHost` / `TcpFromPort` | The proxy Discord itself is configured to use for TCP. |
| Voice HTTP proxy (allows voice port) | `TcpToHost` / `TcpToPort` | The proxy that actually allows the voice gateway port. The hook rewrites connections to *Discord proxy* into connections to this address. |
| Media SOCKS5 (UDP relay) | `SocksHost` / `SocksPort` | SOCKS5 proxy used to relay voice media (UDP). |

If **Discord proxy** and **Voice HTTP proxy** are the same address, the TCP rewrite is a
no-op and nothing needs to change. The rewrite only matters when Discord is pointed at a
proxy that refuses the voice port (e.g. an HTTP proxy limited to 80/443) and you want to
send that connection to a different proxy that allows 2083.

## How it works

- `discord_hook.dll` is loaded into each `Discord.exe` process (main, renderers, utilities).
  For Discord Phoenix it is also loaded into `discord_media.exe`, the separate
  out-of-process voice/media engine; the control panel keeps newly spawned target processes
  injected once injection is active.
- On load it patches the IAT entries for:
  - `connect`, `WSAConnect` — TCP rewrite,
  - `sendto`, `recvfrom`, `WSASendMsg`, `WSASendTo`, `WSARecvFrom` — UDP media relay.
- A background thread re-patches modules that load later (voice modules load lazily when
  you join a call).
- UDP packets addressed to public IPv4 destinations are sent to a local loopback relay
  (`127.0.0.1:17890+`), which forwards them through the SOCKS5 proxy using `UDP ASSOCIATE`.
- TCP connections to update hosts (`updates.discord.com`, `*.discordapp.net`) are tunneled
  through the Discord proxy. `getaddrinfo`/`GetAddrInfoW` results for those hosts are
  rewritten to `127.0.0.1` — local DNS often returns a poisoned private IP (e.g. `10.x`) —
  so whatever API the updater connects with (`connect`, `WSAConnect`, `ConnectEx`, plain or
  overlapped) reaches a loopback sink on `127.0.0.1:443`. The sink reads the TLS SNI to learn
  the real hostname, opens a SOCKS5/HTTP `CONNECT` tunnel to `host:443` (the proxy resolves
  DNS remotely), and pumps the bytes (handling partial and non-blocking sends, so large
  packages transfer intact).
- The rest of Chromium's TCP (main window, API, gateway, CDN) is routed by pointing Chromium
  at the SOCKS5 proxy directly with `--proxy-server` (set by **Restart Discord** and the
  shortcut). This is required because Chromium's own async resolver bypasses the hook's
  `getaddrinfo` rewrite, so the poisoned `discord.com` would otherwise never reach the sink.
  On a proxy, Chromium also disables QUIC/HTTP-3 automatically, falling back to TCP.
- Configuration is re-read from the registry every second, so changes apply without
  restarting Discord.

## Files

| File | Purpose |
|---|---|
| `discord-voice-proxy.exe` | Control panel (inject, endpoints, target client, log). |
| `discord_hook.dll` | Injected hook (TCP rewrite + UDP relay). |
| `injector.exe` | Optional command-line injector (the control panel injects directly). |
| `voicehook.log` | Runtime log, created next to the DLL. |

## Configuration

Settings live in `HKCU\Software\DiscordVoiceProxy`:

| Value | Type | Default | Description |
|---|---|---|---|
| `Enabled` | DWORD | 1 | Master switch for the hook. |
| `TcpRewrite` | DWORD | 1 | Enable TCP connect rewrite. |
| `UdpRelay` | DWORD | 1 | Enable UDP media relay. |
| `TcpTunnel` | DWORD | 1 | Tunnel direct update/CDN TCP (`updates.discord.com`, `*.discordapp.net`) through the Discord proxy. |
| `AutoInject` | DWORD | 0 | Inject automatically after a Discord restart (opt-in). |
| `TargetClient` | DWORD | 0 | `0` = Normal Discord, `1` = Discord Phoenix. |
| `TcpFromHost` / `TcpFromPort` | SZ / DWORD | `127.0.0.1` / `10810` | Discord proxy. |
| `TcpToHost` / `TcpToPort` | SZ / DWORD | `127.0.0.1` / `10953` | Voice HTTP proxy. |
| `SocksHost` / `SocksPort` | SZ / DWORD | `127.0.0.1` / `10952` | Media SOCKS5 proxy. |

## Build

You need a MinGW-w64 toolchain (LLVM-MinGW or mingw-w64) with `g++`, `gcc` and `windres`
on `PATH`, or point `MINGW_BIN` at the toolchain's `bin` folder:

```bat
set MINGW_BIN=C:\path\to\llvm-mingw\bin
build.bat
```

Output goes to `build\`. For a stripped, statically linked release:

```bat
g++ -shared -O2 -static -s -o discord_hook.dll src\version_proxy\version_proxy.cpp -lws2_32 -lpsapi -ladvapi32
gcc -O2 -static -s -o injector.exe src\version_proxy\injector.c
windres src\ctl\resource.rc -O coff -o src\ctl\resource.o
g++ -O2 -mwindows -static -s -o discord-voice-proxy.exe src\ctl\discordproxyctl.cpp src\ctl\resource.o -lcomctl32 -ladvapi32 -luser32 -lgdi32 -lshell32
```

## Limitations

- Windows only.
- The hook acts only inside Discord processes (`Discord.exe`, and `discord_media.exe` for Phoenix).
- Only public IPv4 media destinations are relayed (LAN/loopback traffic is left alone).
- Voice media needs SOCKS5; an HTTP proxy alone cannot carry UDP.
- The update tunnel only handles **IPv4** and only update/CDN hosts, and relies on the
  updater resolving through `getaddrinfo`/`GetAddrInfoW` and connecting with `connect`
  (which the bundled `updater.node` does). Chromium's UI traffic is not handled by the hook:
  it uses its own async resolver, so the UI is routed via `--proxy-server` instead.
- Antivirus/EDR may flag injected DLLs. This is expected for hooking tools; build from
  source if you prefer.

## Disclaimer

This project is provided as-is, without warranty. Use it only with proxies you control and
in compliance with Discord's Terms of Service.

## License

Discord Voice Proxy — Copyright (C) 2026 2sulraw

This program is free software: you can redistribute it and/or modify it under the terms of
the GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with this program.
If not, see <https://www.gnu.org/licenses/>.

Forks are welcome. If you distribute a modified version, keep this copyright notice, mark
your changes, and license the whole work under the GPL-3.0-or-later.
