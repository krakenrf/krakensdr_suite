# web_vendor/ - third-party libraries served to the page as /vendor/

Files here are served by kraken_doa under `/vendor/<path>` (cwd-relative
folder `web_vendor/`). Rules: `../CLAUDE.md` (the page), contract and
licence table: `../docs/dev/offline-maps.md` section 9.6, notices:
`../THIRD_PARTY_NOTICES.md`. Every file is an unchanged copy of its
upstream release file; nothing here is loaded from another host at run
time. To update a library: replace the files, the version and the
checksums in the folder's README, and re-read every bundled licence.
