@echo off
setlocal
cd /d "%~dp0"

where gcc >nul 2>nul
if errorlevel 1 (
    echo [ERROR] gcc not found in PATH. Install MinGW-w64 and add its bin directory to PATH.
    exit /b 1
)
where windres >nul 2>nul
if errorlevel 1 (
    echo [ERROR] windres not found in PATH. It is part of MinGW-w64 binutils.
    exit /b 1
)

if not exist build mkdir build

echo [1/3] Compiling resource manifest...
windres resources\solve67_gui.rc -O coff -o build\solve67_gui.res
if errorlevel 1 exit /b 1

echo [2/3] Building command-line solver...
gcc -O3 -march=native -Wall -Wextra src\solve67.c -o build\solve67.exe
if errorlevel 1 exit /b 1

echo [3/3] Building GUI solver...
gcc -O3 -march=native -mwindows -Wall -Wextra src\solve67_gui.c build\solve67_gui.res -o build\solve67_gui.exe -lgdi32 -lcomctl32
if errorlevel 1 exit /b 1

echo.
echo Build OK:
echo   build\solve67_gui.exe
echo   build\solve67.exe
endlocal
