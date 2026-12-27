# avply — CLAUDE.md

## 開発環境

| 項目 | バージョン |
|------|-----------|
| コンパイラ | MSVC `v14.50`（VS 2026 Build Tools, x64） |
| CMake | `v4.2` 以上（`Visual Studio 18 2026` ジェネレータの要件） |
| Qt | `v6.10.3` MSVC2022 x64（インストール先は `CMakePresets.json` の `CMAKE_PREFIX_PATH` 参照） |
| ffmpeg | scoop インストール推奨 |
| Vulkan SDK | `v1.4.313.0` で検証済み（要否は「ビルド方法」節が正だ） |
| ビルドプリセット | `msvc-release`（`CMakePresets.json` 参照） |

## ビルド方法

```powershell
# VS 環境ロード + ビルド（推奨）
pwsh.exe -File build.ps1

# 手動
cmake --preset msvc-release
cmake --build --preset msvc-release
```

cmake が PATH 未追加の環境では `scoop install cmake` で追加する。

上記のビルド方法と `build-and-test.ps1` は、いずれも `msvc-release` プリセットで configure する。プリセットが `AVPLY_WHISPER_VULKAN=ON` を指定するため、これらの経路は Vulkan SDK を要求する。SDK を持たない環境向けの手順は README の「ビルド」節が正だ。

cmake はプリセットの `cacheVariables` を既存キャッシュより優先する。そのため `out/` へ `AVPLY_WHISPER_VULKAN=OFF` で構成しても、プリセット経由で configure し直すと `ON` へ戻る。ビルドコマンド単体はキャッシュへ `cacheVariables` を書き戻さない。

### whisper.cpp の取り込み

字幕の音声認識エンジンは whisper.cpp（`v1.9.4`、MIT）を FetchContent で取り込む。ggml のバックエンドを実行時ロードにする構成、そのために whisper 系ターゲットだけ共有ライブラリで組む理由、DLL を実行ファイル同階層へコピーする理由は、`CMakeLists.txt` の該当ブロックのコメントが正だ。

GPU バックエンドは `AVPLY_WHISPER_VULKAN` で切り替える。option の既定値とその理由は `CMakeLists.txt` の該当ブロックのコメントが正だ。配布物に必要な DLL の一覧は `.github/workflows/release.yml` の DLL 検証ステップが正だ。

### webrtc-audio-processing の同梱

音声強調 DSP の WebRTC APM は `third_party/webrtc-audio-processing/`（`include/` + `lib/`）に事前ビルド済み静的ライブラリとして同梱する。VCS 追跡対象のため clone 後そのままビルドできる。バージョンは `v2.1`（freedesktop fork）。

更新・再生成する場合は meson + ninja で MSVC 静的ビルドする。

```powershell
# VS DevShell をロードした上で（build.ps1 と同じ Enter-VsDevShell 方式）
git clone --depth 1 https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing.git
meson setup builddir --buildtype=release -Ddefault_library=static -Dcpp_std=c++20
meson compile -C builddir
```

成果物を以下の構成で配置する。meson は abseil を subproject として個別 lib へ分けて出力するため、lib をすべて集約する。

- `include/webrtc/`：`webrtc/` ツリーの全ヘッダ（`<webrtc/...>` 解決用）
- `include/absl/`：abseil の全ヘッダ（公開 API が `"absl/..."` を transitively include する）
- `lib/`：`builddir` 配下の全 `.a` を `.lib` へリネームして集約（`examples/` 配下は除外）
- `licenses/`：webrtc-audio-processing と、静的ライブラリに入る第三者部品のライセンス文（リリースの zip の `licenses/` へ入る）
  - 写す元は、ソースツリー内の `COPYING`、`LICENSE`、`PATENTS` と、abseil の `LICENSE`

`CMakeLists.txt` は `WEBRTC_APM_ROOT` 配下の `include/` と `include/webrtc/` を include パスへ追加し、`lib/*.lib` を一括リンクする。`timeGetTime`（rtc_base の `SystemTimeNanos`）依存のため `winmm` もリンクする。

## テスト方法

### 実行

