#!/usr/bin/env bash
# the test prints its own PASS / FAIL lines
cd "$KT_ROOT/kraken_doa_v2" || exit 1
g++ -std=c++20 -O3 -march=native -pthread -Iinclude tools/sigclass_rules_test.cpp src/sigclass/tracker.cpp -o "$KT_OUT/kt_rules" ||
    { echo "FAIL build: does not compile"; exit 1; }
exec "$KT_OUT/kt_rules" 20000
