#!/usr/bin/env bash
#
# build_presets.sh — build the ThumbyOne release firmware presets reproducibly.
#
# Each preset's flag set is pinned here as the SINGLE source of truth, so the
# release UF2s can never drift the way ad-hoc `build_*/` dirs have (e.g. stray
# ELITE/ROGUE=ON, or a preset silently built with the wrong FAT offset). Every
# preset passes the COMPLETE 12-flag set explicitly — nothing is left to CMake
# defaults or a stale cache.
#
# Layout rules baked in:
#   * Standard build = everything ON + ThumbyCraft slot; Cue and Indemnity are
#     Mote games (they live in /mote/), so WITH_ELITE and WITH_ROGUE stay OFF —
#     except the explicit `rogue` preset, which ships Cue as a slot on purpose.
#
# Usage:
#   ./build_presets.sh                 # build the main release UF2s (MAIN_PRESETS below)
#   ./build_presets.sh all             # build every preset defined below
#   ./build_presets.sh nodoom nomd     # build only the named presets
#   ./build_presets.sh list            # list preset names + their flags
#
# Env knobs:
#   JOBS=8        parallel build jobs (default: nproc)
#   OUT_DIR=...   where finished firmware_thumbyone*.uf2 are copied
#                 (default: the workspace root one level up — the folder the
#                  device is flashed from: \\wsl...\home\maustin\thumby-color)
#   CLEAN=1       wipe each preset's build dir before configuring
#   PICO_SDK_PATH=...  override the SDK (else CMakeLists' default is used)
#   MOTE_DIR=...  Mote tree for the Mote slot. Default: ../mote-thumbyone,
#                 a worktree of the mote repo's `thumbyone` branch — the
#                 Mote release ThumbyOne ships. mote/main moves on for other
#                 platforms (VR, Android, Playdate); ThumbyOne takes a new
#                 Mote only when that branch is moved forward on purpose.
#                 Set up once with:
#                   git -C ../mote worktree add ../mote-thumbyone thumbyone
#
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Default to the workspace root (parent of the repo) — the folder the device is
# flashed from. Override with OUT_DIR=... (e.g. the repo dir) if needed.
OUT_DIR="${OUT_DIR:-$(dirname "$REPO_DIR")}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"
MOTE_DIR="${MOTE_DIR:-$(dirname "$REPO_DIR")/mote-thumbyone}"
[ -f "$MOTE_DIR/os/device/CMakeLists.txt" ] || {
  echo "!! no Mote tree at $MOTE_DIR — see MOTE_DIR in the header"; exit 1; }

# Complete standard flag set — every WITH_* stated explicitly.
STD="\
-DTHUMBYONE_WITH_NES=ON  -DTHUMBYONE_WITH_P8=ON    -DTHUMBYONE_WITH_DOOM=ON \
-DTHUMBYONE_WITH_MPY=ON  -DTHUMBYONE_WITH_SCUMM=ON -DTHUMBYONE_WITH_MOTE=ON \
-DTHUMBYONE_WITH_CRAFT=ON -DTHUMBYONE_WITH_MD=ON   -DTHUMBYONE_WITH_PCE=ON \
-DTHUMBYONE_WITH_ROGUE=OFF -DTHUMBYONE_WITH_ELITE=OFF -DTHUMBYONE_WITH_ROGUE9=OFF"

# Two-slot custom overlay: PICO-8 + MicroPython only. Everything else off,
# including MD/PCE (they live inside the NES slot, which CMake rejects when
# NES=OFF). Leaves ~14 MB of shared FAT for carts and .py games.
#
# WARNING: this layout puts the FAT and both scratch regions below 4 MB,
# which is outside what any shipped preset exercises. A reported data-loss
# bug on this layout (all /games and /carts entries lost) is NOT yet root
# caused — see the sub-4 MB ATRANS notes in common/fs/thumbyone_disk.c and
# rp2_flash.c. Do not put irreplaceable files on a device running it.
P8MPY="\
-DTHUMBYONE_WITH_NES=OFF   -DTHUMBYONE_WITH_MD=OFF    -DTHUMBYONE_WITH_PCE=OFF \
-DTHUMBYONE_WITH_DOOM=OFF  -DTHUMBYONE_WITH_SCUMM=OFF -DTHUMBYONE_WITH_MOTE=OFF \
-DTHUMBYONE_WITH_CRAFT=OFF"

