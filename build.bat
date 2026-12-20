@echo off
setlocal
where g++ >nul 2>nul || (echo g++ not found in PATH & exit /b 1)
where windres >nul 2>nul || (echo windres not found in PATH & exit /b 1)

set "TMPD=%TEMP%\netmeter_build"
if not exist "%TMPD%" mkdir "%TMPD%"

rem Some MinGW-w64 builds (e.g. WinLibs GCC 16) link their own
rem default-manifest.o automatically, which conflicts with the manifest
rem embedded through NetMeter.rc ("multiple non-default manifests").
rem An empty default-manifest.o found first via -B suppresses it.
if not exist "%TMPD%\default-manifest.o" (
    > "%TMPD%\empty.c" echo /* empty */
    gcc -c "%TMPD%\empty.c" -o "%TMPD%\default-manifest.o" || exit /b 1
)

windres NetMeter.rc -O coff -o "%TMPD%\NetMeter_res.o" || exit /b 1
g++ -std=c++17 -O2 -s -static -municode -mwindows -DUNICODE -D_UNICODE ^
    -Wall -Wextra -finput-charset=UTF-8 NetMeter.cpp "%TMPD%\NetMeter_res.o" -o NetMeter.exe ^
    -B"%TMPD%" -liphlpapi -ldwmapi -lshell32 -lgdi32 -luser32 -ladvapi32 || exit /b 1

echo Built NetMeter.exe
