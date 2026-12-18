@echo off
rem Eternal Darkness Recomp (Windows, 64-bit): the ready-made game folder.
rem Put your own image of the disc (.iso or .gcm: European GEDP01, USA GEDE01,
rem Japanese GEDJ01 or Korean GEDW01) in the dump folder, then run this. Each
rem disc has a game of its own here: EternalDarkness.exe (European) and
rem EternalDarkness-<id>.exe, with its own saves. The first start reads the
rem game's program from the disc into generated\main.dol (generated-<id>\ for
rem the others); the graphics, sound and music always come from the disc. The
rem launcher lists every disc it finds and its Play starts that disc's game.
cd /d "%~dp0"
setlocal EnableExtensions EnableDelayedExpansion
set "iso="
rem The disc chosen last (settings.ini's "disc = "), if it is still there.
if exist settings.ini for /f "usebackq tokens=1,* delims==" %%a in ("settings.ini") do (
  if /i "%%a"=="disc " (
    set "last=%%b"
    set "last=!last:~1!"
    if exist "!last!" set "iso=!last!"
  )
)
rem Else the first disc found, as the launcher's own folder scan names it
rem ("dump/x.iso", "x.iso"), so it isn't listed twice.
for %%f in (dump\*.iso dump\*.gcm) do if not defined iso set "iso=dump/%%~nxf"
for %%f in (*.iso *.gcm) do if not defined iso set "iso=%%~nxf"
if not defined iso (
  echo Put your Eternal Darkness disc image ^(.iso or .gcm^) in
  echo   %~dp0dump
  echo then start the game again.
  pause
  exit /b 1
)
set "id="
set /p id=<"!iso!"
set "id=!id:~0,6!"
set "exe=" & set "dol="
if "!id!"=="GEDP01" set "exe=EternalDarkness.exe" & set "dol=generated/main.dol"
if "!id!"=="GEDE01" set "exe=EternalDarkness-GEDE01.exe" & set "dol=generated-gede01/main.dol"
if "!id!"=="GEDJ01" set "exe=EternalDarkness-GEDJ01.exe" & set "dol=generated-gedj01/main.dol"
if "!id!"=="GEDW01" set "exe=EternalDarkness-GEDW01.exe" & set "dol=generated-gedw01/main.dol"
if not defined exe (
  echo !iso! is not an Eternal Darkness disc ^(GEDP01, GEDE01, GEDJ01 or GEDW01^).
  pause
  exit /b 1
)
if not exist logs mkdir logs
rem Keep the last session's log: it is the only record of what went wrong.
if exist logs\play.log move /y logs\play.log logs\play-prev.log >nul
rem main.dol with a forward slash: the first start makes the folder from the
rem path's last "/" (b453381) before it writes main.dol there.
"!exe!" !dol! --iso "!iso!" --max-blocks 1000000000000000 > logs\play.log 2>&1
