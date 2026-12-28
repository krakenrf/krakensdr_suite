# SD card images for the Raspberry Pi 4 and 5

Raspberry Pi OS (64-bit, Debian 13) with the suite built and started at every
boot. Flash it, put the card in, open the web page. Each works on both Pis:

| Image | For |
|---|---|
| `KrakenSDR-Pi4-Pi5-Lite-r<N>.img.xz` | most people: used from a phone or laptop browser. No desktop |
| `KrakenSDR-Pi4-Pi5-Desktop-r<N>.img.xz` | a Pi with its own screen: Raspberry Pi's desktop, Chromium, an on-screen keyboard and a *KrakenSDR* icon that opens the page. 2 GB of memory or more: the desktop and browser share the Pi with the receiver |

## Using it

1. Write the image to a card of 16 GB or more with
   Raspberry Pi Imager (*Use custom*; Imager's own settings don't apply).
2. Optional: open the card's `bootfs` drive on any computer and edit
   `krakensdr.txt` - WiFi, hotspot, country, hardware variant, SSH.
3. Start the Pi. The first start takes a minute longer (it fills the card).
4. Outside the US: set your country in the page's Setup Settings -> System ->
   WiFi country (or `WIFI_COUNTRY=` in `krakensdr.txt`).

WiFi, at every start:

| In range | The Pi |
|---|---|
| a network in `krakensdr.txt` (a phone's hotspot named `KrakenAndroid`, password `KrakenAndroid`, or `KrakenLink`, password `KrakenLink`; the first wins) or one added on the Pi | joins it |
| none | makes its own: `KrakenSDR`, password `krakensdr`, page at https://192.168.50.5:8080 |

While its own network has no visitors, the Pi pauses it every 5 minutes for up
to 25 s to look for a known one, so a phone hotspot switched on later is found.

Login: `krakenrf` / `krakensdr`, on a screen and keyboard. SSH, and VNC on the
desktop image, are off until `SSH=on` / `VNC=on`; set `PASSWORD=` with them.
Updates: the page's Setup Settings -> Update, as on any install.

The names and passwords above are the same on every card and public: change them
in `krakensdr.txt` before using the receiver where others are in range.

## Building it

On GitHub: Actions -> Release (`docs/dev/release.md`). On a 64-bit Arm Linux
machine with ~20 GB free (desktop ~30; Raspberry Pi OS or Debian 13, Ubuntu 24.04):

    sudo apt install quilt qemu-user-binfmt debootstrap zerofree zip libcap2-bin rsync xxd bc pigz arch-test parted
    sudo pi-image/build.sh              # -> dist/KrakenSDR-Pi4-Pi5-Lite-r<N>.img.xz
    sudo pi-image/build.sh --desktop    # -> dist/KrakenSDR-Pi4-Pi5-Desktop-r<N>.img.xz

It contains the last commit, not uncommitted changes. Options: the top of
`build.sh`. How it works: `docs/dev/release.md`.
