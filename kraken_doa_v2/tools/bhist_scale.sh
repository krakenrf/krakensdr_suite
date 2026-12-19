#!/bin/bash
# The bearing history's IDs at scale (tools/bhist_scale.cpp) in one command, on the receiver's own build - a Pi too:
#   tools/bhist_scale.sh [cost | day [days] [live_mb] [arch_mb]]      (default: cost, then a day)
# Run from kraken_doa_v2 (or anywhere: it changes there). Builds the receiver's objects first (make, -j3), then the
# harness into obj/bhist_scale/ and runs it there, niced; its store is made in obj/bhist_scale/bhist_scale_run and
# deleted by the next run. Linux only (the written bytes come from /proc/self/io). A day takes ~15 min on a desktop.
set -e
cd "$(dirname "$0")/.."
nice -n 10 make -j3 kraken_doa > /dev/null
var() { make -s "print-$1" 2>/dev/null | sed -n "s/^$1 = //p"; }
CXXFLAGS=$(var CXXFLAGS)
INCLUDES=$(var INCLUDES)
LIQUID_A=$(var LIQUID_A)
LDFLAGS=$(var LDFLAGS)
LIBS=$(var LIBS)
OBJS=""
for o in $(var OBJS); do
  case "$o" in obj/main.o|obj/bearing_history.o|obj/bearing_ids.o) ;; *) OBJS="$OBJS $o";; esac
done
B=obj/bhist_scale
mkdir -p $B
LOBES=1
grep -q LOBE_BINS include/bearing_ids.hpp || LOBES=0   # (a tree before the lobe per ID: the same harness, no lobes)
# main.cpp without its main (the harness has its own)
if [ ! -f $B/main_nomain.o ] || [ src/main.cpp -nt $B/main_nomain.o ] || [ obj/main.o -nt $B/main_nomain.o ]; then
  nice -n 10 g++ $CXXFLAGS $INCLUDES -Dmain=kd_real_main_unused -c src/main.cpp -o $B/main_nomain.o
fi
if [ ! -x $B/bhist_scale ] || [ -n "$(find src/bearing_history.cpp src/bearing_ids.cpp include tools/bhist_scale.cpp -newer $B/bhist_scale 2>/dev/null | head -1)" ]; then
  nice -n 10 g++ $CXXFLAGS -O2 $INCLUDES -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter \
    -DBH_SRC="\"$PWD/src/bearing_history.cpp\"" -DBIDS_SRC="\"$PWD/src/bearing_ids.cpp\"" -DBH_LOBES=$LOBES \
    -o $B/bhist_scale tools/bhist_scale.cpp $OBJS $B/main_nomain.o $LIQUID_A uWebSockets/uSockets/*.o $LDFLAGS $LIBS
fi
cd $B
if [ $# -eq 0 ]; then
  nice -n 10 ./bhist_scale cost
  nice -n 10 ./bhist_scale day 1
else
  nice -n 10 ./bhist_scale "$@"
fi
