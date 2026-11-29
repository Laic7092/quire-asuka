# Fonts

The app embeds two faces:

- `NotoSerifSC-Regular.woff` — Noto Serif SC Regular (version 2.003), the
  body face every book is set in when the reader hasn't picked 黑体.
- `NotoSansSC-Regular.woff` — Noto Sans SC Regular (version 2.004), the
  bundled 黑体. The system's own black face (PingFang on Apple platforms,
  Noto Sans CJK on Android, YaHei on Windows) is preferred when it can be
  read as a file; this one is there for when it can't, as on iOS where
  PingFang can live only in the dyld cache.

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
