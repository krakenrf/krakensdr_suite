#!/usr/bin/env bash
# tests/crossbuild/linux.sh arm64|arch WORK_DIR [JOBS] - the build on another Linux.
#   arm64   as on a Raspberry Pi: Debian stable's compiler and libraries. For
#           the CPU KT_CPU names (cortex-a72: a Pi 4, and what the SD card image uses)
#   arch    Arch Linux: the newest compiler and libraries there are
# Runs the project's own Makefiles on a clean copy of this checkout, in the
# folders setup.sh made. WORK_DIR/tree gets the programs.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
. "$HERE/env.sh"
KIND=$1 WORK=$2 JOBS=${3:-$(nproc)}
[ -f "$TC/ready" ] || die "the cross-build tools are not installed: tests/crossbuild/setup.sh"
mkdir -p "$WORK" "$TC/ccache-$KIND"
case $KIND in
    arm64) F=debian SHIM="$HERE/arm64/bin"
           PC=/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig ;;
    arch)  F=arch SHIM="$HERE/arch/bin" PC=/usr/lib/pkgconfig:/usr/share/pkgconfig ;;
    *) die "arm64 or arch" ;;
esac
in_folder $F mkdir -p /shim /b /root/.ccache
copy_tree "$WORK/tree"
[ $KIND = arm64 ] && echo "${KT_CPU:-cortex-a72}" > "$WORK/tree/.kraken_cpu"
ARCH_OPTS=(--ro-bind "$SHIM" /shim --bind "$WORK/tree" /b --bind "$TC/ccache-$KIND" /root/.ccache
    --setenv PATH /shim:/usr/bin --setenv PKG_CONFIG_LIBDIR "$PC" --setenv CCACHE_BASEDIR /b
    --setenv CCACHE_COMPILERCHECK content --chdir /b)
in_folder $F bash -euo pipefail -c '
cmake -S librtlsdr -B librtlsdr/build -DCMAKE_BUILD_TYPE=Release -DDETACH_KERNEL_DRIVER=ON >/dev/null
make -C librtlsdr/build -j'"$JOBS"'
make -C heimdall_v2 -j'"$JOBS"'
make -C kraken_doa_v2 -j'"$JOBS"'
make -C kraken_doa_v2/plugins -j'"$JOBS"'     # (the build above only warns for a plugin that fails: this one stops)
'