# Preset table: "suffix|<flags>". Empty suffix => firmware_thumbyone.uf2.
# A later -D overrides the STD value it repeats, so each line is the full,
# unambiguous flag set for that preset.
PRESETS=(
  "|$STD"                                                        # default — full build
  "_nomd|$STD -DTHUMBYONE_WITH_MD=OFF"                           # no Mega Drive (+1 MB FAT)
  "_nodoom|$STD -DTHUMBYONE_WITH_DOOM=OFF"                       # no DOOM (+2.4 MB FAT)
  "_nodoom_nomd|$STD -DTHUMBYONE_WITH_DOOM=OFF -DTHUMBYONE_WITH_MD=OFF"
  "_nompy|$STD -DTHUMBYONE_WITH_MPY=OFF"                         # no MicroPython slot
  "_nodoom_nompy|$STD -DTHUMBYONE_WITH_DOOM=OFF -DTHUMBYONE_WITH_MPY=OFF"
  "_nocraft|$STD -DTHUMBYONE_WITH_CRAFT=OFF"                     # no ThumbyCraft slot
  "_rogue|$STD -DTHUMBYONE_WITH_ROGUE=ON"                        # ships Cue as a slot (non-standard)
  # Community hardware mod: stock slot set, but driving a 1.44" 128x128
  # NOT for the newer official Thumby Color screen (also an ST7735): every
  # standard firmware detects that one at boot. This preset forces the
  # mod module's own init, which would be wrong on an official unit.
  # ST7735S module instead of the stock GC9107 panel. See
  # common/lib/thumbyone_panel.h for the bring-up tuning knobs.
  "_st7735s|$STD -DTHUMBYONE_PANEL=ST7735S"
  # Community combo: NES + PICO-8 + MicroPython + Mote, no DOOM/SCUMM/Craft.
  #
  # WARNING: with MD off this lands the FAT at 0x370000 (3.4 MB), BELOW the 4 MB
  # line where "XIP_BASE + phys" stops being valid in a chained slot — the same
  # regime as the _p8mpy preset, including its unresolved data-loss bug. The
  # _md variant below is the same slot set with Mega Drive kept on, which pushes
  # the FAT to 0x470000 and out of that regime. Prefer the _md one.
  "_nes_p8_mpy_mote|$STD -DTHUMBYONE_WITH_MD=OFF -DTHUMBYONE_WITH_DOOM=OFF \
          -DTHUMBYONE_WITH_SCUMM=OFF -DTHUMBYONE_WITH_CRAFT=OFF"
  "_nes_p8_mpy_mote_md|$STD -DTHUMBYONE_WITH_DOOM=OFF \
          -DTHUMBYONE_WITH_SCUMM=OFF -DTHUMBYONE_WITH_CRAFT=OFF"
  # Two-slot custom build: PICO-8 + MicroPython only (see $P8MPY above).
  "_p8mpy|$STD $P8MPY"
  # Same two-slot build, driving the 1.44" ST7735S module.
  "_p8mpy_st7735s|$STD $P8MPY -DTHUMBYONE_PANEL=ST7735S"
  # Single-system / flavour presets — REVIEW the flag set before a release:
  #   these drop most slots and their exact intent isn't pinned yet.
  # "_mpyonly|-DTHUMBYONE_WITH_NES=OFF -DTHUMBYONE_WITH_P8=OFF -DTHUMBYONE_WITH_DOOM=OFF -DTHUMBYONE_WITH_SCUMM=OFF -DTHUMBYONE_WITH_MOTE=OFF -DTHUMBYONE_WITH_CRAFT=OFF -DTHUMBYONE_WITH_MD=OFF -DTHUMBYONE_WITH_PCE=OFF -DTHUMBYONE_WITH_MPY=ON"
  # "_scummonly|-DTHUMBYONE_WITH_NES=OFF -DTHUMBYONE_WITH_P8=OFF -DTHUMBYONE_WITH_DOOM=OFF -DTHUMBYONE_WITH_MPY=OFF -DTHUMBYONE_WITH_MOTE=OFF -DTHUMBYONE_WITH_CRAFT=OFF -DTHUMBYONE_WITH_MD=OFF -DTHUMBYONE_WITH_PCE=OFF -DTHUMBYONE_WITH_SCUMM=ON"
  # "_retro|... TODO: confirm which cores"
  # "_revert|... TODO: confirm intent"
)

