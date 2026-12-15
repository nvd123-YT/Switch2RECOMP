#!/bin/sh
# SwitchRecomp (the tool) for macOS: needs SDL2, SDL2_ttf and SDL2_image (brew install sdl2 sdl2_ttf sdl2_image,
# or point SDL2_PREFIX at a local build). like the linux build, the package carries its own SDL2 in lib/ (found
# through the rpath), the system's is used when that folder is missing
cd "$(dirname "$0")"
PREFIX=""
for c in "$SDL2_PREFIX" "$(brew --prefix 2>/dev/null)" /opt/homebrew /usr/local "$HOME/Tools/SDL2-install"; do
  if [ -n "$c" ] && [ -f "$c/include/SDL2/SDL_ttf.h" ] && [ -f "$c/include/SDL2/SDL_image.h" ]; then PREFIX=$c; break; fi
done
if [ -z "$PREFIX" ]; then echo "SDL2_ttf/SDL2_image not found: brew install sdl2 sdl2_ttf sdl2_image, or set SDL2_PREFIX"; exit 1; fi
CFLAGS="-I$PREFIX/include/SDL2 -I$PREFIX/include"
LIBS="-L$PREFIX/lib -lSDL2_ttf -lSDL2_image -lSDL2"
if command -v pkg-config >/dev/null 2>&1; then
  PC=$(pkg-config --cflags --libs sdl2 SDL2_ttf SDL2_image 2>/dev/null) && [ -n "$PC" ] && { CFLAGS=""; LIBS="$PC"; }
fi
cc -O2 -Wall -Wno-missing-braces main.c gfx.c music.c openpanel.m -o ${1:-../SwitchRecomp} $CFLAGS $LIBS -lm -framework AppKit -Wl,-rpath,'@executable_path/../lib' -Wl,-rpath,'@executable_path/lib' -Wl,-headerpad_max_install_names
