#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# scripts/check-plugins-built.sh - after a build, every decoder plugin with a
# source folder (kraken_doa_v2/plugins/<id>/decoder.cpp) must have its program
# (build/decoder, build/decoder.exe on Windows), and it must be this build's:
#   - executable, and not older than what plugins/Makefile makes it from (a
#     failed compile or link leaves the previous program in place)
#   - `decoder --info` answers with JSON whose id is the folder's name
# The normal build only warns for a plugin that fails to compile, so the
# others still build; the build check (.github/workflows/build.yml) fails on
# it with this. (`make -C kraken_doa_v2/plugins` alone does fail on one.)
# Exit 1 = one or more failed (named, with why).
set -u
cd "$(dirname "${BASH_SOURCE[0]}")/../kraken_doa_v2/plugins" || exit 2

PY=""
for p in python3 python; do
    "$p" -c 'import json' >/dev/null 2>&1 && { PY="$p"; break; }
done

# the first build input of plugin $1 newer than its program $2 ("" = none):
# the prerequisites in plugins/Makefile, and the objects made from them
newer_input() {
    local id="$1" exe="$2" p
    for p in "$id"/*.cpp "$id"/*.hpp "$id"/*.h "$id/CXXFLAGS" "$id/LICENSE" "$id"/build/obj/*.o \
             sdk/plugin_host.cpp sdk/kraken_plugin.hpp sdk/kraken_dsp.hpp sdk/kraken_fft.hpp sdk/build/*.o \
             lib/*.cpp lib/*.hpp lib/build/*.a lib/build/.flags ../external/pffft/*.[ch]; do
        if [ "$p" -nt "$exe" ]; then
            echo "$p"
            return
        fi
    done
}

# the id `decoder --info` reports; fails when its answer isn't JSON
info_id() {
    local js
    js="$("$1" --info 2>/dev/null </dev/null)" || return 1
    if [ -n "$PY" ]; then
        printf '%s' "$js" | "$PY" -c 'import json, sys
print(json.loads(sys.stdin.buffer.read().decode("utf-8"))["id"])' 2>/dev/null | tr -d '\r'
        return "${PIPESTATUS[1]}"
    fi
    # no python (a bare MSYS2): the shape only. The pattern must end at the id:
    # a "." there doesn't match a 4-byte UTF-8 character (an emoji in a help
    # text; wchar_t is 16 bits), so a trailing ".*" stops at the first one
    case "$js" in "{"*"}") ;; *) return 1 ;; esac
    local re='^\{"api":[0-9]+,"id":"([^"]*)"'
    [[ "$js" =~ $re ]] || return 1
    printf '%s\n' "${BASH_REMATCH[1]}"
}

failed=0 n=0
for src in */decoder.cpp; do
    [ -f "$src" ] || continue
    id="${src%/decoder.cpp}"
    n=$((n + 1))
    exe="$id/build/decoder"
    [ -f "$exe.exe" ] && exe="$exe.exe"
    why=""
    if [ ! -f "$exe" ]; then
        why="not built: search the build log above for plugins/$id"
    elif [ ! -x "$exe" ]; then
        why="$exe is not executable"
    else
        f="$(newer_input "$id" "$exe")"
        if [ -n "$f" ]; then
            why="out of date ($f is newer): search the build log above for plugins/$id"
        elif ! got="$(info_id "./$exe")"; then
            why="$exe --info gives no valid JSON"
        elif [ "$got" != "$id" ]; then
            why="$exe --info says its id is '$got'"
        fi
    fi
    if [ -z "$why" ]; then
        echo "ok      $id"
    else
        echo "FAILED  $id - $why"
        failed=1
    fi
done
[ "$n" -gt 0 ] || { echo "no plugin sources found"; exit 2; }
[ "$failed" = 0 ] && echo "all $n decoder plugins built"
exit $failed
