#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$script_dir/../.."
build_dir=build/riscv64
cache_dir="$PWD/build/ccache"

mkdir -p "$cache_dir"
export CCACHE_DIR="$cache_dir"

jobs=-j4
for argument in "$@"; do
    case "$argument" in
        -j|--jobs|-j*|--jobs=*) jobs= ; break ;;
    esac
done

if [ -n "$jobs" ]; then
    set -- "$jobs" "$@"
fi

exec ninja -C "$build_dir" "$@"
