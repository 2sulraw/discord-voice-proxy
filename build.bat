@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Copyright (C) 2026 2sulraw
rem
rem Build Discord Voice Proxy: hook DLL + injector + control panel.
rem Requires a MinGW-w64 toolchain (LLVM-MinGW or mingw-w64) with g++ on PATH,
rem or set MINGW_BIN to the toolchain's bin folder.
setlocal enabledelayedexpansion

set ROOT=%~dp0
set SRC=%ROOT%src
set BUILD=%ROOT%build

set CXX=g++
set CC=gcc
set RC=windres
if defined MINGW_BIN (
    set CXX=%MINGW_BIN%\g++.exe
    set CC=%MINGW_BIN%\gcc.exe
    set RC=%MINGW_BIN%\windres.exe
    if not exist "!CXX!" set CXX=%MINGW_BIN%\x86_64-w64-mingw32-g++.exe
    if not exist "!CC!"  set CC=%MINGW_BIN%\x86_64-w64-mingw32-gcc.exe
    if not exist "!RC!"  set RC=%MINGW_BIN%\x86_64-w64-mingw32-windres.exe
)

if not exist "%BUILD%" mkdir "%BUILD%"

echo [1/3] hook DLL
%CXX% -shared -O2 -static -s -o "%BUILD%\discord_hook.dll" "%SRC%\version_proxy\version_proxy.cpp" -lws2_32 -lpsapi -ladvapi32
if errorlevel 1 goto fail

echo [2/3] injector
%CC% -O2 -static -s -o "%BUILD%\injector.exe" "%SRC%\version_proxy\injector.c"
if errorlevel 1 goto fail

echo [3/3] control panel
pushd "%SRC%\ctl"
%RC% resource.rc -O coff -o resource.o
popd
%CXX% -O2 -mwindows -static -s -o "%BUILD%\discord-voice-proxy.exe" "%SRC%\ctl\discordproxyctl.cpp" "%SRC%\ctl\resource.o" -lcomctl32 -ladvapi32 -luser32 -lgdi32 -lshell32
if errorlevel 1 goto fail

echo Build OK: discord_hook.dll, injector.exe, discord-voice-proxy.exe in %BUILD%
exit /b 0

:fail
echo Build FAILED.
exit /b 1
