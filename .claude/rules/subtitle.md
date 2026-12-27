---
paths:
  - "src/ModelDownloader.*"
  - "src/SubtitleTrack.*"
  - "src/SubtitleTranscriber.*"
  - "src/VideoOutput.qml"
  - "src/VideoView.*"
  - "src/WhisperEngine.*"
---
# 字幕の実装上の注意点

## 字幕（whisper.cpp 組み込み）

再生中の字幕生成。操作、表示位置、非永続、ファイル切替時の保持、音声のみ対象外は `spec.md` の「字幕」節が、モデルと事前文脈の指定方法は `avply.toml` のコメントが正だ。ステータスバーの `Subtitle:` 表示のうち進捗・DL・ERR・N/A の意味は `spec.md` の `SUB-6` が正で、状態の判定順と条件は `MainWindow::updateSubtitleDisplay` が正だ。

方式は「先回り文字起こし」で、真のストリーミング認識ではない。whisper.cpp がメディア全体を先頭から順に処理し、字幕は認識が追い越した区間から出る。GPU では実時間より十分速く進む想定だが、所要時間は未計測だ。CPU で追い付かない場合は無字幕が続くだけだ。自動で小さいモデルへ落とすフォールバックは持たず、`[subtitle].model` で手動指定する。

- 処理段階、キャッシュキー、失敗時の扱いは `SubtitleTranscriber.h` のクラスコメントが正だ
- 認識エンジンのスレッド構成、モデルの保持と解放、バックエンドの実行時ロードは `WhisperEngine.h` のクラスコメントが正だ
- 認識は PCM 全体をメモリへ載せて mel スペクトログラムを計算してから走る。PCM（16kHz モノラル float32、1 時間あたり約 230MB）が占めるのは mel 計算までで、認識中は mel（128 mel のモデルで 1 時間あたり約 184MB）がロード済みモデルと合算して常駐する。mel 計算の時点では PCM と mel が同時に載り、数時間の長尺では GB 級になるが、区間分割は whisper 側の文脈を切って品質を落とすため採らない
- SRT キャッシュの置き場と、`%TEMP%` に置かない理由は `MainWindow` コンストラクタのコメントが正だ
- 音声は再生経路から分岐せず、メディアから ffmpeg で直接抽出する
- そのため音声強調（APM）を通らない（強いデノイズは ASR の精度を上げない）
- `G` リセットは字幕の状態を維持する（生成に時間がかかり、誤って落とすと再開コストが高いため）
- 失敗（`finished(false)`）でもそれまでの字幕は破棄せず表示に使い続ける
- 表示は `VideoOutput.qml` の `subtitleText` プロパティで映像上に重ねる
- QML 側で描く理由は同ファイルのコメントが正だ
- 同名上書き（`onEncoderReleaseFile`）と `loadFile` の冒頭で生成を止める
- 再開は `onProbeFinished` で ON のときだけ行う
- 事前文脈（`[subtitle].prompt`）は whisper の `initial_prompt` へ渡す
- 事前文脈の仕様は `avply.toml` のコメントが正だ
- `prompt` が空でないときは `carry_initial_prompt` も立てる  
  既定の false では 30 秒のデコード窓ごとに直前の認識結果が文脈を埋め、長い録画の後半で用語のヒントが消えるためだ。

### モデルの取得と追従

モデルは配布物に含めず、初回の字幕 ON でダイアログの同意を得てから `ModelDownloader` が取得する。断られたときは字幕を OFF へ戻す。置き場は実行ファイル同階層の `model/` で、`[subtitle].model` に書いた 1 つだけを使う。リリースの zip はこの `model/` を空で同梱する。scoop のマニフェストは `avply.toml` と `avply.local.toml` に加えて `model/` も persist する。`scoop update` で版ディレクトリが替わるたびにモデルを再取得させないためだ。同じディレクトリに他のモデルがあっても走査せず、量子化版と非量子化版の自動選択もしない。利用者の意図を推測しないためだ。設定が絶対パスのときは自動取得の対象外とし、実体が無ければ `ERR` にする。

whisper.cpp が対応しない新形式のモデルが出た場合は、`CMakeLists.txt` の `GIT_TAG` を上げて avply をリリースする。同じ形式の新モデルなら利用者が `[subtitle].model` を書き換えるだけで使える。

CUDA バックエンドは配布しない。`ggml-cuda.dll` は `GGML_BACKEND_API_VERSION` の一致検査を通る必要があり、他所のビルドを流用できない。同じタグから自前でビルドし、CUDA ランタイム DLL（数百 MB）も添える必要があるため、Vulkan で足りるうちは持たない。
