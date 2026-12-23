# SPDX-License-Identifier: MIT
# krakensdr.txt on the boot partition (sourced by the krakensdr-* scripts).
# The file is only ever read as text, never run.
KRAKEN_CONF="${KRAKEN_CONF:-/boot/firmware/krakensdr.txt}"

# conf NAME: its value (the last one given); Windows line ends, a byte-order
# mark and spaces around it removed. Nothing when it isn't there.
conf() {
    [[ -r "$KRAKEN_CONF" ]] || return 0
    LC_ALL=C awk -v k="$1" '
        NR == 1 { sub(/^\357\273\277/, "") }
        { sub(/\r$/, ""); i = index($0, "="); if (!i) next
          n = substr($0, 1, i - 1); gsub(/^[ \t]+|[ \t]+$/, "", n)
          if (n == k) { v = substr($0, i + 1); gsub(/^[ \t]+|[ \t]+$/, "", v) } }
        END { if (v != "") print v }' "$KRAKEN_CONF"
}
