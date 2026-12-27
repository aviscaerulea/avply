---
paths:
  - "CMakePresets.json"
  - ".github/workflows/release.yml"
  - "third_party/qt/**"
---
# Qt と FFmpeg のライセンス文

`third_party/qt/licenses/` は、リリースの zip の `licenses/` へ入る。
Qt の版を上げるとき、次のとおり `qt.txt` と `ffmpeg.txt` を書き直す。

1. Qt のインストール先の `sbom/` から、`qtbase`、`qtdeclarative`、`qtmultimedia`、`qtsvg` の `*.spdx.json` を読む
2. `qt.txt` に、配布する DLL に入る第三者部品（SBOM のパッケージ名が `*_Attribution_*` か `Bundled*` のもの）を載せる
   - テスト、SQLite、DBus、Material スタイルなど、`out/Release` に DLL がない機能の部品は除く
3. `ffmpeg.txt` に、`qtmultimedia` の SBOM にある FFmpeg の版と、`FFmpeg__avformat_Attribution_*` の部品を載せる
4. `ffmpeg.txt` の DLL 名とソースの URL を、同梱される FFmpeg の版に合わせる
