# reelhouse.net

Static site for Reelhouse, served by GitHub Pages at https://reelhouse.net.
Plain HTML and one `style.css`, no build step. Colours, type and spacing come from the
Reelhouse design system; the logo kit lives in the app repo under `design/reelhouse/`.

- Pages: `index.html`, `support.html`, `privacy.html`, `oss/index.html` (GitHub Pages serves them at `/`, `/support`, `/privacy`, `/oss/`).
- `oss/` holds the notices and LGPL materials for the libraries inside the app, copied from the app repo. The files at the top level are for `Libav.xcframework` (`AirdateCore/Vendor/Libav/`, `scripts/build-libav.sh`), dav1d and dolby_vision (`AirdateCore/Vendor/ReelhouseDovi/`). `oss/libass/` is for `LibASS.xcframework` (`AirdateCore/Vendor/LibASS/`, `scripts/build-libass.sh`). Refresh them, and what the page says, before any app build that ships a rebuilt library. Keep `/oss` up while any app build containing them is distributed.
- Fonts are self-hosted (Fraunces, Figtree; SIL OFL), icons are inline Phosphor SVGs (MIT). No third-party requests.
- Keep `privacy.html` in step with what the app actually sends; update its date when it changes.
