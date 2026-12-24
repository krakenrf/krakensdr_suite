#!/usr/bin/env bash
# tests/crossbuild/windows.sh WORK_DIR [JOBS] - the Windows build on Linux.
#
# Runs the project's own windows/build.sh, unchanged, on a clean copy of this
# checkout, in the Arch folder setup.sh made: mingw-w64 GCC of MSYS2's
# release, MSYS2's own libraries. WORK_DIR/tree gets the .exe files.
# What stands in for MSYS2: the wrappers in windows/bin (first in PATH).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
. "$HERE/env.sh"
WORK=$1 JOBS=${2:-$(nproc)}
[ -f "$TC/ready" ] || die "the cross-build tools are not installed: tests/crossbuild/setup.sh"
mkdir -p "$WORK" "$TC/ccache-windows"
in_arch mkdir -p /ucrt64 /shim /b /root/.ccache
copy_tree "$WORK/tree"
ARCH_OPTS=(--ro-bind "$TC/ucrt64" /ucrt64 --ro-bind "$HERE/windows/bin" /shim --bind "$WORK/tree" /b
    --bind "$TC/ccache-windows" /root/.ccache --setenv PATH /shim:/usr/bin --setenv MSYSTEM UCRT64
    --setenv PKG_CONFIG_LIBDIR /ucrt64/lib/pkgconfig:/ucrt64/share/pkgconfig --setenv PKG_CONFIG_SYSROOT_DIR ""
    --setenv CCACHE_BASEDIR /b --setenv CCACHE_COMPILERCHECK content --setenv JOBS "$JOBS" --setenv SKIP_DEPS 1 --chdir /b)
in_arch git config --global --add safe.directory '*' 2>/dev/null || true
in_arch bash windows/build.sh
