@echo off
setlocal
cd /d "%~dp0"
python embed.py || exit /b 1
windres -c 65001 app.rc -O coff -o res.o || exit /b 1
g++ -std=c++17 -O3 -s -static -mwindows main.cpp res.o -lws2_32 -lshell32 -o solve67.exe || exit /b 1
echo Built solve67.exe