```powershell
# AVPLY_BUILD_TESTS=ON で再構成 → ビルド → ctest を一気通貫実行
pwsh.exe -File build-and-test.ps1

# クリーンビルドし直す場合
pwsh.exe -File build-and-test.ps1 -Reconfigure
```

`build-and-test.ps1` は `build.ps1` と独立した経路だ。`build.ps1` は本体 `avply.exe` のみ、`build-and-test.ps1` は `-DAVPLY_BUILD_TESTS=ON` でテストバイナリも含めて構築する。両者は同じ `out/` を共有する。両スクリプトとも、キャッシュの不在、生成完了マーカーの不在、`AVPLY_WHISPER_VULKAN=ON` の欠落のいずれかで再構成する。`build-and-test.ps1` はこれに加えて `AVPLY_BUILD_TESTS=ON` の欠落でも再構成する。判定材料の意図は `build.ps1` のコメントが正だ。`build.ps1` は `AVPLY_BUILD_TESTS` を見ないため、ON が残ったキャッシュではテストも引き続きビルドする。本体のみへ戻すには `build.ps1 -Reconfigure` を使う。`AVPLY_BUILD_TESTS` は本体ターゲットに影響しないため、どちらの経路でも `avply.exe` は同一だ。

テスト自体は Vulkan に依存しない。Vulkan SDK を持たない環境は次の手順でテストを回す。

1. README の「ビルド」節の configure コマンドへ `-DAVPLY_BUILD_TESTS=ON` を足して実行する
2. 同じコードブロックの `cmake --build` を実行する
3. `ctest --test-dir <手順 1 で指定したビルドディレクトリ> -C Release` を実行する

ctest は逐次実行する（`-j` 未指定）。その理由は `build-and-test.ps1` のコメントが正だ。

ヘッドレス実行向けの `QT_QPA_PLATFORM=offscreen` は `tests/CMakeLists.txt` が各テストへ注入する。そのため上記の手順ではシェル側で設定しない。`build-and-test.ps1` も同じ値をシェルへ設定するが、これは注入と重なる保険だ。

画面、操作、出力音声の回帰テストは `tests/gui/` にある。画面、操作、音に関わる変更の後と、リリースの前に、`.claude/rules/gui-test.md` を Read し、その手順で実行する。

### 対象

`tests/` 配下のテストバイナリ群。ユニットテスト対象は単体で完結して検証できるクラスに限定し、外部プロセス・ネットワーク・音声デバイス・メディア再生の状態機械を含むクラス（例：`MainWindow` / `VideoView` / `AudioWorker` / `Encoder` / `SilenceTone` / `SingleInstance` / `SubtitleTranscriber` / `WhisperEngine` / `ModelDownloader`）は対象外とする。

| テスト | 対象 | 検証内容 |
|--------|------|----------|
| `test_OutputNamer` | `OutputNamer` | `_mod` シーケンス命名、衝突回避、Unicode パス、UUID フォールバック |
| `test_Settings` | `Settings` | デフォルト値、setter/getter ラウンドトリップ |
| `test_FfmpegRunner_path` | `Ffmpeg::ffprobePath` | ファイル名の ffprobe.exe への置換、空白を含むパス、相対パス絶対化、空パスは空のまま |
| `test_RangeSlider` | `RangeSlider` | ホイール・ホバー・ドラッグの各シグナル発火パターン |
| `test_SeekPreview` | `SeekPreview` | `showAt` のジオメトリ算出（中央配置・端クランプ・上下フリップ） |
| `test_SubtitleTrack` | `SubtitleTrack` | 再生位置からの検索、SRT の往復変換 |

### test_Settings 実装上の注意

`Settings` は `static` シングルトンで内部 `QSettings` を `NativeFormat / UserScope / "avply" / "avply"` で構築する。レジストリ位置は `HKCU\Software\avply\avply` 固定で、テスト側から差し替えられない（Native format は `QSettings::setPath` の対象外）。

当初 `RegOverridePredefKey` で `HKEY_CURRENT_USER` をテンポラリキーへリダイレクトする方式を試したが、`QSettings` の内部キャッシュとリダイレクトの相性で `QSettings` が setter の書き込みを反映しない事象が起きたため不採用とした。

