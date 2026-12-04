#!/bin/sh
# Builds and runs the M17 coding unit tests (tests/unit.cpp) against this
# plugins tree; needs the plugins built once (make -C kraken_doa_v2/plugins)
# for lib/build/libkrakendig.a. Output binary: tests/build/unit
set -e
T=$(cd "$(dirname "$0")" && pwd)
P=$(cd "$T/../.." && pwd)
mkdir -p "$T/build"
g++ -std=c++20 -O2 -Wall -Wextra -I"$P/m17" -I"$P/lib" -I"$P/sdk" -o "$T/build/unit" "$T/unit.cpp" "$P/m17/m17_coding.cpp" \
    "$P/lib/build/libkrakendig.a" -lm -ldl
"$T/build/unit"
