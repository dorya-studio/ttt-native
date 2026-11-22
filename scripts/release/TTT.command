#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# TTT-Native (macOS): the launcher (the online lobby); its "original game" choice runs single play
# (--from-launcher: its pause menu's "Return to Launcher" brings the launcher back, Quit or closing
# the window ends here: exit 22). First run: the setup screen builds the game from your disc image.
# This Terminal window stays open while the game runs; closing it quits the game.
#   SCALE (window size, default 2), FULLSCREEN=0/1 (default: the launcher's Display setting),
#   UPSCALE (default auto),
#   PACK=folder (an optional texture pack), HUDFONT=folder (an optional bitmap HUD font).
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
[ -n "$FULLSCREEN" ] && export RT_BOOT_FULLSCREEN="$FULLSCREEN"
RES=()
while :; do
  "$ROOT/rt-boot" "${OPT[@]}" --lobby "${RES[@]}" "$@" > "$LOGS/online-lobby.log" 2>&1
  code=$?
  RES=()
  if [ "$code" = 20 ]; then
    "$ROOT/rt-boot" "${OPT[@]}" --from-launcher "$@" > "$LOGS/single.log" 2>&1
    [ $? = 22 ] && break
    continue
  fi
  if [ "$code" = 21 ]; then RES=(--lobby-resume); continue; fi
  break
done
