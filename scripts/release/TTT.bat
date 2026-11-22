@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem TTT-Native (Windows): the launcher (the online lobby); its "original game" choice runs single
rem play (--from-launcher: its pause menu's "Return to Launcher" brings the launcher back, Quit or
rem closing the window ends here: exit 22). First run: the setup screen builds the game from your
rem disc image.
rem   SCALE (window size, default 2), FULLSCREEN=0/1 (default: the launcher's Display setting),
rem   UPSCALE (default auto),
rem   PACK=folder (an optional texture pack), HUDFONT=folder (an optional bitmap HUD font).
setlocal
set ROOT=%~dp0
if "%UPSCALE%"=="" set UPSCALE=auto
if "%SCALE%"=="" set SCALE=2
if not "%FULLSCREEN%"=="" set RT_BOOT_FULLSCREEN=%FULLSCREEN%
set EXTRA=
rem A "pack" or "hudfont" folder next to the program (the HD pack archive) is used when present.
if "%PACK%"=="" if exist "%ROOT%pack\kinds.tsv" set PACK=%ROOT%pack
if "%HUDFONT%"=="" if exist "%ROOT%hudfont\font.png" set HUDFONT=%ROOT%hudfont
if not "%PACK%"=="" set EXTRA=--gs-asset-textures "%PACK%"
if not "%HUDFONT%"=="" set EXTRA=%EXTRA% --hud-font bitmap --hud-font-dir "%HUDFONT%"
if not exist "%ROOT%logs" mkdir "%ROOT%logs"
set OPT=--gs d3d11 --render native --native-chars --native-stage --native-vu1x --native-hud --gs-scale %UPSCALE% --gs-display-fbp 0x8c:0 --unlock-all --combo-window 3 --dump-dir "%ROOT%logs" --window --scale %SCALE%
set RES=
:again
"%ROOT%rt-boot.exe" %OPT% %EXTRA% --lobby %RES% %* > "%ROOT%logs\online-lobby.log" 2>&1
set CODE=%errorlevel%
set RES=
if "%CODE%"=="20" goto single
if "%CODE%"=="21" (
  set RES=--lobby-resume
  goto again
)
endlocal
goto :eof

:single
"%ROOT%rt-boot.exe" %OPT% %EXTRA% --from-launcher %* > "%ROOT%logs\single.log" 2>&1
if "%errorlevel%"=="22" goto done
goto again
:done
endlocal
goto :eof
