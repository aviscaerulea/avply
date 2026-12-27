---
paths:
  - "src/AudioWorker.*"
  - "src/AudioSinkHealth.h"
  - "src/SilenceTone.*"
  - "src/SpeechEnhancer.*"
  - "src/VideoView.*"
---
# 再生音声の実装上の注意点

## 音量設定

`avply.toml` の `[audio].volume` で再生音量の初期値を指定する（既定値・範囲は `avply.toml` のコメントが正だ）。
再生中に音量を増減する操作の入口は `MainWindow::changeVolume` で、`G` キーのリセットだけはこれを通らない（`CLAUDE.md` の「再生条件の一括リセット（G キー）」節を参照）。操作は `spec.md` の `SPD-4` が正だ。

`VideoView::setVolume` が `qBound(0.0, volume, 1.0)` で音量を 0.0〜1.0 へクランプしてから `AudioWorker` へ渡し、1.0 超の増幅は持たない。
過去に gain > 1.0 のブースト機能を実装したが、gain × playbackRate 高負荷時に resampler overshoot 起因のノイズを解消できず撤去した。
小音量の発言の底上げは音声強調（AGC2）が担う。

再生中の音量変更は、段差がクリックになるのを防ぐため、`AudioWorker` が 0% から 100% まで 100ms（`kVolumeSlewFullScaleMs`）の傾きで補間する。
シークや一時停止の後など無音から鳴らし始めるときは、補間せず最新の音量で始める。

## 音声強調設定

再生時の WebRTC Audio Processing（APM）による会議音声のレベル均し機能。ノイズ抑制（NS）+ 自動ゲイン制御（AGC2）+ ハイパスフィルタ（HPF）を一括適用する。話者間の音量バラつきを自動で均し、マイク直結で小さく録れた発言を AGC2 の adaptive ゲインで持ち上げる。NS + HPF がこもり除去・低域カブリ抑制を兼ねる。

- 状態は ON/OFF の 2 値
- `C` キーの操作と起動時 OFF・非永続は `spec.md` の「音声強調」節が正だ
- 状態表示：ステータスバーに `Clarity:ON/OFF` を常時表示する
- インスタンス生存中はファイル切替をまたいで状態を保つ（再生速度と同じ扱い）
- 旧 3 段階（レジストリ `speechEnhanceLevel`、0〜2）を ON/OFF へ簡素化した経緯  
  レジストリ永続化と toml の `[speech_enhance]` セクションを撤去した。
  残留する旧レジストリ値は掃除せず放置する（実害のない int 値 1 個のために削除コードを持たない）。

DSP チェーンは `SoundTouch（音程保持の時間圧縮）→ SpeechEnhancer（APM）→ 音量 → sink` の順だ。APM はテンポ・ピッチを変えないため、倍速再生時も SoundTouch が音程を保つ。
ただし等速（`|rate - 1.0| < 1e-6`）では `AudioWorker` が SoundTouch を経路ごと外し、decoder 出力を直接 `SpeechEnhancer` へ渡す。理由は `AudioWorker::onAudioBuffer` のバイパス判定のコメントが正だ。既定速度 1.00 はこのバイパス経路を通る。

### モノラル処理

APM は AEC（エコーキャンセラ）非使用時に内部でモノラルへダウンミックスするため、`SpeechEnhancer` は明示的にモノラルで処理する。interleaved stereo をダウンミックス → APM 1ch 処理 → 同一サンプルを左右へ複製して interleaved へ戻す。OFF 時は APM を通さずステレオのまま素通しする。

### 10ms フレーム蓄積

APM は 10ms 固定フレーム（48kHz で 480 サンプル）・deinterleaved float を要求する。`SpeechEnhancer` は可変長の interleaved float サンプル列を受け取り、モノラル化して内部 FIFO に蓄積し、480 サンプル揃うごとに `ProcessStream` を呼ぶ。端数（<480）は次回へ持ち越す。出力は最大 10ms の処理遅延が乗るが、`AudioWorker` の `m_pendingTail` バックプレッシャと整合する。

### スレッド前提

APM の `ApplyConfig` / `ProcessStream` / `Initialize` は同一スレッドから呼ぶ必要があるため、`SpeechEnhancer` の生成（`AudioWorker::start()`）と `setEnabled`（`setSpeechEnhanceEnabled`）はいずれも audio thread のスロット経由に限定する。根拠は `AudioWorker::start` のコメントが正だ。

### プチノイズ（クリックノイズ）対策と内部定数

