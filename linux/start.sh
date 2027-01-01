#!/bin/sh
set -eu
cd "$(dirname "$0")"
case "$(uname -m)" in
  x86_64|amd64) exec ./solve-x86_64 "$@" ;;
  aarch64|arm64) exec ./solve-aarch64 "$@" ;;
  *) echo "请使用源码包中的 build-linux.sh 在此架构上编译。" >&2; exit 1 ;;
esac