最終的に実体 HKCU の退避→初期化→復元方式を採用する。`backupAndClear()` で `topmostWhilePlaying` / `singleInstance` / `aboveNormalPriority` の現値を退避して値を削除し、テスト終了時に `restore()` で元の値を書き戻す。テスト完走時は 3 値を開始前の状態へ戻すが、`HKCU\Software\avply\avply` が元々無い環境ではテスト中に `QSettings` が作った空のキーが残る。

ただしテスト中に SIGSEGV 等で abort した場合は `restore()` が走らない。その場合は `regedit` で `HKCU\Software\avply\avply` 配下の 3 値を再設定する。avply を起動して右クリック設定メニューから操作しても良い。

## 実装上の注意点

次の処理を変える前に、対応するファイルを Read する。
Claude Code は、`paths` に挙げたソースに触れると各ファイルを自動でも読み込むが、`MainWindow` や `avply.toml` だけを変えるときは読み込まない。

| 変える処理 | 読むファイル |
|------------|--------------|
| 音量、音声強調、再生速度、シークと一時停止の音、サイレンストーン、出力デバイス | `.claude/rules/audio.md` |
| 字幕の生成と表示、モデルの取得、`G` リセットとファイル切替時の字幕の扱い | `.claude/rules/subtitle.md` |
| 変換、トリム、出力ファイル名、再生中のファイルを開く処理の追加 | `.claude/rules/encode.md` |

### ビルド環境の注意

`windeployqt` は「VCINSTALLDIR is not set」警告を出す。この警告は無害で、DLL の配置は正常に完了する。

### 起動計測

環境変数 `AVPLY_STARTUP_TRACE` を空でも `0` でもない値にして起動すると、`StartupTrace` が実行ファイルと同階層の `avply_startup.log` へ里程標を追記する。プロセス生成〜main の経過は `StartupTrace::init` がヘッダ行として書く。以降の里程標の一覧は `StartupTrace::mark` の呼び出し箇所が正だ。代表例は QApplication 構築、可視化、LoadedMedia、初回映像フレーム、初回音声バッファ、ffprobe 完了だ。未設定時は `mark()` がアトミックフラグ 1 回の読み取りで抜けるため hot path に置いても実害はない。

`avply.log` を使わないのは、メッセージハンドラが Warning 以上しか記録しない設計のためだ。同じ label は最初の 1 回だけ記録するため、毎バッファ・毎フレームの経路から無条件に呼べる。

### 起動シーケンス

白フラッシュ抑制のためウィンドウは描画完了まで透明化し、復帰直後に `MainWindow::windowRevealed` を emit する。初回ファイルロード・ffmpeg パス検証・`SilenceTone` 起動はこのシグナルへ QueuedConnection で繋ぎ、可視化後に走らせる。復帰契機の使い分けと理由は `MainWindow` コンストラクタの `setWindowOpacity(0.0)` 周辺のコメントが正だ。

### キー・マウス操作一覧ダイアログ

`?` キーと右クリックメニューの「キー操作一覧」で `ShortcutHelpDialog` を非モーダル表示する。再生は止めない。
一覧の本文は README の「キー・マウス操作」節の 2 表を写した固定 HTML で、マウス列だけは `docs/index.md` と同じく右クリックメニューからの操作も載せる。
キー割当を変えたときは `README.md`、`README.en.md`、`docs/index.md`、`docs/en/index.md` と同時に更新する。
`?` は `MainWindow::eventFilter` の case のうち唯一 running ガードを持たず、変換・トリムの実行中も開ける。

### 受け入れ可能ファイル

対応拡張子の一覧は README の「対応ファイル形式」節が正だ。
「動画か音声のみか」は `MainWindow::isAudioOnly()` で判定する。
対応音声拡張子は中身に関わらず音声扱いに倒す。
動画拡張子は ffprobe 結果（`VideoInfo.codec` と `width`）で判定する。中身が音声のみのコンテナ（例：mkv 内が音声のみ）はコンパクト UI へ追従する。カバー画像（`attached_pic`）は映像とみなさない。

