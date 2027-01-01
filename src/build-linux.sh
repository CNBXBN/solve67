#!/bin/sh
set -eu
cd "$(dirname "$0")"
python3 embed.py
"${CXX:-g++}" -std=c++17 -O3 -pthread main.cpp -o solve67 -ldl
echo "./solve67"
