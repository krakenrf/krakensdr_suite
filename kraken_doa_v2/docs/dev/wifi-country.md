# WiFi country of a Raspberry Pi

Added 2026-12-23 at the user's request: "add a setting in the KrakenSDR
settings that can change that for Raspberry PI's" (the SD card image starts
with `US`). Files: `src/wifi_country.cpp`, `include/wifi_country.hpp`, the
page's `setDlgWifi` (Setup Settings -> System), `scripts/krakensdr-wifi-country`,
`install-pi-service.sh`.

## What it does

- Setup Settings -> System shows a **WiFi country** card: the country set, a
  list, **Set**. Only on a Raspberry Pi with `raspi-config`; elsewhere the
  receiver sends nothing and there is no card.
- It takes effect at once and stays. The operating system holds it, not
  `doa_settings.json`: Reset settings doesn't touch it.
- The list: ISO 3166 (`iso3166.tab`, what raspi-config accepts), of those only
  the countries the kernel has WiFi rules for (`regulatory.db`) - as
  raspi-config's own menu. Some are missing there (Fiji). The browser names them.
- The choice goes out on Set, not on every change: arrow keys on a closed list
  change it at each step.

## Protocol

- Page -> receiver: `WIFI_COUNTRY:<CC>`. Only from a page's own socket, as
  `POWER:`; not persisted, not echoed, refused for the AI assistant. Allowed
  during a playback (nothing to do with signals).
- Receiver -> pages: `{"wifi_country":{"country":"NZ" | "", "codes":"ADAE...",
  "allowed":bool, "busy":"" | <CC>[, "error":...]}}` on connecting and on every
  change. Only the page that asked shows the error or "Saved".
- `country` is raspi-config's `get_wifi_country`, read at the start and after a
  change: one made on the Pi's console shows after a restart of the software.

## Privileges

Setting it needs root. The receiver looks once at its start (`sudo -n -l`) for:

1. `/usr/local/sbin/krakensdr-wifi-country`: root's own copy of the script, with
   a rule in `/etc/sudoers.d/krakensdr-wifi-country` for it alone.
   `install-pi-service.sh` installs both, `--wifi-only` only them (a Pi
   installed before 2026-12-23), `--wifi-only --uninstall` removes them. The
   image has them; its build fails without.
2. `raspi-config nonint do_wifi_country`: a user with sudo rights for everything.

Neither: `allowed` is false and the card shows the `--wifi-only` command.

The script takes one two-letter code. raspi-config checks it, writes the kernel
command line and sets the running system. Then the script changes what would set
the old one again at the next start: `WIFI_COUNTRY` in the image's
`krakensdr.txt`, and a `regulatory-domain` in `/etc/netplan`.

## Tested 2026-12-23

On the PC, not yet on a Pi: the receiver in a bubblewrap sandbox with a Pi's
model file, its own `/boot` and Raspberry Pi's real `raspi-config`, a stand-in
`sudo` and `iw`; the page clicked in Chromium. Setting, two pages, bad codes, a
failing raspi-config, no permission, sudo for everything, not a Pi. The script
with Windows line ends, a byte-order mark, a missing line and a missing file.
The installer in an arm64 Debian 13 with stubs. Open: whether the Pi's WiFi (or
its own hotspot) drops for a moment.
