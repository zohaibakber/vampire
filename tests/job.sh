#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
read -ra flags <<<"$(pkg-config --cflags --libs sdl3)"
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -DLIMIT_MS=500 \
    "$root/tests/job_probe.c" -o "$tmp/probe" "${flags[@]}"
SDL_VIDEO_DRIVER=dummy ASAN_OPTIONS=detect_leaks=0 timeout 20 "$tmp/probe"
