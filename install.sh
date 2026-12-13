#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

mkdir -p ~/.config/omalauncher/widgets \
         ~/.local/src/celeste-owl \
         ~/.local/bin \
         ~/.local/share/celeste-owl/audio \
         ~/.cache/celeste-owl

cp "$HERE"/src/*.c ~/.local/src/celeste-owl/
cp "$HERE"/src/*.h ~/.local/src/celeste-owl/
cp "$HERE"/audio/*.ogg ~/.local/share/celeste-owl/audio/
cp "$HERE"/audio/*.wav ~/.local/share/celeste-owl/audio/
cp "$HERE"/celeste.owl ~/.config/omalauncher/widgets/
cp "$HERE"/README.md ~/.config/omalauncher/widgets/celeste-README.md

pacman -S --needed pulseaudio

gcc -O2 -std=gnu11 -Wall -Wextra \
  -o ~/.local/bin/celeste-owl \
  ~/.local/src/celeste-owl/main.c \
  ~/.local/src/celeste-owl/celeste.c -lm

echo "Celeste installed. Open the Celeste Classic app from the drawer."
