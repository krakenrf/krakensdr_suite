#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# scripts/check-plugins-built.sh - after a build, every decoder plugin with a
# source folder (kraken_doa_v2/plugins/<id>/decoder.cpp) must have its program
# (build/decoder, build/decoder.exe on Windows). The normal build only warns
# for a plugin that fails to compile, so the others still build; the build
# check (.github/workflows/build.yml) fails on it with this. Exit 1 = one or
# more missing (named, with where to look).
set -u
cd "$(dirname "${BASH_SOURCE[0]}")/../kraken_doa_v2/plugins" || exit 2
missing=0 n=0
for src in */decoder.cpp; do
    [ -f "$src" ] || continue
    id="${src%/decoder.cpp}"
    n=$((n + 1))
    if [ -f "$id/build/decoder" ] || [ -f "$id/build/decoder.exe" ]; then
        echo "ok      $id"
    else
        echo "FAILED  $id - not built: search the build log above for plugins/$id"
        missing=1
    fi
done
[ "$n" -gt 0 ] || { echo "no plugin sources found"; exit 2; }
[ "$missing" = 0 ] && echo "all $n decoder plugins built"
exit $missing
