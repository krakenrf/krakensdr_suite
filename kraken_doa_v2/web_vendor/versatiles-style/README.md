# VersaTiles Style 9.1.3

Makes the MapLibre styles (light, dark ...) for vector tiles in the
Shortbread schema, and their icons. Code: MIT, `LICENSE.md` ((c) 2023-2026
yetzt, Michael Kreil). "Iconsets and Rendered Spritemaps: CC0 1.0
Universal", `LICENSE-icons.md`.

Source: release v9.1.3 (2026-11-25) of
`https://github.com/versatiles-org/versatiles-style`, fetched 2026-12-16,
unchanged:

- `versatiles-style.js` from `versatiles-style.tar.gz` (sha256 of the
  archive 26ab503f...2744b): the in-browser generator, global
  `VersaTilesStyle`; no third-party code bundled (its source map lists
  only its own files). sha256
  f5349a07467e4b88b322f9902ba8aef90c873733acbb0e8c7f1e96dbeb8f2608
- `sprites/` from `sprites.tar.gz` (sha256 f5c7514a...8c58): the sheet
  `base` as `.json` / `.png` and `@2x` - the one the styles name. The
  archive's `extras` and `icons` sheets and its `index.json` are left out
  (no style used here names them).

| File | Bytes | sha256 |
|---|---|---|
| `sprites/base.json` | 19,561 | a3a2c956aea667b21858de4a8972817fc635c5d743cb5cfcdf76167cf775bd3e |
| `sprites/base.png` | 92,077 | ab9d9f915a316e7cdab3874dc9804bb7127e8b7de837fe91b453c1a14e23e028 |
| `sprites/base@2x.json` | 19,607 | a0b72d14e75058f4e033c239104f4107f750964cde19a66c320645fe80600d12 |
| `sprites/base@2x.png` | 228,675 | 137c9fde472f4a4b1b620ec6c90dd093fa8278e2b93144dced71f2bbe00a6d90 |
- `LICENSE.md` from the npm package `@versatiles/style@9.1.3`,
  `LICENSE-icons.md` = `icons/LICENSE.md` at the tag.

The generator's defaults name `tiles.versatiles.org` for tiles, glyphs and
sprites: the page overrides all three (tiles and sprites from this
receiver, no glyphs).