APM の最終リミッタがハードクリップして単発クリックを生む問題への対策として、入力プリアッテネーション（`kInputPreGain`）、`fixed_digital.gain_db = 0` 固定、`headroom_db` / `initial_gain_db` / `max_gain_change_db_per_second` の調整を恒久適用する。各値の根拠・実測結果・却下した値は `SpeechEnhancer.cpp` の定数定義と `buildConfig` のコメントが正だ。

NS レベル（`kNsLevel`）と AGC2 適応上限（`kMaxGainDb`）もコード固定で、toml では調整できない。

### ON/OFF 切替時の混合

再生中に切り替えると繋ぎ目で波形が飛び、クリックになる。`SpeechEnhancer` は切替直後の 20ms（`kSwitchBlendMs`）だけ、直前の出力フレームの値から新しい音声へ線形に混合して段差を抑える。サンプルを足さないため、音声の遅れは増えない。

### シーク・ファイル切替時のリセット

`SpeechEnhancer::reset()` でシーク・ファイル切替時に APM を `Initialize` し蓄積 / 出力 FIFO を破棄する。旧サンプルの遅延混入によるポップを防ぎ、ゲイン追従状態を持ち越さない。

## シーク・一時停止時の旧バッファ破棄・無音ランプ・再開時フェードイン・プリロール

FFmpeg バックエンドはシークごとに `AudioRenderer` を破棄・再生成する。破棄は非同期のため、旧 renderer が直前に emit した数十 ms のバッファが `AudioWorker::reset` の後に届く。放置すると無音ランプの後に旧位置の断片が鳴り、新位置の音声との境目が不連続になる。sink を再起動していた旧方式では、空にした sink へ旧位置の断片を書き込むため「ザリッ」というノイズになっていた。

対策として `VideoView::setPosition` は `AudioWorker::reset(targetMs)` へシーク目標を渡す。`AudioWorker` はシークゲートを開き、開いている間は旧バッファの破棄判定を有効にする。Qt はシーク位置より前に終わるフレームを捨てるため、新 renderer のバッファは `QAudioBuffer::startTime()` がシーク目標近傍の媒体位置（µs）になる。そこで目標から `kSeekMatchToleranceUs`（1 秒）より離れたバッファを旧ストリームとして破棄し、近傍のバッファが届いたらゲートを閉じる。`startTime()` の意味は Qt 内部実装依存の非公開仕様のため、ゲートを開いてから `kSeekGateTimeoutMs`（500ms）経過後はフェイルセーフとして無条件に受理し、`avply.log` に警告を残す。シーク前後の位置差が 1 秒以下（`[seek]` を小さく設定した場合等）では判別できず従来動作になる。

`AudioWorker::reset` は sink を稼働させたまま、最後に sink へ書いたサンプル値から 0 へ `kRampMs`（5ms）で下る無音ランプを書き足す。以前の `QAudioSink::reset()` による WASAPI 再起動は、再生中の波形を任意点で切る段差が MPC-HC と同種の「パツッ」というクリックになっていた。Qt の renderer はバッファを表示時刻に送出し先読みしない。そのため sink に残る旧音声は通常プリロール（60ms、後述）+ 1 バッファ分（コーデックにより 20〜100ms）で、鳴り終わったあとランプで無音になる。sink が空なら旧音声は既に鳴り終わっているためランプを書かない。200ms の sink バッファはバースト吸収用で、等速と倍速の定常再生では埋まらない。低速再生では 1 バッファの伸長後の長さが 200ms を超えて埋まることがある（排出は「高速再生時のサンプル欠落対策」節を参照）。バースト直後と低速再生中のシークでは旧音声が最大 200ms 残り得る。これはシーク応答の遅れとして許容する。

アプリ終了（`AudioWorker::teardown`）でも sink を停止する前に、この 0 へ下る無音ランプを書き足す（sink が空なら書かない）。その後 sink バッファが空になるまで待ち、さらに `kDrainTailMarginMs`（20ms）の再生余裕を置いてから停止する。空になるまでの待ちの上限は sink バッファ長（200ms）+ `kRampMs`（5ms）+ `kDrainTailMarginMs`（20ms）で、GUI thread は終了時に最大約 250ms ブロックする。

あわせて `AudioWorker::reset` / `pauseOutput` / `forceReset` / `recoverSink` の直後は、最初に受理したバッファの先頭 `kRampMs` へ線形フェードインを掛け、無音からの開始段差を丸める。`forceReset`（ファイル切替）は従来どおり sink を再起動する。

