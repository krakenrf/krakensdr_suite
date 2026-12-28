#!/usr/bin/env bash
#
# install.sh - Install dependencies and build both KrakenSDR v2 applications.
#
#   * Heimdall server   (heimdall_v2/heimdall)      - coherent multi-RTL-SDR receiver
#   * KrakenSDR DoA      (kraken_doa_v2/kraken_doa)  - FFT viewer / MUSIC DoA client
#
# IMPORTANT: KrakenSDR needs the krakenrf-specific librtlsdr fork
# (https://github.com/krakenrf/librtlsdr), NOT the stock distro librtlsdr.
# This script builds that fork from source; heimdall links it STATICALLY, so
# the distro rtl-sdr / librtlsdr0 packages - and everything that depends on
# them (gqrx, gr-osmosdr, rtl_433, ...) - can stay installed alongside it.
# The fork is also installed to /usr/local (library, headers, and rtl_* tools
# linked statically against it) for other software that wants it.
#
# Also installs gpsd (the DoA client reads it via JSON on port 2947) and
# makes the DoA client's HTTPS certificate (scripts/make-cert.sh: this
# receiver's CA, kraken_doa_v2/krakensdr-ca.crt, and the server certificate it
# signs, server.crt + server.key), or keeps the one already there.
#
# Usage:
#   ./install.sh                # install deps + librtlsdr fork + build both apps
#   JOBS=2 ./install.sh         # override parallel build jobs (default: cores - 1, capped by RAM; 1-3 on a Pi)
#   CLEAN=1 ./install.sh        # force a clean rebuild of the apps
#   SKIP_DEPS=1 ./install.sh    # skip apt install (still builds librtlsdr + apps)
#   SKIP_RTLSDR=1 ./install.sh  # skip the librtlsdr fork build/install (heimdall's
#                               # make still builds the static library if missing)
#   WHISPER=1 ./install.sh      # also set up Voice to Text (local speech-to-text:
#                               # whisper.cpp + a 142 MB model, ~10 min more)
#   WHISPER=1 WHISPER_GPU=off ./install.sh   # ... on the CPU even on Apple
#                               # Silicon (auto = its GPU there; on / off force it)
#
# macOS: the same script, with Homebrew in place of apt (no sudo). The steps
# that are Linux-only are skipped there: no udev rules or DVB driver to keep
# off the dongles, no rtprio / memlock limits (heimdall gets SCHED_RR without
# one and locks its memory on Linux only), and the librtlsdr fork is built but
# not installed into Homebrew's /usr/local (heimdall links it statically; its
# rtl_* tools stay in librtlsdr/build/src).
#
# -E (errtrace): without it bash does not run the ERR trap inside functions or
# subshells - and nearly every step lives in one (install_librtlsdr,
# build_app, ...), so a failure there aborted with no message at all.
set -Eeuo pipefail

# On any failure, say exactly where we died - with `set -e` a mid-script abort
# otherwise looks like steps were silently skipped.
trap 'echo -e "\n\033[31m\033[1minstall.sh ABORTED\033[0m at line $LINENO: $BASH_COMMAND" >&2' ERR

# Resolve the directory this script lives in so it works from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HEIMDALL_DIR="$SCRIPT_DIR/heimdall_v2"
KRAKEN_DIR="$SCRIPT_DIR/kraken_doa_v2"
LIBRTLSDR_DIR="$SCRIPT_DIR/librtlsdr"
LIBRTLSDR_REPO="https://github.com/krakenrf/librtlsdr"
MACOS=0
[[ "$(uname -s)" == Darwin ]] && MACOS=1

# Build parallelism: one job per CPU core but one (the machine stays usable),
# capped by RAM - each g++ job on the Eigen-heavy files needs ~1 GB+ at -O3: a
# 2 GB Pi 4 OOM-kills cc1plus even at -j3, an 8 GB Pi 5 handles -j3 fine (-j4
# crashes: all cores busy). So a Pi gets 1-3, a 16-core PC with 32 GB 15.
# scripts/autobuild.sh has the same rule.
if [[ -z "${JOBS:-}" ]]; then
    if [[ "$MACOS" == "1" ]]; then
        MEM_MB=$(( $(sysctl -n hw.memsize 2>/dev/null || echo 0) / 1048576 ))
        CORES="$(sysctl -n hw.ncpu 2>/dev/null || echo 1)"
    else
        MEM_MB="$(awk '/MemTotal/ {print int($2/1024)}' /proc/meminfo 2>/dev/null || echo 0)"
        CORES="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)"
    fi
    [[ "$CORES" =~ ^[0-9]+$ ]] || CORES=1
    if   (( MEM_MB >= 7000 )); then RAM_JOBS=$(( MEM_MB / 2000 ))
    elif (( MEM_MB >= 3500 )); then RAM_JOBS=2
    else                            RAM_JOBS=1
    fi
    JOBS=$(( CORES - 1 ))
    if (( JOBS > RAM_JOBS )); then JOBS=$RAM_JOBS; fi
    if (( JOBS < 1 )); then JOBS=1; fi
