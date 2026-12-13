# Changelog

All notable changes to **Discord Voice Proxy** are documented in this file.

## [1.0.4] - 2026-12-13

### Fixed
- **Automatic SOCKS5 proxy reconnection**: Fixed a bug where disconnecting or restarting the proxy server permanently broke the UDP voice relay until Discord was restarted.
  - `SocksConnect()` now resets both the control TCP socket and UDP relay socket cleanly and applies a 3-second handshake timeout.
  - `RelayThread()` automatically retries `UDP ASSOCIATE` every 1.5 seconds (and immediately on outgoing UDP traffic after 500ms) whenever the proxy is offline or drops, and recovers from `WSAECONNRESET` / UDP send errors.
  - `DoInit()` now starts the relay thread even if the proxy is temporarily offline at startup so voice connects automatically once the proxy comes online.
  - `OpenProxyTunnel()` resets cached protocol detection on failure so switching between SOCKS5 and HTTP proxies recovers without restarting Discord.

### Changed
- **Complete UI redesign (Obsidian & Amber-Orange theme)**:
  - Rebuilt the control panel with a modern dark obsidian & orange theme, Windows 10/11 dark title bar, dark scrollbars, and double-buffered rendering.
  - Replaced the cluttered single-screen layout with a compact tabbed interface (**Control** | **Log**) and organized cards for **Status & Actions**, **Proxy Endpoints**, and **Routing Options**.
  - Redesigned the **Instructions** (`?`) window to match the dark Obsidian & Amber-Orange theme with quick setup steps and a dark scrollable guide.
- **Reusable UI component library**: Extracted the custom Win32 UI components into a standalone, dependency-free header (`src/ui/obsidian_ui.hpp`).
- **Self-contained release binaries**: Built statically and stripped (`-static -s`, `x86_64`) with zero external runtime dependencies (only built-in Windows 10/11 system/UCRT DLLs).

## [1.0.3] - 2026-12-08

### Changed
- Statically linked and stripped all release binaries (`-static -s`) to eliminate `libc++.dll`/`libunwind.dll` and `0xc000007b` runtime mismatch errors on end-user machines.

## [1.0.2] - 2026-12-04

### Fixed
- Fixed Discord Phoenix voice by also injecting `discord_media.exe`.

## [1.0.1] - 2026-12-01

### Added
- Routed Discord UI/API/gateway/CDN through the proxy via `--proxy-server` on **Restart Discord**.

## [1.0.0] - 2026-11-30

### Added
- Initial release of `discord_hook.dll`, `discord-voice-proxy.exe`, and `injector.exe`.