一時停止（`VideoView::pause`）と末尾到達の自動停止も同じ方式で処理する。`AudioWorker::pauseOutput` がシークと同じ無音ランプ・フェードイン・プリロールを掛け、シークゲートと統計リセットは行わない。sink に入り切らなかった残り（`m_pendingTail` と `SpeechEnhancer` の出力 FIFO。低速再生で出る）は捨て、SoundTouch の内部バッファと、APM へ渡す前の 10ms 未満の端数は再開時に続きとして流す。理由と、一時停止中に遅れて届くバッファを破棄するゲート（`resumeOutput`、ソース切替時は `resumeBuffers` で閉じる）は `AudioWorker.h` の `pauseOutput` と `m_pausedGate` のコメントが正だ。遅れて届いた 1 バッファ分（数十 ms）は失うが、鳴らすと末尾の段差でクリックが再発するため捨てる側に倒す。停止時は sink に残る音声が鳴り切った瞬間の段差、再開時は無音からの段差がそれぞれクリックになっていた。

フェードインを掛ける上記 4 起点に加えて sink 生成（`createAndStartSink`。初回と `recoverSink` の再生成で共用）でも、最初に受理したバッファの直前に `kPrerollMs`（60ms）の無音を書く（プリロール）。renderer が表示時刻ちょうどに送出するバッファは、sink がバッファ長ぶんを鳴らし終えた瞬間に届くため、到着のわずかな遅れで sink が空になり、持続音では無音の穴がクリックとして聞こえる（48kHz WAV 等速の実測で到着時残量 0〜8ms）。プリロールでストリーム全体を 60ms 後ろへずらし、残量を常に前倒しに保つ。起点の時点で無音を書くと最初のバッファが届く前に鳴り切って効果が消えるため、必ず最初のバッファ直前に書く。値の根拠は `kPrerollMs` のコメントが正だ。

シーク後は、プリロールを書いた時点の sink 残量のうち `kPrerollMs` を超える分だけ、新位置の音声の先頭を捨てる。旧音声の残りの後ろへそのまま続けると、その長さだけ音声が映像より遅れたままになり、シークのたびに約 200ms まで積み上がるためだ。代わりに、シーク直後の音声が最大約 140ms 欠ける。一時停止からの再開では捨てない。

## 高速再生時のサンプル欠落対策（SoundTouch WSOLA）

Qt 6.10 の `QAudioBufferOutput` は `setPitchCompensation(true)` を無視し、playback rate に関わらず生 decoded audio を decoder thread 速度で吐き出す。1.5x 再生では sink 消費レート（48000 frame/sec）に対して decoder 流入が 1.5 倍（72000 frame/sec）となり、`QAudioSink::write` が差分のサンプルの受領を拒否して捨てる。これが「プチプチ」というノイズの正体だった。

対策として `AudioWorker` 内で `SoundTouch`（WSOLA アルゴリズム）による時間圧縮を行う。`VideoView::setPlaybackRate` で `m_player->setPlaybackRate(rate)` と同時に `AudioWorker::setPlaybackRate(rate)` を呼び、`SoundTouch::setTempo(rate)` に反映する。`onAudioBuffer` では `putSamples` で投入し `receiveSamples` ループで取り出した後、「音声強調設定」節の DSP チェーン順で sink へ書き込む。出力流量が常に sink 消費レートと均衡するため、rate を上げても sink の受領拒否はほぼ起きない。SoundTouch がピッチも保つ。sink に入り切らない分は `m_pendingTail` と `SpeechEnhancer` の出力 FIFO に残し、次のバッファの到着時か、残りがあるときだけ動く 50ms 周期の排出タイマーで書き足す。低速再生ではバッファの到着間隔が sink の 200ms を超え、到着時の書き込みだけでは音が途切れるためだ。一時停止、シーク、ソース切替、sink 再生成の後は、最初のバッファを受理するまでタイマーから書かない。無音ランプの後に残りを書くと、段差がクリックになるためだ。残りが約 2 秒を超えたら overflow guard が破棄する。

等速以外では、`SoundTouch` が数十 ms の入力を溜めてから出力するため、sink の残量はその分だけプリロール（60ms）より減る。等速へ戻すときは溜まった分を捨てるので、そのまま次のバッファを続けると、残量が戻らず速度の往復のたびに減って音切れになり、繋ぎ目の段差もクリックになる。そこで `AudioWorker::joinRecentInput` が、残量が `kPrerollMs` に届くまでの不足分だけ直近の入力を先に投入し、その先頭 20ms（`kRateBlendMs`）を `SpeechEnhancer` へ最後に渡した値（`m_lastPushed`）から線形に混合する。無音で補うと等速へ戻すたびに最大約 60ms の音切れになるため、実際の音声で補う。残量が足りているとき（低速再生で sink が埋まった後など）は混合だけを行い、遅れは減らさない。一時停止中に等速へ戻して再開するときは、無音から鳴らし始めるため 0 から混合する。シーク、ソース切替、sink 再生成の後は直近の入力を消すため、この補充と混合を行わない。一時停止からの再開でも、APM へ渡す前の 10ms 未満の端数が残るときは、その続きになるため端数の最後の値から混合する。