fi

# --- pretty output ----------------------------------------------------------
if [[ -t 1 ]]; then
    BOLD=$'\033[1m'; GRN=$'\033[32m'; YEL=$'\033[33m'; RED=$'\033[31m'; CYN=$'\033[36m'; RST=$'\033[0m'
else
    BOLD=""; GRN=""; YEL=""; RED=""; CYN=""; RST=""
fi
say()  { echo "${CYN}${BOLD}==>${RST} ${BOLD}$*${RST}"; }
ok()   { echo "${GRN}   ✓ $*${RST}"; }
warn() { echo "${YEL}   ! $*${RST}"; }
die()  { echo "${RED}${BOLD}Error:${RST} $*" >&2; exit 1; }

# --- sanity checks ----------------------------------------------------------
[[ -d "$HEIMDALL_DIR" ]] || die "heimdall_v2/ not found next to this script ($HEIMDALL_DIR)"
[[ -d "$KRAKEN_DIR"   ]] || die "kraken_doa_v2/ not found next to this script ($KRAKEN_DIR)"

# --- 1. system dependencies -------------------------------------------------
# NOTE: librtlsdr-dev and rtl-sdr are not needed - we build the krakenrf fork
# from source below instead (installed distro copies are left alone). Notes on
# the rest:
#   libusb-1.0-0-dev - required to build librtlsdr (libusb 1.0 only)
#   libopus-dev  - kraken links -lopus (missing from its `make deps`, added here)
#   libjpeg-dev  - the decoder plugins link -ljpeg (libjpeg-turbo) to compress
#                  video frames (plugin-only, IJG/BSD-3-Clause/zlib; the main app
#                  never links it - without it the plugins fall back to raw pixels)
#   zlib1g-dev   - kraken links -lz (heimdall needs neither zlib nor OpenSSL)
#   libsqlite3-dev - kraken links -lsqlite3
#   tmux         - used by run.sh for the split-screen dashboards
#   python3-numpy python3-scipy - Debug Playback's test-transmission
#                  generators (kraken_doa runs the python3 first on its PATH:
#                  a conda / venv one needs its own - the page says which)
#   (no libfftw3-dev: both apps use the vendored pffft - external/pffft; no
#    libliquid-dev: kraken_doa's make fetches liquid-dsp at a pinned commit and
#    builds it as a static library without FFTW / libfec - liquid.mk)
PACKAGES=(
    build-essential cmake git pkg-config     # toolchain (both apps + librtlsdr)
    libusb-1.0-0-dev                         # USB backend for librtlsdr fork
    libeigen3-dev                            # eigenvalue decomposition (both)
    libssl-dev                               # OpenSSL: HTTPS / WSS on 8080 (kraken)
    libopus-dev                              # Opus audio codec (kraken)
    libjpeg-dev                              # JPEG compression of decoder video frames (plugins only; libjpeg-turbo, IJG/BSD-3-Clause/zlib)
    zlib1g-dev                               # zlib -lz (kraken)
    libsqlite3-dev                           # settings store (kraken)
    tmux                                     # split-screen dashboards (run.sh)
    gpsd gpsd-tools                          # GPS daemon (kraken talks JSON to port 2947; tools = cgps/gpsmon for debugging)
    openssl                                  # the web UI's HTTPS certificate (scripts/make-cert.sh)
    bubblewrap socat                         # AI assistant: sandboxes (its shell commands, plugins it changed)
    python3 python3-numpy python3-scipy      # Debug Playback: generating the test transmissions
)

