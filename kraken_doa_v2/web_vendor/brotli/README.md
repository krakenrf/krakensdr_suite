# Brotli decoder (JavaScript)

Decodes the Brotli-compressed indexes and tiles of a `.versatiles` file
while a vector map is downloaded (Offline maps). MIT, `LICENSE` ((c) 2009,
2010, 2013-2016 by the Brotli Authors; `decode.js` (c) 2017 Google Inc.).

Source: `js/decode.js` and `LICENSE` of `https://github.com/google/brotli`
(master, fetched 2026-12-16), unchanged. An ES module:
`import {BrotliDecode} from '/vendor/brotli/decode.js'`
(`BrotliDecode(Int8Array) -> Int8Array`).

| File | Bytes | sha256 |
|---|---|---|
| `decode.js` | 213,246 | 7fd3ecb658c9c7e389eaf0aaf7e0adcc8ba47e043c21bdefb8c3caa83d893d35 |
