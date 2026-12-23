# SD card image for the Raspberry Pi 4 and 5

One image for both: Raspberry Pi OS Lite (64-bit, Debian 13) with the suite
built and started at every boot. Flash it, put the card in, open the web page.

## Using it

1. Write `KrakenSDR-Pi4-Pi5-r<N>.img.xz` to a card of 16 GB or more with
   Raspberry Pi Imager (*Use custom*; Imager's own settings don't apply).
2. Optional: open the card's `bootfs` drive on any computer and edit
   `krakensdr.txt` - WiFi, hotspot, country, hardware variant, SSH.
3. Start the Pi. The first start takes a minute longer (it fills the card).

WiFi, at every start:

| In range | The Pi |
|---|---|
| a network in `krakensdr.txt` (a phone's hotspot named `KrakenAndroid`, password `KrakenAndroid`, or `KrakenLink`, password `KrakenLink`; the first wins) or one added on the Pi | joins it |
| none | makes its own: `KrakenSDR`, password `krakensdr`, page at https://192.168.50.5:8080 |

While its own network has no visitors, the Pi pauses it every 5 minutes for up
to 25 s to look for a known one, so a phone hotspot switched on later is found.

Login: `krakenrf` / `krakensdr`, on a screen and keyboard. SSH is off until
`SSH=on`; set `PASSWORD=` with it. Updates: the page's Setup Settings ->
Update, as on any install.

The names and passwords above are the same on every card and public: change them
in `krakensdr.txt` before using the receiver where others are in range.

## Building it

On GitHub: Actions -> Release (`docs/dev/release.md`). On a 64-bit Arm Linux
machine with ~20 GB free (Raspberry Pi OS or Debian 13, Ubuntu 24.04):

    sudo apt install quilt qemu-user-binfmt debootstrap zerofree zip libcap2-bin rsync xxd bc pigz arch-test parted
    sudo pi-image/build.sh          # -> dist/KrakenSDR-Pi4-Pi5-r<N>.img.xz

It contains the last commit, not uncommitted changes. Options: the top of
`build.sh`. How it works: `docs/dev/release.md`.