# What a no-arg run builds — the set published as release assets.
MAIN_PRESETS=("" "_nomd" "_nodoom" "_nes_p8_mpy_mote_md")

flags_for() { local want="$1" e s; for e in "${PRESETS[@]}"; do s="${e%%|*}"; [ "$s" = "$want" ] && { printf '%s' "${e#*|}"; return 0; }; done; return 1; }

# Collapse a flag string to its EFFECTIVE values: presets start from $STD and
# then override, so the raw string legitimately contains e.g. "MD=ON ... MD=OFF"
# and reads as though MD were on. Last value wins, matching what CMake does.
effective_flags() {
  printf '%s\n' "$1" | tr ' ' '\n' | grep -E '^-D' | awk -F= '
    { key=$1; val=$2; if (!(key in seen)) { order[++n]=key; seen[key]=1 } v[key]=val }
    END { for (i=1;i<=n;i++) printf "%s=%s ", substr(order[i],3), v[order[i]] }' \
    | sed 's/THUMBYONE_WITH_//g; s/THUMBYONE_//g; s/ $//'
}

list_presets() {
  local e s f
  printf '%-40s %s\n' "UF2" "EFFECTIVE FLAGS"
  for e in "${PRESETS[@]}"; do
    s="${e%%|*}"; f="$(effective_flags "${e#*|}")"
    printf '%-40s %s\n' "firmware_thumbyone${s}.uf2" "$f"
  done
}

build_one() {
  local suffix="$1" flags bdir uf2 out
  flags="$(flags_for "$suffix")" || { echo "!! unknown preset '${suffix:-<default>}'"; return 1; }
  bdir="$REPO_DIR/build_rel${suffix:-_default}"
  out="$OUT_DIR/firmware_thumbyone${suffix}.uf2"
  echo "=================================================================="
  echo ">> preset: firmware_thumbyone${suffix}.uf2"
  echo "   flags:  $flags"
  echo "   build:  $bdir"
  echo "   mote:   $MOTE_DIR ($(git -C "$MOTE_DIR" rev-parse --short HEAD 2>/dev/null))"
  [ "${CLEAN:-0}" = "1" ] && rm -rf "$bdir"
  # shellcheck disable=SC2086
  cmake -S "$REPO_DIR" -B "$bdir" $flags -DTHUMBYONE_MOTE_DIR="$MOTE_DIR" >/dev/null
  cmake --build "$bdir" -j"$JOBS"
  uf2="$bdir/thumbyone.uf2"
  [ -f "$uf2" ] || { echo "!! build produced no $uf2"; return 1; }
  cp "$uf2" "$out"
  echo "   -> $out  ($(du -h "$out" | cut -f1))"
}

# ---- arg handling ----
case "${1:-}" in
  list)  list_presets; exit 0 ;;
  all)   TARGETS=(); for e in "${PRESETS[@]}"; do TARGETS+=("${e%%|*}"); done ;;
  "")    TARGETS=("${MAIN_PRESETS[@]}") ;;
  *)     TARGETS=(); for a in "$@"; do [ "$a" = "default" ] && a=""; TARGETS+=("$a"); done ;;
esac

mkdir -p "$OUT_DIR"
declare -a OK=() FAIL=()
for t in "${TARGETS[@]}"; do
  if build_one "$t"; then OK+=("firmware_thumbyone${t}.uf2"); else FAIL+=("firmware_thumbyone${t}.uf2"); fi
done

echo "=================================================================="
echo "built ${#OK[@]}: ${OK[*]:-none}"
[ "${#FAIL[@]}" -gt 0 ] && { echo "FAILED ${#FAIL[@]}: ${FAIL[*]}"; exit 1; }
echo "all requested presets built -> $OUT_DIR"
