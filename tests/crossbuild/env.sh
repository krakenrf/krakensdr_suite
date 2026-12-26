# Shared by the cross-build scripts (sourced).
TC=${KRAKEN_TOOLCHAINS:-$HOME/.cache/kraken_toolchains}
say() { echo "==> $*"; }
die() { echo "Error: $*" >&2; exit 1; }

# in_arch CMD...: runs CMD in the Arch folder as its root (this user outside).
# It sees nothing else of this PC but what ARCH_OPTS (bubblewrap options) binds.
# in_debian: the same in the Debian folder.
ARCH_OPTS=()
in_arch() { in_folder arch "$@"; }
in_debian() { in_folder debian "$@"; }
in_folder() {
    local folder=$TC/$1; shift
    bwrap --bind "$folder" / --dev /dev --proc /proc --tmpfs /tmp --tmpfs /run \
        --ro-bind /etc/resolv.conf /etc/resolv.conf --unshare-user --uid 0 --gid 0 --unshare-pid --die-with-parent \
        --clearenv --setenv PATH /usr/bin --setenv HOME /root --setenv LANG C.UTF-8 --setenv XDG_RUNTIME_DIR /run \
        --setenv WINEDEBUG -all "${ARCH_OPTS[@]}" "$@"
}

# copy_tree DEST: this checkout as it is (committed or not, without anything
# git ignores) plus the fetched sources, so a test build never touches the
# checkout's own objects. CROSSBUILD_REV=<commit>: that commit instead
copy_tree() {
    local dest=$1
    rm -rf "$dest"; mkdir -p "$dest"
    if [ -n "${CROSSBUILD_REV:-}" ]; then git -C "$ROOT" archive "$CROSSBUILD_REV" | tar x -C "$dest"
    else (cd "$ROOT" && git ls-files -co --exclude-standard -z | while IFS= read -r -d '' f; do [ -e "$f" ] && printf '%s\0' "$f"; done |
        tar c --null -T - ) | tar x -C "$dest"
    fi
    cp -a "$TC/src/librtlsdr" "$dest/librtlsdr"
    cp -a "$TC/src/uWebSockets" "$dest/heimdall_v2/uWebSockets"
    cp -a "$TC/src/uWebSockets" "$dest/kraken_doa_v2/uWebSockets"
    cp -a "$TC/src/liquid-dsp" "$dest/kraken_doa_v2/liquid-dsp"
    cp -a "$TC/src/libdatachannel" "$dest/kraken_doa_v2/libdatachannel"
    rm -rf "$dest/librtlsdr/build" "$dest"/kraken_doa_v2/liquid-dsp/build-kraken*
}
