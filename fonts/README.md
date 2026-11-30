# Fonts

The app embeds two faces:

- `NotoSansSC-Regular.woff` — Noto Sans SC Regular (version 2.004), the
  黑体. It's the body face every book is set in unless the reader picks the
  serif or imports a face of their own.
- `NotoSerifSC-Regular.woff` — Noto Serif SC Regular (version 2.003), the
  宋体 option.

Both come with the app, on every platform: the app never asks the system for
its font files, so a book is set the same way on an iPhone, an Android phone
and a desktop. A reader can import a `.ttf`, `.otf`, `.ttc`, `.woff` or
`.woff2` of their own from 阅读设置 → 字体; that file goes into the app's own
directory and is the third choice beside the two. Imported or not, the pages
fall back to the bundled 黑体.

Both are under the SIL Open Font License in `OFL.txt`.

The fonts are not in the repository: they are 8 MB and 6 MB, and they are
files that can be downloaded again. `.github/scripts/fetch-font.sh` fetches
them over jsDelivr and checks each against its pinned hash:

```sh
.github/scripts/fetch-font.sh
```

`@openfonts/noto-serif-sc_all` and `@openfonts/noto-sans-sc_all` republish
Google Fonts' builds as one file per weight; jsDelivr serves the pinned
version, so the script downloads the exact files the app embeds. There is no
OTF to fetch and no `woff2_compress` to run, and nothing to install.

They are WOFF because the engine's `FontBook` reads WOFF and WOFF2 directly,
and the files are about a third smaller than the OTF. Google's own CDN only
serves the full CJK faces as TTFs or as many `unicode-range` slices; these
files are the whole faces.

`asuka check`, `asuka test` and `asuka dev` embed the fonts, so a fresh clone
fetches them once before the first check.
