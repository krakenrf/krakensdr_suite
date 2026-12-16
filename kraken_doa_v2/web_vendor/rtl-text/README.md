# mapbox-gl-rtl-text 0.3.0

MapLibre GL JS's plugin for right-to-left scripts: puts Hebrew and Arabic
labels of the saved vector map in reading order and joins Arabic letters
(without it they are drawn reversed and unjoined). BSD-2-Clause,
`LICENSE.md` ((c) 2017 Mapbox); it contains parts of ICU (the bidi and
shaping code, compiled to WebAssembly inside the file) under the Unicode
licence, whose text is in the same `LICENSE.md`.

Source: `dist/mapbox-gl-rtl-text.js` and `LICENSE.md` of the npm package
`@mapbox/mapbox-gl-rtl-text` 0.3.0 (fetched 2026-12-16), unchanged. Given
to MapLibre by address (`maplibregl.setRTLTextPlugin('/vendor/rtl-text/mapbox-gl-rtl-text.js', true)`);
MapLibre's worker loads it when the first such label is met.

| File | Bytes | sha256 |
|---|---|---|
| `mapbox-gl-rtl-text.js` | 147,947 | d1c69035295613baaf83fe23fd9266b0eaed7e5e472e9632b0b5438afc3f589e |
