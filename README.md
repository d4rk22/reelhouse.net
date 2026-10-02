# reelhouse.net

Static site for Reelhouse, served by GitHub Pages at https://reelhouse.net.
Plain HTML and one `style.css`, no build step. Colours, type and spacing come from the
Reelhouse design system; the logo kit lives in the app repo under `design/reelhouse/`.

- Pages: `index.html`, `support.html`, `privacy.html`, `oss/index.html` (GitHub Pages serves them at `/`, `/support`, `/privacy`, `/oss/`).
- `oss/` holds the LGPL materials for the app's FFmpeg decoder (B54): the exact FFmpeg source tarball and signature, the shim source, `build-libav.sh` and `BUILD.md`, copied from the app repo (`AirdateCore/Vendor/Libav/`, `scripts/build-libav.sh`). Refresh them whenever the app ships a rebuilt `Libav.xcframework`, and keep `/oss` up while any app build containing it is distributed.
- Fonts are self-hosted (Fraunces, Figtree; SIL OFL), icons are inline Phosphor SVGs (MIT). No third-party requests.
- Keep `privacy.html` in step with what the app actually sends; update its date when it changes.
