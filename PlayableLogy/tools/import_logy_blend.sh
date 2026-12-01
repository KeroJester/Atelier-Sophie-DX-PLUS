#!/usr/bin/env bash
set -euo pipefail

tools_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
game_dir="$(cd -- "$tools_dir/../../.." && pwd)"

if [[ "${1:-}" == --help || "${1:-}" == -h ]]; then
    printf '%s\n' "Usage: import_logy_blend.sh [project.blend] [--dry-run] [--action ACTION] [--source DIRECTORY]"
    printf '%s\n' "Defaults to Logy-Coat.blend beside the game executable. Set BLENDER_BIN to override Blender."
    exit
fi

project="$game_dir/Logy-Coat.blend"
if [[ "${1:-}" != -* && -n "${1:-}" ]]; then
    project="$1"
    shift
fi
if [[ ! -f "$project" ]]; then
    printf 'Blender project not found: %s\n' "$project" >&2
    exit 1
fi
project="$(realpath -- "$project")"

blender_bin="${BLENDER_BIN:-$game_dir/../Blender/blender}"
if [[ -z "${BLENDER_BIN:-}" && ! -x "$blender_bin" ]]; then
    blender_bin=blender
fi
if ! command -v "$blender_bin" >/dev/null; then
    printf 'Blender not found. Set BLENDER_BIN to the Blender executable.\n' >&2
    exit 1
fi

exec "$blender_bin" --background "$project" --python-exit-code 1 \
    --python "$tools_dir/logy_blender.py" -- import "$@"