# Codec 2 (LGPL-2.1): M17's voice codec. The m17 decoder plugin loads the
# runtime library when it starts (dlopen; KRAKEN_CODEC2_LIB overrides) -
# nothing compiles against it, so no libcodec2-dev. The package name carries
# the library version: libcodec2-1.2 (Debian trixie, Ubuntu 24.04), -1.0
# (bookworm, Ubuntu 22.04 universe), -0.9 (bullseye). The first one apt has
# is installed; with none, M17 decodes without voice - one line, no abort.
# Keep the list in step with the names the loader tries
# (kraken_doa_v2/plugins/lib/dig_vocoder.cpp, Codec2Lib)
CODEC2_PACKAGES=(libcodec2-1.2 libcodec2-1.1 libcodec2-1.0 libcodec2-0.9)
codec2_apt_package() {   # prints the first of CODEC2_PACKAGES that apt can install
    local p out
    command -v apt-cache >/dev/null 2>&1 || return 1
    for p in "${CODEC2_PACKAGES[@]}"; do
        # no pipe into grep -q: with pipefail an early grep exit fails the test
        out="$(LC_ALL=C apt-cache policy "$p" 2>/dev/null)" || continue
        if grep -q '^ *Candidate: [^( ]' <<<"$out"; then echo "$p"; return 0; fi
    done
    return 1
}
install_codec2() {
    local p
    if [[ "$MACOS" == "1" ]]; then
        brew list --formula codec2 >/dev/null 2>&1 && { ok "Codec 2 (M17 voice) already installed"; return 0; }
        if brew install codec2; then ok "Codec 2 installed (M17 voice)"; return 0; fi
    elif p="$(codec2_apt_package)"; then
        if sudo apt-get install -y "$p"; then ok "Codec 2 installed: $p (M17 voice)"; return 0; fi
    fi
    warn "Codec 2 (libcodec2) not installed: M17 decodes without voice (README: Digital voice codecs)"
}

# macOS (Homebrew): the same, by Homebrew's names. Not included: gpsd (not
# needed unless a GPS is attached - `brew install gpsd`) and the AI
# assistant's sandboxes (macOS has its own: sandbox-exec). openssl@3 also
# gives scripts/make-cert.sh an OpenSSL CLI (macOS's own openssl is LibreSSL)
BREW_PACKAGES=(cmake pkg-config libusb eigen openssl@3 opus jpeg-turbo tmux)

if [[ "${SKIP_DEPS:-0}" == "1" ]]; then
    say "Skipping dependency install (SKIP_DEPS=1)"
