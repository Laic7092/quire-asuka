#!/usr/bin/env bash
#
# Fetches the fonts the app embeds: fonts/NotoSansSC-Regular.woff (the
# 黑体, the default body face) and fonts/NotoSerifSC-Regular.woff (the 宋体
# option). Each is 6–8 MB and the same on every machine, so the repository
# doesn't carry them: this script downloads them, and checks that what it got
# is the face the pages were set in.
#
#   .github/scripts/fetch-font.sh
#
# Noto Serif SC 2.003 and Noto Sans SC 2.004, SIL OFL (fonts/OFL.txt).
# @openfonts republishes Google Fonts' build as one file per weight, and
# jsDelivr serves it by version; the hashes below pin the exact bytes. The
# engine's FontBook reads WOFF as well as WOFF2, so there is nothing to
# install and nothing to convert.
#
# FONT_WOFF and FONT_SANS_WOFF override where each font comes from (a mirror,
# or path/file://).

set -euo pipefail

serif_woff="${FONT_WOFF:-https://cdn.jsdelivr.net/npm/@openfonts/noto-serif-sc_all@1.44.1/files/noto-serif-sc-all-400.woff}"
serif_sha256="e4c8addfaeedfca9cd3b805590336314786ebe9c356b2ff9a3963d53e53038ce"

sans_woff="${FONT_SANS_WOFF:-https://cdn.jsdelivr.net/npm/@openfonts/noto-sans-sc_all@1.44.1/files/noto-sans-sc-all-400.woff}"
sans_sha256="1c1e8136d03758ce881ca9004151a624082cf33cf1775da54411704747aaaf7a"

app_dir="$(cd "$(dirname "$0")/../.." && pwd)"

# shasum is macOS's; sha256sum is everyone else's.
sum() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{ print $1 }'
  else
    shasum -a 256 "$1" | awk '{ print $1 }'
  fi
}

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# fetch <file name> <url> <sha256> <override>
fetch() {
  local name="$1" url="$2" want="$3" override="$4"
  local out="$app_dir/fonts/$name"

  if [ -f "$out" ] && [ "$(sum "$out")" = "$want" ]; then
    echo "fetch-font: fonts/$name is here ($(du -h "$out" | cut -f1))"
    return
  fi

  local src="${override:-$url}"
  local got
  echo "fetch-font: $name ($(printf '%s' "$src" | sed 's/.*@//; s#/files/.*##'))"
  if [ -e "$src" ]; then
    cp "$src" "$tmp/$name"
  else
    curl -fsSL --retry 3 --retry-delay 2 -o "$tmp/$name" "$src"
  fi
  got="$(sum "$tmp/$name")"
  if [ "$got" != "$want" ]; then
    echo "fetch-font: $name is not the face the app ships ($got, not $want)" >&2
    exit 1
  fi

  mkdir -p "$app_dir/fonts"
  install -m 644 "$tmp/$name" "$out"
  echo "fetch-font: fonts/$name ($(du -h "$out" | cut -f1))"
}

fetch "NotoSerifSC-Regular.woff" "$serif_woff" "$serif_sha256" "${FONT_WOFF:-}"
fetch "NotoSansSC-Regular.woff" "$sans_woff" "$sans_sha256" "${FONT_SANS_WOFF:-}"
