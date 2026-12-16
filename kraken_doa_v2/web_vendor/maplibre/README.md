# MapLibre GL JS 5.24.2

Draws the saved vector base map (Offline maps). BSD-3-Clause, `LICENSE.txt`
(also the notices of mapbox-gl-js <= 1.13, glfx.js and d3-color). The
bundles hold further BSD-2 / BSD-3 / ISC / MIT / 0BSD packages: their
notices are in `../../THIRD_PARTY_NOTICES.md`.

Source: npm `maplibre-gl@5.24.2` (`https://registry.npmjs.org/maplibre-gl/-/maplibre-gl-5.24.2.tgz`,
fetched 2026-12-16), files of its `dist/` and its `LICENSE.txt`, unchanged.
The CSP pair is used: the worker is started from its own file
(`setWorkerUrl`), not from a blob.

| File | Bytes | sha256 |
|---|---|---|
| `maplibre-gl-csp.js` | 975,496 | 14a009703ef66cf393b25ceebec2a2ecaf29d3bca09141b811a94c68bc008ad1 |
| `maplibre-gl-csp-worker.js` | 457,974 | 46c0bbcf88ecb561572360061be97f9dead0e97f2f3acb0f5b4d84e90ffb586c |
| `maplibre-gl.css` | 70,024 | ab1e70d59ec40465bae7e7030da2f3ccf28133fd502e62bd598eefbadfd7a732 |

Not 6.x: it needs WebGL2 and module workers; 5.x also runs on WebGL1.
