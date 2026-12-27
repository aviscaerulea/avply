---
paths:
  - "src/Encoder.*"
  - "src/OutputNamer.*"
---
# 変換とトリムの実装上の注意点

## エンコード仕様

変換（再エンコード）：

- 動画あり：
  - av1_nvenc, rc=vbr, cq=28, preset=p6
  - GOP 120 フレーム（30fps 想定で 4 秒間隔のキーフレーム）
  - spatial-aq 有効（フラット領域・テキストのビット配分改善）
  - libopus 96kbps
  - QWXGA（幅 2048px）超の場合は幅 2048px へ縮小（`scale`）。幅は回転メタデータの適用後の値（`iw`）で判定
  - 4:2:0 以外の入力は 8bit / 10bit を保って 4:2:0 へ変換（`format=nv12|yuv420p|p010le`、av1_nvenc の制約）
  - RGB 系の入力は BT.601 で YUV へ変換し、出力に色空間タグ bt470bg を付ける（`out_color_matrix=bt470bg`）
  - `-hwaccel cuda` で HW デコードを有効化（VP8 と AV1 の入力は、解像度が途中で上がると NVDEC がフレームを捨てるため CPU で復号）
- 音声のみ：
  - `-vn` で映像ストリーム除外
  - libopus 96kbps のみ
  - NVENC は不要（CPU エンコード）
- 残すトラック：映像は先頭の 1 本、音声は ffmpeg が復号できるもの全部（字幕は mp4 に入らない形式があるため残さない）
- 音声の共通処理：libopus が受け付けないチャンネル配置（5.1(side) など）を、受け付ける配置へ `aformat` で揃える

トリム（ストリームコピー）：

- `-c copy` でキーフレーム単位カット
- 解像度・コーデック・ビットレートは入力をそのまま維持
- 映像・音声・字幕の全トラックを残す（形式ごとの例外は `Encoder.cpp` の `mapArgs` が正だ）
- `.flac` のファイルだけは `-c:a flac` で可逆のまま圧縮し直す（コピーでは STREAMINFO に元の全長が残り、尺が誤ったファイルになるため）
- `.mp4` に入った G.711（`pcm_mulaw`、`pcm_alaw`）の音声は `pcm_s16le` へ書き直す（ffmpeg の mp4 muxer が書けないため）
- `.ogg` と `.opus` の出力は 0 秒から始める（映像を残すときは手前のキーフレームから、残さないときは指定位置から始まる）

## Encoder の生成タイミング

`Encoder` は変換・トリムの実行契機（`MainWindow::startOrCancel`）でのみ生成し、ffmpeg パスを渡す。
コンストラクタでは `m_encoder` を `nullptr` 初期値のまま保持する。

## 出力ファイル名

命名規則（`_mod` 連番）と出力拡張子の対応は `spec.md` の「出力ファイル」節が正だ。
`_mod` 名への上書き判定は `OutputNamer::isModName` が正だ。
上書き時は `Encoder` が既存ファイルを `.avply.bak` へ退避してから一時ファイルを置換し、失敗時は退避から復元する。
出力先が再生中のファイルと同一の場合、置換直前に `Encoder::releaseFileRequested` → `MainWindow::onEncoderReleaseFile` でプレイヤー・波形生成・サムネイル抽出・字幕生成のファイルハンドルを解放する。
ハンドル解放の完了が非同期の可能性があるため、退避リネームは 100ms 間隔で最大 10 回試行する。GUI thread を止める時間は `Encoder.cpp` の `kReplaceRetryCount` のコメントが正だ。
