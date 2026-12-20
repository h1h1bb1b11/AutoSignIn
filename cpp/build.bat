@echo off
chcp 65001 >nul
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "GXX="
where g++ >nul 2>nul && set "GXX=g++"

if not defined GXX (
  for /d %%D in ("%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs*") do (
    if exist "%%~fD\x86_64-w64-mingw32\bin\g++.exe" set "GXX=%%~fD\x86_64-w64-mingw32\bin\g++.exe"
    for /d %%E in ("%%~fD\mingw64*") do (
      if exist "%%~fE\bin\g++.exe" set "GXX=%%~fE\bin\g++.exe"
    )
  )
)

if not defined GXX (
  for /d %%D in ("C:\Users\%USERNAME%\.cache\mingw64*") do (
    if exist "%%~fD\bin\g++.exe" set "GXX=%%~fD\bin\g++.exe"
  )
)

if not defined GXX (
  echo 找不到 g++。请先安装 MinGW-w64：
  echo    winget install BrechtSanders.WinLibs.POSIX.UCRT
  pause
  exit /b 1
)

echo 编译器：!GXX!

rem 图标资源：windres 与 g++ 同目录
for %%I in ("!GXX!") do set "WINDRES=%%~dpIwindres.exe"
set "RES="
if exist "%~dp0icon.rc" (
  if exist "!WINDRES!" (
    "!WINDRES!" -i "%~dp0icon.rc" -o "%~dp0icon.o"
    if not errorlevel 1 set "RES=icon.o"
  )
)

"!GXX!" -std=c++17 -O2 -municode -mwindows -static ^
  -finput-charset=UTF-8 -fexec-charset=UTF-8 ^
  main.cpp !RES! -o AutoSignIn.exe ^
  -lwinhttp -liphlpapi -lws2_32 -lshell32 -luser32 -lgdi32

if errorlevel 1 (
  echo.
  echo 编译失败。
  pause
  exit /b 1
)

echo.
echo 编译成功：%~dp0AutoSignIn.exe
