#!/bin/bash
# A development build of one board: its own folder, its own version, nothing packed into dist/.
#   bash dev.sh <board> <word>      e.g.  bash dev.sh ai-speaker-mic cam1   ->  build/ai-speaker-mic-dev, "1.0.0-cam1"
# The program to send over the air is build/<board>-dev/sapphire-<board>.bin (PUT /firmware, signed).
# The release build (../build.sh) and its folder are not touched.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
BOARD="${1:-}"; WORD="${2:-dev}"
[ -f "$HERE/main/boards/$BOARD.c" ] || { echo "Usage: bash dev.sh <board> <word>"; ls "$HERE"/main/boards/*.c | xargs -n1 basename | sed 's/\.c$//'; exit 1; }
if [ -z "${IDF_PATH:-}" ]; then        # as ../build.sh: an ESP-IDF unpacked under the tree's tmp/
    ROOT="$(cd "$HERE/../.." && pwd)"
    near=("$ROOT"/tmp/esp-idf-dl/esp-idf-v*)
    [ -d "${near[0]}" ] && export IDF_PATH="${near[0]}"
    [ -z "${IDF_TOOLS_PATH:-}" ] && [ -d "$ROOT/tmp/esp-idf-tools" ] && export IDF_TOOLS_PATH="$ROOT/tmp/esp-idf-tools"
fi
[ -f "${IDF_PATH:-}/export.sh" ] || { echo "No ESP-IDF found. Set IDF_PATH to an ESP-IDF v5.5 folder."; exit 1; }
export GIT_CEILING_DIRECTORIES="$(dirname "$(dirname "$HERE")")"
if [ -z "${IDF_PYTHON_ENV_PATH:-}" ] && [ -n "${IDF_TOOLS_PATH:-}" ]; then
    envs=("$IDF_TOOLS_PATH"/python_env/idf*_env)
    [ ${#envs[@]} -eq 1 ] && [ -d "${envs[0]}" ] && export IDF_PYTHON_ENV_PATH="${envs[0]}"
fi
. "$IDF_PATH/export.sh" > /dev/null
cd "$HERE"
BUILD="build/$BOARD-dev"
mkdir -p "$BUILD"
idf.py -B "$BUILD" -D "BOARD=$BOARD" -D "DEV_VER=$WORD" -D "SDKCONFIG=$HERE/$BUILD/sdkconfig" build
ls -l "$BUILD/sapphire-$BOARD.bin"
