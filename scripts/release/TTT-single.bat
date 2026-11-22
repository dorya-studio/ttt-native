@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem TTT-Native (Windows): the original game, single play (memory card in data\card).
rem First run: the setup screen builds the game from your disc image. Variables: TTT.bat.
setlocal
set ROOT=%~dp0
if "%UPSCALE%"=="" set UPSCALE=auto
if "%SCALE%"=="" set SCALE=2
rem Full screen: FULLSCREEN=0/1, else the launcher's Display setting (online.ini), else full screen.
if not "%FULLSCREEN%"=="" set RT_BOOT_FULLSCREEN=%FULLSCREEN%
if "%FULLSCREEN%"=="" findstr /b "fullscreen=" "%ROOT%online.ini" >nul 2>&1 || set RT_BOOT_FULLSCREEN=1
set EXTRA=
rem A "pack" or "hudfont" folder next to the program (the HD pack archive) is used when present.
if "%PACK%"=="" if exist "%ROOT%pack\kinds.tsv" set PACK=%ROOT%pack
if "%HUDFONT%"=="" if exist "%ROOT%hudfont\font.png" set HUDFONT=%ROOT%hudfont
if not "%PACK%"=="" set EXTRA=--gs-asset-textures "%PACK%"
if not "%HUDFONT%"=="" set EXTRA=%EXTRA% --hud-font bitmap --hud-font-dir "%HUDFONT%"
if not exist "%ROOT%logs" mkdir "%ROOT%logs"
"%ROOT%rt-boot.exe" --gs d3d11 --render native --native-chars --native-stage --native-vu1x --native-hud --gs-scale %UPSCALE% --gs-display-fbp 0x8c:0 --unlock-all --combo-window 3 --dump-dir "%ROOT%logs" --window --scale %SCALE% %EXTRA% %* > "%ROOT%logs\single.log" 2>&1
endlocal
