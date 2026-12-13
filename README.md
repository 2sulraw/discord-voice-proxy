<div align="center">

# Discord Voice Proxy

**Route only Discord's voice, updates, and UI through a proxy — no TUN adapter, no system-wide VPN.**

[![Release](https://img.shields.io/github/v/release/2sulraw/discord-voice-proxy?style=flat-square&color=ff7a18&label=Release)](https://github.com/2sulraw/discord-voice-proxy/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/2sulraw/discord-voice-proxy/total?style=flat-square&color=ff7a18&label=Downloads)](https://github.com/2sulraw/discord-voice-proxy/releases)
[![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-16161b?style=flat-square&logo=windows)](https://github.com/2sulraw/discord-voice-proxy/releases/latest)
[![Framework](https://img.shields.io/badge/Framework-Native%20Win32%20%2F%20C%2B%2B-16161b?style=flat-square&logo=cplusplus)](src/ui/obsidian_ui.hpp)
[![License](https://img.shields.io/github/license/2sulraw/discord-voice-proxy?style=flat-square&color=282831)](LICENSE)

<br>

<img src="assets/preview.jpg" alt="Discord Voice Proxy Preview" width="480">

</div>

---

## Quick Start

1. **Download** the latest `.zip` from [Releases](https://github.com/2sulraw/discord-voice-proxy/releases/latest) and extract it anywhere.
2. **Start your proxy** (Hysteria2, sing-box, etc.) with **SOCKS5 UDP** enabled.
3. **Run** `discord-voice-proxy.exe` and enter your proxy host & port.
4. **Click** **Restart Discord** *(routes UI + updates)* or **Inject Hook** *(voice only)*.

> **No extra dependencies needed.** Built statically for Windows 10/11 (x64) — no VC++ Redistributable, .NET, or Node.

---

## Features at a Glance

| Feature | What it does |
|---|---|
| **Discord-only** | Leaves every other app and game untouched (no TUN / system proxy). |
| **UDP Voice Relay** | Tunnels voice media through SOCKS5 `UDP ASSOCIATE`. |
| **Auto-Reconnect** | Re-associates automatically if your proxy disconnects or restarts. |
| **Update Tunnel** | Routes `updates.discord.com` & `*.discordapp.net` through your proxy. |
| **UI & API Proxy** | **Restart Discord** passes `--proxy-server` to fix blank/stuck startup. |
| **Client Support** | Works with **Normal Discord** and **Discord Phoenix** (`discord_media.exe`). |
| **Native & Tiny** | Pure Win32 C++ control panel (`~270 KB` portable zip). |

---

## Proxy Endpoints

| Field | Use | Default |
|---|---|---|
| **Media SOCKS5** | Voice UDP relay + Discord UI (`--proxy-server`). **Must support UDP.** | `127.0.0.1:10952` |
| **Discord Proxy** | TCP proxy Discord dials + update tunnel endpoint (SOCKS5 or HTTP). | `127.0.0.1:10810` |
| **Voice HTTP** | Optional redirect target when **TCP Redirect** is ON (must allow port `2083`). | `127.0.0.1:10953` |

> **Using one SOCKS5 proxy?** Put its `host:port` in **Media SOCKS5** and **Discord Proxy**, keep **TCP Redirect** OFF, and click **Save & Apply**.

---

## Requirements

- **OS:** Windows 10 or Windows 11 (x64)
- **Proxy:** A **SOCKS5** proxy with `UDP ASSOCIATE` enabled *(HTTP proxies cannot carry UDP voice)*
- **Files:** Keep `discord-voice-proxy.exe` and `discord_hook.dll` in the same folder

---

<details>
<summary><b>How It Works, Build & Limitations</b> (click to expand)</summary>

### Files

| File | Purpose |
|---|---|
| `discord-voice-proxy.exe` | Native Win32 control panel |
| `discord_hook.dll` | Injected socket hook (TCP + UDP + Update tunnel) |
| `injector.exe` | Optional CLI injector |
| `voicehook.log` | Runtime log created next to the DLL |

### Under the Hood
- Injects `discord_hook.dll` into `Discord.exe` (and `discord_media.exe` for Phoenix).
- Patches Winsock IAT entries (`connect`, `WSAConnect`, `sendto`, `recvfrom`, `WSASendMsg`, `WSASendTo`, `WSARecvFrom`) and re-patches lazy-loaded voice modules.
- Rewrites `getaddrinfo`/`GetAddrInfoW` for `updates.discord.com` & `*.discordapp.net` to a local `127.0.0.1:443` SNI tunnel so updates bypass poisoned local DNS.
- Settings are stored in `HKCU\Software\DiscordVoiceProxy` and reloaded every second without restarting Discord.

### Build from Source
Requires MinGW-w64 / LLVM-MinGW (`g++`, `gcc`, `windres`):
```bat
set MINGW_BIN=C:\path\to\llvm-mingw\bin
build.bat
```

### Limitations
- Windows x64 only; relays public IPv4 UDP media (LAN/loopback is untouched).
- Antivirus/EDR may flag DLL injection tools — build from source if preferred.

</details>

## License

Licensed under **GPL-3.0-or-later** — see [LICENSE](LICENSE) and [CHANGELOG.md](CHANGELOG.md).