`SoundTouch` は CMake FetchContent で `v2.4.0`（LGPL）を取り込む。`SOUNDTOUCH_DLL=OFF` / `INTEGER_SAMPLES=OFF`（float 入出力）/ `SOUNDSTRETCH=OFF`（CLI 不要）で構成する。

副次的な負荷軽減策も併用している。

- 作業バッファ再利用  
  `AudioWorker::onAudioBuffer` の `QByteArray` を毎呼び出し確保せず、
  メンバ変数 `m_workBuf` で再利用する（必要サイズに達するまで拡張のみ、ソース切替時に解放）。

- audio thread 優先度  
  `m_audioThread->start(QThread::HighPriority)` で GUI / decoder thread より高い優先度で
  起動する。`TimeCriticalPriority` は OS スケジューラ独占リスクがあるため避ける。

## サイレンストーン設定

`avply.toml` の `[audio]` セクションの `silence_tone_*` キーでサイレンストーン（BT アイドル復帰時のプチノイズ抑制用、常時不可聴トーン出力）を制御する。各キーの意味・既定値・クランプ範囲と根拠は `avply.toml` のコメントが正だ。
出力デバイス切替への追従は「出力デバイス切替への追従」節を参照する。

## 再生 sink の自己回復

画面録画ソフト等がシステム音声キャプチャ開始時にオーディオエンドポイントを再構成すると、avply の既存 WASAPI セッションが `AUDCLNT_E_DEVICE_INVALIDATED` で無効になり、再生音声だけが止まる（Aiseesoft Screen Recorder の録画開始で実機再現）。
放置すると sink の `bytesFree()` が恒久 0 となり、overflow guard の 2 秒毎破棄だけが続いて次のファイル切替（`forceReset`）まで無音が継続する。

対策として `AudioWorker::onAudioBuffer` 冒頭で sink の死活をチェックし、不健全なら sink を再生成して自動復帰する。
sink 再生成（`recoverSink`）の契機はこの自己回復と、「出力デバイス切替への追従」節の切替追従の 2 つだ。
検知条件は `AudioSinkHealth.h` の `isSinkUnhealthy` を `SilenceTone` と共用する（sink が null、`StoppedState`、`UnderrunError` 以外のエラーのいずれか）。`UnderrunError` は供給遅延で日常的に発生するため除外する。`AudioWorker` はこれに加えて `m_sinkDev` の喪失も不健全として扱う。再生成時は DSP 段の蓄積サンプル（旧セッション時代の遅延分）と、再生成中に届いたバッファを破棄して現行デコード位置から鳴らし直す。自己回復側の再試行はデバイス完全消失中の空振り連発を避けるため 1 秒間隔に絞る（切替追従側にこの抑制は掛からない）。

## 出力デバイス切替への追従

`QAudioSink` は生成時点のデフォルト出力デバイスを掴んだままで、OS 側でデフォルトを切り替えても追従しない。
そのため `VideoView` が `QMediaDevices::audioOutputsChanged` を購読し、100ms の debounce を挟んで `AudioWorker::switchToDefaultDevice` を QueuedConnection で呼ぶ。
debounce は BT 接続シーケンス中の複数通知を 1 回へ集約する。

再生成の要否は `AudioWorker` 側で判定する。
`createAndStartSink` はデフォルト出力デバイスを明示指定して sink を生成し、その id を `m_sinkDeviceId` へ記録する。
`switchToDefaultDevice` はこの id と現デフォルトを比較し、異なる場合のみ `recoverSink` で作り直す。

- 判定を束縛側へ置くことで、デフォルト以外のデバイス増減による無用な再生成を抑える
- 自己回復が先に新デバイスへ束縛し直した直後の重複再生成も、同じ比較で抑える
- デフォルト出力デバイス不在（空 id）のときは現 sink を維持する
- 切替が捨てるのは sink 内と DSP 段の蓄積分、再生成中に届いたバッファで、再生位置は維持する（sink バッファは 200ms 相当）
- 追従するのは再生 sink だけで、サイレンストーン用 sink は `SilenceTone` が同じシグナルを購読して独立に追従する