### コマ送りの末尾判定

`MainWindow::stepFrame` はフレーム番号の逆算と末尾判定に `VideoInfo.videoDuration`（映像ストリームの尺）を使う。`duration`（コンテナ全体の尺）は、音声が映像より長い編集済み動画で映像終端より大きい。末尾自動一時停止で position がそこへ固定されるため、コンテナ尺で逆算すると戻る操作が空振りする。
映像ストリームの尺の取得元は ffprobe 出力の 2 箇所だ。mp4/mov は stream 直下の `duration`、matroska/webm は stream の `tags.DURATION`（`HH:MM:SS.nnnnnnnnn` 形式）に入る。どちらも無いコンテナでは format 尺へ倒し、従来と同じ挙動になる。

### ffmpeg パス設定

UI からの編集はせず、実行ファイルと同階層の `avply.toml`（ローカル上書きは `avply.local.toml`）の `[ffmpeg].path` で指定する。
未設定時のフォールバック順（scoop 既定パス → `PATH` 解決）は README の「設定」節が正だ。

### 再生設定

`avply.toml` の `[playback]` セクションで再生関連の挙動を制御する。各キーの意味・既定値は `avply.toml` のコメントが正だ。
再生速度はインスタンス生存中、ファイル切替後も現在値を保持する（`MainWindow::loadFile` が再適用する）。

`hw_decoder_priority` は QApplication 構築前に環境変数化する必要がある。そのため `Config::load()` は `main.cpp` の冒頭から呼ぶ。`Config::load()` 内部は exe ディレクトリ取得に `GetModuleFileNameW` を使い Qt 初期化に依存しないため、QApplication 未構築でも動作する。

### カーソルキーシーク設定

`avply.toml` の `[seek]` セクションで左右カーソルキー・Shift+左右カーソルキー・マウスホイールのスキップ量（ms）を指定する。各キーの既定値は `avply.toml` のコメントが正だ。
0 以下でそのキー・方向のシークを無効にする判定は `Config` ではクランプせず、`MainWindow::eventFilter` と `handleWheelInput` の呼び出し側ガードで行う。

### 再生条件の一括リセット（G キー）

`G` キーの 2 段階リセット（中立値 → 起動時のデフォルト値）の挙動は README の「キー・マウス操作」節が正だ。音声強調は永続化しない仕様のため、1 回目・2 回目とも OFF になる。

起動時のデフォルト値は `MainWindow` コンストラクタで `m_initial*` メンバへスナップショットする（TOML 由来の速度・音量）。ユーザが後段でこれらを変更しても、スナップショット値を維持する。

リセット状態の追跡フラグ `m_gResetActive` は以下のように管理する。

- `toggleGReset` 内で `applyPlaybackState` 経由で直接 setter を更新する
  （`changePlaybackRate` 等は経由しない）
- `changePlaybackRate` / `changeVolume` / `toggleSpeechEnhance` の末尾で
  `m_gResetActive = false` にクリアする
- これによりリセット状態中にユーザが任意の関連項目を手動操作すると自動でフラグが落ち、
  次の `G` 押下は再び「中立値リセット」として動作する

### ウィンドウ表示位置

`MainWindow::loadFile()` は `centerOnMonitor` 引数でセンタリングの有無を切り替える。

- 新規プロセス起動時の初回ロード（「起動シーケンス」節）は `true` でモニタ作業領域の中央へ表示する
- D&D・「開く」ダイアログ・IPC 経由の再ロードはデフォルトの `false` で、現在のウィンドウ左上端 X,Y を維持してサイズのみ変更する

最大化中の再ロードは例外で、最大化を解除してからファイルに合わせた大きさへ変える。このとき左上端は、最大化中の位置でなく、OS の「元に戻す」で戻る位置になる。解除する理由は `MainWindow::onProbeFinished` のコメントが正だ。

`centerOnMonitor=false` のとき、旧位置に対して新サイズが大きいとウィンドウがモニタ作業領域外へはみ出す。
これは「左上端 X,Y を維持する」というユーザ要求の必然的な副作用であり、はみ出した場合も位置を維持する（バグではない）。

## 参考

- README.md
