# Celeste Classic for omalauncher

`celeste.owl` is a full-screen, offline app for **Celeste Classic** (Maddy Thorson and Noel Berry), with no webview. It includes music and sound effects, a virtual stick, an fps counter, and on-screen buttons.

## Files

| Item | Path |
|---|---|
| App and controls | `~/.config/omalauncher/widgets/celeste.owl` |
| Renderer source | `~/.local/src/celeste-owl/main.c`, `celeste.c` |
| Generated headers | `~/.local/src/celeste-owl/celeste.h`, `font_data.h`, `gfx_data.h`, `tilemap.h` |
| Binary | `~/.local/bin/celeste-owl` |
| Audio | `~/.local/share/celeste-owl/audio/*.ogg`, `*.wav` |
| Live state | `~/.cache/celeste-owl/frame.txt`, `~/.cache/celeste-owl/input` |
| This guide | `~/.config/omalauncher/widgets/celeste-README.md` |

`README.md` in this folder is the launcher documentation; this file documents the game only.

## Requirements

The app declares `requires { pacman: ["pulseaudio"] }` and omalauncher installs it. Rebuilding the renderer needs `gcc` and the usual Arch build tools; the game does not need `libpng` or `zlib` because Canvas draws the grid directly.

## How it works

1. The `celeste-owl` binary runs the game at 30 fps and writes a **128×128 character grid** to `frame.txt`: one character per pixel, using the PICO-8 palette (`0`–`f`, `.` = background color). The first line is `0.` while running and `0p` while paused; the second character is the pause flag.
2. The app reads that file with `file()` and draws it with `sprite(rows, 0, 0, W / 128, palette: C)`. Each character becomes a screen-pixel-aligned square: no PNG, no terminal, no blurry scaling.
3. A single `onTouch` on the control panel reads every finger and writes `m N` to `~/.cache/celeste-owl/input` when the mask changes: left 1, right 2, up 4, down 8, jump 16, dash 32. The same `onTouch` detects **Pause** and **Reset** from the finger's starting position and writes `pause` or `reset`.
4. Music and sound effects play through `paplay` as direct children of the renderer; they die with it when the app closes.

## Controls

- **Move**: virtual stick. Push the thumb past the inner ring. There is hysteresis: it engages at 26 dp and releases at 12 dp, to avoid flicker at the edge.
- **Jump**, **Dash**: hold one down with one finger while moving the stick with another.
- **Pause** freezes the simulation and shows a **PAUSED** panel over the image; level drawing may keep animating, but the player does not move. Tap again to resume. **Reset** restarts the game.
- Labels: `Move`, `Jump`, `Dash`, `Pause`, `Reset`.
- Layout: stick on the left; `Jump` and `Dash` together on the right, with `Pause` and `Reset` below.

On the title screen, Jump (or Dash) starts the game.

## Installing from a clone

```sh
sh install.sh
```

The script copies the app, guide, renderer sources, headers, and audio into place, installs `pulseaudio`, builds the binary, and runs `owl-check` on the installed app. Reload the app afterwards.

Keep the clone somewhere persistent, such as `~/.local/src/celeste-omalauncher`; `/tmp` may be cleared. To iterate, edit the clone and run `sh install.sh` again. It is idempotent: it redeploys every file, rebuilds `celeste-owl`, and checks the saved app, waiting for the launcher to load it. Reopen the app after a renderer rebuild so it uses the new binary.

## Rebuilding

```sh
gcc -O2 -std=gnu11 -Wall -Wextra \
  -o ~/.local/bin/celeste-owl \
  ~/.local/src/celeste-owl/main.c \
  ~/.local/src/celeste-owl/celeste.c -lm
```

Then reload the app and check the result with:

```sh
owl-check ~/.config/omalauncher/widgets/celeste.owl
```

## OWL limitations encountered

These are the launcher-side constraints that shaped the current design. They are worth documenting for anyone building more complex controls.

- **Multi-touch has positions but no pointer identity or edge events.** `touches` reports where fingers are, but not which finger went down or came up. A missed release leaves a held bit stuck, so the app treats each `m N` mask as authoritative and the renderer also auto-releases a press after 600 ms.
- **A tap can be shorter than one frame.** At ~30 fps a frame lasts ~33 ms. OWL writes the input file, but a release arrived in the same poll interval as its press in early tests. The renderer now polls every 4 ms between frames and holds every press for at least 120 ms.
- **Per-node `onPress`/`onRelease` did not combine reliably.** Repeated events and lost releases made two-finger combinations (`Jump` + `Dash`) flicker. A single `onTouch` over the control `Canvas`, with manual hit rectangles, is the current compromise.
- **`onTap` on a parent node draws a ripple over the whole node** and can swallow sibling handlers. `Pause` and `Reset` are therefore detected from the starting position of a finger inside `touches`, not with `onTap`.
- **Android edge gestures can steal touches near the border.** The stick center had to move to x=120 dp and its hit zone was limited to a 152 dp square to keep left+Jump usable.
- **`last(header)` returns the entire line**, not the last character. The pause flag uses `drop(header, 1) == "p"` instead.
- **`owl-check` has no preview for `Terminal` apps.** The Canvas path is used because it previews and draws pixel-aligned squares from the character grid; the Terminal experiment rendered black in the launcher and had no preview.
- **A dependency warning can be stale.** The launcher checks the commands of a newly saved `.owl` with `command -v`, and clears `.errors/<app>.txt` on every recompile. If `celeste-owl` is still being built when the app first appears, the warning `runs 'celeste-owl', which isn't installed` survives even once the binary is in PATH. `install.sh` copies `celeste.owl` after the build so this cannot happen; re-saving the app clears an old warning. It does not mean a pacman package is missing.
- **Input still goes through `run("echo ...")`**, which spawns a shell per state change (~10–30 ms). That is the main remaining control lag. A native pointer/key event API in OWL would remove it.

## Troubleshooting

- **No sound:** check `pactl info` and that `pulseaudio` is installed; `paplay` processes only live while the app is open.
- **Black image:** verify that `~/.local/bin/celeste-owl` exists and that `owl-check celeste.owl` reports no errors.
- **Controls do not respond:** inspect `~/.cache/celeste-owl/input`; every mask change should add an `m N` line.
- **The `NN fps` counter at the top right** counts frames generated by the renderer. The first second may show a partial value; afterwards it settles near 30.
