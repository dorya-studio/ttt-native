#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# TTT-Native (macOS): the original game, single play (memory card in the data folder).
# First run: the setup screen builds the game from your disc image. Variables: TTT.command.
ROOT="$(cd "$(dirname "$0")" && pwd)"
xattr -dr com.apple.quarantine "$ROOT" 2>/dev/null
LOGS="$HOME/Library/Logs/TTT-Native"
mkdir -p "$LOGS"
OPT=(--gs metal --render native --native-chars --native-stage --native-vu1x --native-hud
     --gs-scale "${UPSCALE:-auto}" --gs-display-fbp 0x8c:0 --unlock-all --combo-window 3
     --dump-dir "$LOGS" --window --scale "${SCALE:-2}")
# A "pack" or "hudfont" folder next to the program (the HD pack archive) is used when present.
[ -z "$PACK" ] && [ -f "$ROOT/pack/kinds.tsv" ] && PACK="$ROOT/pack"
[ -z "$HUDFONT" ] && [ -f "$ROOT/hudfont/font.png" ] && HUDFONT="$ROOT/hudfont"
[ -n "$PACK" ] && OPT+=(--gs-asset-textures "$PACK")
[ -n "$HUDFONT" ] && OPT+=(--hud-font bitmap --hud-font-dir "$HUDFONT")
# Full screen: FULLSCREEN=0/1, else the launcher's Display setting (online.ini), else full screen.
if [ -n "$FULLSCREEN" ]; then export RT_BOOT_FULLSCREEN="$FULLSCREEN"
elif ! grep -qs '^fullscreen=' "$ROOT/online.ini"; then export RT_BOOT_FULLSCREEN=1; fi
"$ROOT/rt-boot" "${OPT[@]}" "$@" > "$LOGS/single.log" 2>&1