elif [[ "$MACOS" == "1" ]]; then
    xcode-select -p >/dev/null 2>&1 ||
        die "The Xcode command line tools (the compiler) are missing - run: xcode-select --install, then this again"
    command -v brew >/dev/null 2>&1 ||
        die "Homebrew is needed for the dependencies - install it from https://brew.sh, then run this again"
    say "Installing dependencies (Homebrew)"
    # only what's missing: `brew install` of an installed formula may upgrade it
    missing=()
    for p in "${BREW_PACKAGES[@]}"; do brew list --formula "$p" >/dev/null 2>&1 || missing+=("$p"); done
    if (( ${#missing[@]} )); then
        brew install "${missing[@]}"
    fi
    ok "Dependencies installed"
    install_codec2
elif command -v apt-get >/dev/null 2>&1; then
    say "Installing system dependencies (apt)"
    sudo apt-get update
    sudo apt-get install -y "${PACKAGES[@]}"
    ok "Dependencies installed"
    install_codec2
else
    warn "apt-get not found - this system is not Debian/Ubuntu."
    warn "Install the equivalents of these packages manually, then re-run with SKIP_DEPS=1:"
    warn "  ${PACKAGES[*]}"
    warn "  (optional, M17 voice: the Codec 2 runtime library, libcodec2)"
    die "Cannot auto-install dependencies on a non-apt system."
fi

# --- 2. KrakenSDR librtlsdr fork --------------------------------------------
install_librtlsdr() {
    say "Installing KrakenSDR librtlsdr fork"

    # Distro RTL-SDR packages are left installed. They used to be purged
    # (taking gqrx, gr-osmosdr, etc. with them) because their stock
    # librtlsdr.so.0 is found before /usr/local/lib by the loader and would
    # shadow the fork. heimdall now links the fork statically and the rtl_*
    # tools below are linked statically too, so nothing of ours can pick up
    # the stock library.

    # Fetch (or update) the fork. librtlsdr/ is NOT tracked by this repo
    # (gitignored) - this script provides it. Three possible states:
    #   1. proper git clone            -> pull and build
    #   2. source tree without .git    -> build it as-is (e.g. unpacked from a
    #      tarball; `git clone` into a non-empty dir would abort the script)
    #   3. missing or empty dir        -> fresh clone
    if [[ -d "$LIBRTLSDR_DIR/.git" ]]; then
        ok "Reusing existing clone: ${LIBRTLSDR_DIR#$SCRIPT_DIR/}"
        git -C "$LIBRTLSDR_DIR" pull --ff-only || warn "git pull failed; building the current checkout"
    elif [[ -f "$LIBRTLSDR_DIR/CMakeLists.txt" ]]; then
        ok "Using existing librtlsdr source tree (no .git; building as-is)"
    else
        rm -rf "$LIBRTLSDR_DIR"   # drop the empty placeholder dir a repo checkout leaves
        git clone "$LIBRTLSDR_REPO" "$LIBRTLSDR_DIR"
    fi

    # macOS: built only - heimdall links build/src/librtlsdr.a statically, and
    # installing into /usr/local (Homebrew's prefix there) would collide with
    # Homebrew's own librtlsdr; no udev, no ldconfig, no DVB driver on a Mac
    if [[ "$MACOS" == "1" ]]; then
        rm -rf "$LIBRTLSDR_DIR/build"
        cmake -S "$LIBRTLSDR_DIR" -B "$LIBRTLSDR_DIR/build" -DCMAKE_BUILD_TYPE=Release \
            -DLINK_RTLTOOLS_AGAINST_STATIC_LIB=ON
        make -C "$LIBRTLSDR_DIR/build" -j"$JOBS"
        ok "librtlsdr fork built (rtl_test & co. in ${LIBRTLSDR_DIR#$SCRIPT_DIR/}/build/src)"
        return
    fi

    # Build and install to /usr/local, with udev rules for non-root USB access.
    # build/src/librtlsdr.a is what heimdall links (see heimdall_v2/Makefile).
    rm -rf "$LIBRTLSDR_DIR/build"
    mkdir -p "$LIBRTLSDR_DIR/build"
    pushd "$LIBRTLSDR_DIR/build" >/dev/null
    cmake ../ -DCMAKE_BUILD_TYPE=Release -DINSTALL_UDEV_RULES=ON \
        -DLINK_RTLTOOLS_AGAINST_STATIC_LIB=ON
    make -j"$JOBS"
    sudo make install
    sudo ldconfig
    popd >/dev/null

    # Blacklist the DVB-T kernel driver so it does not grab the dongles.
    local bl=/etc/modprobe.d/blacklist-dvb_usb_rtl28xxu.conf
    if ! grep -qs 'dvb_usb_rtl28xxu' "$bl" 2>/dev/null; then
        echo 'blacklist dvb_usb_rtl28xxu' | sudo tee "$bl" >/dev/null
        ok "Blacklisted dvb_usb_rtl28xxu (unload now with: sudo modprobe -r dvb_usb_rtl28xxu)"
    fi
    ok "librtlsdr fork installed to /usr/local (ldconfig refreshed)"
}

# Realtime scheduling for the sample pipeline: heimdall raises its USB reader
# and sample-drain threads to SCHED_RR 30 (best-effort) for USB keep-up under
# load. Without an rtprio limit it silently runs at normal priority instead.
# Only these two thread classes are meant to be realtime - do NOT run the whole
# process under chrt: the conversion worker is deliberately normal priority
# (its malloc/mutex use would priority-invert against the web/correlation threads).
# Memory locking, for the same threads: heimdall locks its memory in RAM
# (mlockall, best-effort) so the pages they use can't be swapped out under
# them - only with an unlimited memlock limit; without one it logs once and
# runs as before. (The limit covers every process of this user: on a dedicated
# receiver that's fine.)
# Each line is added on its own, so an install from before the memlock line
# still gets it.
add_user_limit() {   # <limits.conf> <user> <item> <value> [regex of values that are enough]
    local conf="$1" user="$2" item="$3" value="$4" enough="${5:-.*}" user_re existing
    user_re=$(printf '%s' "$user" | sed 's/[][\.*^$()+?{}|]/\\&/g')   # the name is not a regex
    # (|| true: no match is the normal case, and set -e + pipefail would abort)
    existing=$(grep -Es "^[[:space:]]*${user_re}[[:space:]].*[[:space:]]${item}([[:space:]]|$)" "$conf" 2>/dev/null \
        | tail -n 1 || true)
    if [[ -z "$existing" ]]; then
        echo "${user} - ${item} ${value}" | sudo tee -a "$conf" >/dev/null
        ok "Granted ${item} ${value} to '${user}' in limits.conf (takes effect on next login)"
    elif [[ "$existing" =~ ^[[:space:]]*[^[:space:]]+[[:space:]]+(-|hard)[[:space:]]+${item}[[:space:]]+(${enough})[[:space:]]*(#.*)?$ ]]; then
        ok "${item} limit for '${user}' already present in limits.conf: ${existing}"
    else
        # an existing line is the user's own choice: left as it is
        warn "limits.conf already has '${existing}' - not changed, but heimdall needs"
        echo "     '${user} - ${item} ${value}' (edit that line to enable it)"
    fi
}
install_realtime_limits() {
    local user="${SUDO_USER:-$USER}"
    local conf=/etc/security/limits.conf
    add_user_limit "$conf" "$user" rtprio 30
    add_user_limit "$conf" "$user" memlock unlimited 'unlimited|infinity|-1'
}

# KrakenSDR Wideband variant: heimdall --wideband programs the downconverter LO
# (a moRFeus box, USB HID 10c4:eac9) via /dev/hidraw*. Grant non-root access.
install_morfeus_udev_rule() {
    local rule=/etc/udev/rules.d/99-morfeus.rules
    if [[ ! -f "$rule" ]]; then
        echo 'SUBSYSTEM=="hidraw", ATTRS{idVendor}=="10c4", ATTRS{idProduct}=="eac9", MODE="0666"' \
            | sudo tee "$rule" >/dev/null
        sudo udevadm control --reload-rules 2>/dev/null || true
        sudo udevadm trigger 2>/dev/null || true
        ok "Installed moRFeus udev rule (for KrakenSDR Wideband --wideband mode)"
    fi
}

if [[ "${SKIP_RTLSDR:-0}" == "1" ]]; then
    say "Skipping librtlsdr fork build (SKIP_RTLSDR=1)"
else
    install_librtlsdr
fi
# (Linux only: macOS has no udev, heimdall gets SCHED_RR there without a limit
# and doesn't lock its memory)
if [[ "$MACOS" != "1" ]]; then
    install_morfeus_udev_rule
    install_realtime_limits
fi

# --- 3. build both applications ---------------------------------------------
# (build AFTER librtlsdr so heimdall links the freshly built fork's static library)
build_app() {
    local name="$1" dir="$2" binary="$3"
    say "Building ${name}"
    pushd "$dir" >/dev/null
    if [[ "${CLEAN:-0}" == "1" ]]; then
        warn "CLEAN=1 - running 'make clean' first"
        make clean >/dev/null 2>&1 || true
    fi
    # `make` auto-clones/builds the app's local uWebSockets on first run.
    make -j"$JOBS"
    popd >/dev/null
    [[ -x "$dir/$binary" ]] || die "${name} build finished but '$binary' is missing"
    ok "${name} built -> ${dir#$SCRIPT_DIR/}/$binary"
}

build_app "Heimdall server" "$HEIMDALL_DIR" "heimdall"
build_app "KrakenSDR DoA client" "$KRAKEN_DIR" "kraken_doa"

# --- 3b. Voice to Text (optional) ---------------------------------------------
# The local speech-to-text helper (whisper.cpp, ~10 min to build on a Pi 5)
# and the default model (142 MB): only with WHISPER=1, or later with
# `cd kraken_doa_v2 && make whisper`. Once set up, kraken_doa's make keeps it
# up to date.
if [[ "${WHISPER:-0}" == "1" ]]; then
    say "Setting up Voice to Text (whisper.cpp + the base.en model)"
    JOBS="$JOBS" "$KRAKEN_DIR/transcribe/setup.sh"
    ok "Voice to Text ready -> kraken_doa_v2/transcribe/"
fi

# --- 4. HTTPS certificate for the DoA client web UI --------------------------
# kraken_doa serves HTTPS/WSS on port 8080 and loads server.crt/server.key from
# its working directory (SSL_CERT_FILE/SSL_KEY_FILE in include/config.hpp).
# scripts/make-cert.sh (kraken_doa_v2/docs/dev/https-certificate.md) keeps
# this receiver's CA (krakensdr-ca.crt: what devices install, once) and
# re-issues the server certificate it signs when the names / addresses
# changed or it gets old. Same messages as run.sh's cert_check.
install_kraken_certs() {
    local mc="$SCRIPT_DIR/scripts/make-cert.sh" out state reason
    if ! out="$("$mc" "$KRAKEN_DIR" 2>&1)"; then
        warn "could not make the web UI certificate (${out##*$'\n'}) - kraken_doa tries itself when it starts"
        return 0
    fi
    state="${out##*$'\n'}"
    reason="$(printf '%s\n' "$out" | sed -n 's/^reason: //p' | tail -n 1)"
    # as run.sh's cert_check: names outside this receiver's CA, left out of
    # the certificate (fine rule 18); a key or certificate kept aside (12, 15)
    local nc moved
    nc="$(printf '%s\n' "$out" | sed -n 's/^not-covered: *//p' | tail -n 1)"
    [[ -z "$nc" ]] || warn "Web UI certificate: ${nc} not in it (outside this receiver's CA) - a new certificate authority takes them in (KrakenSDR DOA page: Setup Settings -> Certificate -> New certificate authority, or scripts/make-cert.sh kraken_doa_v2 --new-ca), then every device installs it."
    moved="$(printf '%s\n' "$out" | sed -n -e 's/^moved: //p' -e 's/^saved: //p' | tr '\n' ' ')"
    [[ -z "$moved" ]] || warn "Web UI certificate: kept aside in kraken_doa_v2: ${moved% }"
    case "$state" in
    issued)
        ok "Web UI certificate re-issued (${reason}) - devices that installed this receiver's certificate need nothing new." ;;
    ca-created)
        if [[ "$reason" == "first certificate" ]]; then
            warn "Web UI: install this receiver's certificate once on every device that opens the page (KrakenSDR DOA page: Setup Settings -> Certificate)."
        else
            warn "Web UI: NEW certificate for this receiver (${reason}) - every device must install the new certificate and remove the old one (KrakenSDR DOA page: Setup Settings -> Certificate)."
        fi ;;
    not-managed)
        ok "Web UI certificate: kraken_doa_v2/server.crt is your own - left as it is." ;;
    esac
    # fine rule 26: the CA's SHA-256 where only the owner sees it
    local fp
    fp="$(printf '%s\n' "$out" | sed -n 's/^ca-sha256: //p' | tail -n 1)"
    [[ -z "$fp" ]] || ok "Web UI certificate authority SHA-256: ${fp} - compare it with what each device shows before trusting it."
}
install_kraken_certs

# --- 5. git secret guards ----------------------------------------------------
# Auto-sanitize station secrets (KrakenPro key, lat/lon) so they can never be
# committed/pushed: a clean filter (.gitattributes -> scripts/git-secrets-clean)
# zeroes the sensitive fields in what git stores while the working file keeps
# its real values, and .githooks/pre-push blocks any push whose outgoing
# commits still contain them. Filters/hooks are per-clone config (git does not
# version them), which is why this runs here.
setup_git_guards() {
    [[ -d "$SCRIPT_DIR/.git" ]] || return 0
    git -C "$SCRIPT_DIR" config filter.kraken-secrets.clean 'scripts/git-secrets-clean'
    git -C "$SCRIPT_DIR" config filter.kraken-secrets.required true
    git -C "$SCRIPT_DIR" config core.hooksPath .githooks
    ok "Git guards: secrets clean-filter + pre-push scan configured"
}
setup_git_guards

# --- done -------------------------------------------------------------------
echo
say "${GRN}Install complete.${RST}"
echo "   Start everything with:  ${BOLD}${SCRIPT_DIR}/run.sh${RST}"
echo
if [[ "$MACOS" == "1" ]]; then
    echo "   Check the dongles with:  ${LIBRTLSDR_DIR#$SCRIPT_DIR/}/build/src/rtl_test -t"
else
    warn "RTL-SDR USB permissions: the udev rules were installed, but if Heimdall still"
    echo "     reports no devices, add yourself to plugdev and re-plug / re-login:"
    echo "       sudo usermod -aG plugdev \"\$USER\""
    warn "The realtime scheduling (rtprio) and memory locking (memlock) limits in"
    echo "     limits.conf only apply to NEW logins - log out and back in (or reboot)"
    echo "     before the first run."
    echo "     Verify with:  rtl_test -t   (rtl_test ships with the fork's rtl-tools)"
fi
if [[ ! -x "$KRAKEN_DIR/transcribe/build/kraken_whisper" ]]; then
    echo "   Optional - Voice to Text (speech on the VFOs written down, locally):"
    echo "       cd kraken_doa_v2 && make whisper"
fi
