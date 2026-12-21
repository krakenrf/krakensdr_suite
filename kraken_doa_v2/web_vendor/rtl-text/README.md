# mapbox-gl-rtl-text 0.3.0

MapLibre GL JS's plugin for right-to-left scripts: puts Hebrew and Arabic
labels of the saved vector map in reading order and joins Arabic letters
(without it they are drawn reversed and unjoined). BSD-2-Clause,
`LICENSE.md` ((c) 2017 Mapbox); it contains parts of ICU (the bidi and
shaping code, compiled to WebAssembly inside the file) under the Unicode
licence, whose text is in the same `LICENSE.md`.

Source: `dist/mapbox-gl-rtl-text.js` and `LICENSE.md` of the npm package
`@mapbox/mapbox-gl-rtl-text` 0.3.0 (fetched 2026-12-16), unchanged. The page
fetches it when the vector map's library loads, checks its length and SHA-256
(`VEC_RTL_LEN`, `VEC_RTL_SHA` in `kraken_doa.html`, section "VECTOR BASE MAP")
and gives MapLibre a `blob:` address of those bytes
(`maplibregl.setRTLTextPlugin(blob, true)`); MapLibre's worker loads it from
there when the first such label is met. A file that does not match is not
used (labels unshaped) - see `docs/dev/offline-maps.md` section 11.

To update: replace the file, then set `VEC_RTL_LEN` (bytes) and `VEC_RTL_SHA`
(sha256, hex) in the page to the new file's - and the table below. With old
constants the page leaves the new file unused.

| File | Bytes | sha256 |
|---|---|---|
| `mapbox-gl-rtl-text.js` | 147,947 | d1c69035295613baaf83fe23fd9266b0eaed7e5e472e9632b0b5438afc3f589e |
