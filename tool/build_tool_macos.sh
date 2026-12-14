#!/bin/sh
# SwitchRecomp (the tool) for macOS: needs SDL2, SDL2_ttf and SDL2_image (brew install sdl2 sdl2_ttf sdl2_image,
# or point SDL2_PREFIX at a local build). like the linux build, the package carries its own SDL2 in lib/ (found
# through the rpath), the system's is used when that folder is missing
cd "$(dirname "$0")"
PREFIX=""
if command -v brew >/dev/null 2>&1; then PREFIX=$(brew --prefix); fi
if [ -z "$PREFIX" ] && [ -n "$SDL2_PREFIX" ]; then PREFIX=$SDL2_PREFIX; fi
if [ -z "$PREFIX" ]; then PREFIX=/opt/homebrew; [ -d "$PREFIX/include" ] || PREFIX=/usr/local; fi
CFLAGS="-I$PREFIX/include/SDL2 -I$PREFIX/include"
LIBS="-L$PREFIX/lib -lSDL2_ttf -lSDL2_image -lSDL2"
if command -v pkg-config >/dev/null 2>&1; then
  PC=$(pkg-config --cflags --libs sdl2 SDL2_ttf SDL2_image 2>/dev/null) && [ -n "$PC" ] && { CFLAGS=""; LIBS="$PC"; }
fi
cc -O2 -Wall -Wno-missing-braces main.c gfx.c music.c -o ${1:-../SwitchRecomp} $CFLAGS $LIBS -lm -Wl,-rpath,'@executable_path/../lib' -Wl,-rpath,'@executable_path/lib'
