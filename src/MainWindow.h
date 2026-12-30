#pragma once
#include <QMainWindow>
#include <QLabel>
#include <QPushButton>
#include <QIcon>
#include <QTimer>
#include "FfmpegRunner.h"
#include "VideoView.h"
#include "RangeSlider.h"
#include "Encoder.h"
#include "SeekPreview.h"
#include "ThumbnailExtractor.h"
#include "SilenceTone.h"
#include "SubtitleTrack.h"
#include "SubtitleTranscriber.h"
#include "ModelDownloader.h"
#include "ShortcutHelpDialog.h"

class QDragEnterEvent;
class QDropEvent;
class QProcess;
class QAction;
class QContextMenuEvent;

// アプリケーションのメインウィンドウ
// ファイル選択・シーク・開始/終了設定・変換実行を担う
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    // initialPath にパスを渡すと起動完了後にそのファイルを読み込む
    // （Windows の D&D 起動・「送る」・「プログラムを指定して開く」想定）
    explicit MainWindow(const QString& initialPath = QString(), QWidget* parent = nullptr);
    ~MainWindow() override;

    // IPC で他インスタンスから受信したファイルパスを取り込む
    // 受信時はウィンドウを前面化して可視性を確保する。空文字なら前面化のみ
    void loadFileFromIpc(const QString& path);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

    // 右クリックでコンテキストメニューを表示する
    void contextMenuEvent(QContextMenuEvent* event) override;

    // Windows ネイティブメッセージを処理する
    // WM_SIZING でウィンドウドラッグ中の RECT を直接書き換え、リアルタイムにアスペクト比を維持する。
    // RECT（物理 px）と Qt の値（論理 px）を devicePixelRatioF で換算する
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

signals:
    // 起動時の透明化を解除した直後に 1 回だけ emit する
    // 初期ファイルのロードや SilenceTone 開始など、GUI thread を長く塞ぐ初期処理の起点
    void windowRevealed();

private slots:
    void onOpenFile();
    void onSeekSliderChanged(int value);
    void onPlayerPositionChanged(qint64 ms);
    void onSetIn();
    void onSetOut();
    void onStop();
    void onConvertOrCancel();
    void onTrimOrCancel();
    void onCopyFilePath();
    void onEncoderProgress(int pct);
    void onEncoderFinished(bool ok, const QString& outputPath, const QString& err);

    // 同名上書きの退避リネーム直前に path を開いているファイルハンドルを解放する
    // Encoder::releaseFileRequested から direct 接続で同期実行される
    void onEncoderReleaseFile(const QString& path);

    // シークバーのホバー位置を受信して、サムネイル + 時刻のプレビューを表示する
    void onSeekHoverMoved(int x, int sliderValue);

    // マウスがシークバー外に出たときにプレビューを非表示にする
    void onSeekHoverLeft();

private:
    // メディアファイルを実際に読み込む（全ロード経路が合流する唯一の入口）
    // centerOnMonitor=true のときのみモニタ作業領域の中央へウィンドウを移動する
    void loadFile(const QString& path, bool centerOnMonitor = false);

    // ffprobe 完了後の UI 反映処理
    // loadFile の async コールバックから呼び出され、メディア情報のラベル更新・
    // ウィンドウサイズ調整・波形生成キックを担う
    void onProbeFinished(const QString& path, const VideoInfo& info, bool centerOnMonitor);

    // フォルダ内の前後メディアファイルへ切替
    // step は +1（次）/ -1（前）。現在ファイルと同じフォルダを対応拡張子で列挙する。
    // エクスプローラと同じ自然順（数値対応・大文字小文字無視）で並べた隣接ファイルを開く。
    // 端（先頭・末尾）ではラップせず何もしない。未ロード時・現在ファイルが列挙に無い場合も何もしない
    // ffprobe が失敗したファイルも、前後移動の起点になる
    void loadNeighborFile(int step);

    // 拡張子がメディア（動画・音声）として受け付け可能か判定する
    static bool isAcceptedMedia(const QString& path);

    // 拡張子から音声ファイル（mp3/wav/flac/ogg/opus）かを判定する
    // ロード前の初期ウィンドウ構成と、ロード後の isAudioOnly() 判定の両方で使う。
    // 対応音声拡張子は中身に関わらず音声扱いに倒すため、isAudioOnly() の判定第一項として参照する
    static bool isAudioByExtension(const QString& path);

    // 音声のみ扱い（プレビュー領域を省略し変換は libopus のみ）の判定
    // probe 未完了時は false（動画扱い）を返す。VideoInfo を probe 完了前に参照すると
    // 旧情報を流用してフリッカ要因になるため m_info.valid をガードに使う。
    // 対応音声拡張子（mp3/wav/flac/ogg/opus）は中身に関わらず拡張子で音声側へ倒す。
    // 動画拡張子（mp4/mkv/mov/avi/webm）は中身が音声のみのコンテナ（例：mkv 内音声のみ）
    // にも追従できるよう ffprobe 結果を見る
    bool isAudioOnly() const {
        return m_info.valid
            && (isAudioByExtension(m_filePath)
                || m_info.codec.isEmpty()
                || m_info.width <= 0);
    }

    // UI 有効/無効を切り替える（変換・トリムの実行中とファイル読込中は無効化）
    void setUiEnabled(bool enabled);

    // トリムが意味を持つか（実効範囲が動画全長と異なるか）を判定する
    bool isTrimMeaningful() const;

    // ffmpeg 実行ファイルが利用可能か
    // パス未設定と実体消失の双方を都度判定する（起動後の削除・移動にも追従するため状態を持たない）
    bool isFfmpegAvailable() const;

    // ロード失敗をユーザへ通知する
    // 再生をクリアした上で showPlaybackError のダイアログを出す
    void showLoadError(const QString& message);

    // 再生を止めずに、ファイルの切り替えを抑止してエラーのダイアログを出す
    void showPlaybackError(const QString& message);

    // 実行中の操作種別。None ならアイドル
    enum class Operation { None, Convert, Trim };

    // 変換・トリム共通の起動/中止ハンドラ
    void startOrCancel(EncodeMode mode);

    // 実行状態に応じて UI をまとめて切り替える
    void setRunning(Operation op);

    // 区間マーカーをスライダーに反映する
    void updateRangeMarkers();

    // スライダー値を秒数に変換する
    double sliderToSec(int value) const;

    // 秒数を HH:MM:SS 形式の文字列に変換する
    static QString formatSec(double sec);

    // 起動時の透明化を解除する（冪等）
    // VideoView の初回フレーム通知とタイムアウトの両方から呼ばれる
    void restoreWindowOpacity();

    // ffmpeg パスの妥当性を検査し、不正なら警告ダイアログを 1 回出す
    void validateFfmpegPath();

    // 音声波形 PNG の生成を非同期で起動する
    // キャッシュヒット時は ffmpeg を起動せず即時シークバーへ反映する
    void startWaveformGeneration(const QString& inputPath);

    // 入力ファイルパス + mtime をキーにした波形 PNG キャッシュパスを返す
    QString waveformCachePath(const QString& inputPath) const;

    // 実行中の波形生成プロセスを停止し m_waveformProc を解放する
    // disconnect → kill → 短時間 waitForFinished → setParent(nullptr) → 破棄予約
    // （Ffmpeg::deleteWhenFinished）の順で解放する。kill した中途生成 PNG は QFile::remove で
    // 削除し、次回起動時に破損キャッシュをヒットさせない
    void stopWaveformProcess();

    // 前ファイル由来の UI と非同期生成を一掃する
    // loadFile 冒頭から呼ぶ。ffprobe 完了までは新ファイルの情報が何も無いため、
    // この時点で消さないと probe 完了まで前ファイルの波形・マーカー・ラベルが残り続ける
    void clearFileDependentUi();

    // カーソルキーとホイールによる相対シーク（delta > 0 で早送り、< 0 で巻き戻し）
    // 末尾で止まっているときの前方シークは何もしない（末尾自動一時停止フラグを落とさないため）
    void seekRelative(int deltaMs);

    // 1 フレームステップ（dir は +1 で次フレーム、-1 で前フレーム）
    // 再生中なら先に一時停止してから移動する。フレームレート不明（音声のみ等）と、
    // 移動先が先頭より前・末尾以降になる場合は何もしない
    void stepFrame(int dir);

    // 再生速度を相対変更してステータス表示を更新する（delta は 0.05 単位想定）
    void changePlaybackRate(qreal delta);

    // 再生速度ラベルの表示を現在値で更新する
    void updateSpeedDisplay();

    // 音量を相対変更してラベル表示と VideoView へ反映する（delta は 0.05 単位想定）
    void changeVolume(qreal delta);

    // ホイール入力を修飾子に応じてシーク／音量／再生速度に振り分ける
    // VideoView と RangeSlider の両 wheelScrolled 経路で共通使用する。
    // Ctrl 優先 → Shift → 修飾子なしシークの順。変換・トリム実行中はすべて抑止
    void handleWheelInput(bool forward, bool shift, bool ctrl);

    // 音量ラベルの表示を現在値で更新する
    void updateVolumeDisplay();

    // 「開く...」ダイアログの初期ディレクトリを返す
    // 現在ファイル（ffprobe が失敗したものを含む）があれば同じフォルダ、なければ %USERPROFILE%
    QString openDialogStartDir() const;

    // アプリケーション全体のキー入力を捕捉して再生・シーク・トリム区間・ファイル切替の各操作に変換する
    bool eventFilter(QObject* watched, QEvent* event) override;

    // メニューから操作する設定の即時反映用ハンドラ
    void onToggleTopmost(bool checked);
    void onToggleSingleInstance(bool checked);
    void onTogglePriority(bool checked);

    // 音声強調の ON/OFF をトグルする
    // C キー押下とメニュー項目から呼ぶ。AudioWorker への反映とラベル更新をまとめて行う。
    // 永続化はしない（起動時は常に OFF。インスタンス生存中はファイル切替をまたいで保持）
    void toggleSpeechEnhance();

    // 音声強調ラベルの表示を現在の状態に応じて更新する
    // 常時表示で「Clarity:ON/OFF」を表示する。メニュー項目のチェック状態も同期する
    void updateSpeechEnhanceDisplay();

    // 字幕の ON/OFF をトグルする
    // S キー押下とメニュー項目から呼ぶ。ON でモデルが未取得なら、確認の上でダウンロードを
    // 開始し、完了後に生成へ進む。
    // 永続化はしない（起動時は常に OFF。インスタンス生存中はファイル切替をまたいで保持）
    void toggleSubtitle();

    // モデルの実体を確かめ、無ければ取得を始める
    // 戻り値はモデルの実体があるときだけ true。パス指定のモデルに実体が無い場合（m_subtitleFailed を
    // 立てる）、ダウンロード中の再入、利用者がダイアログで取得を断った場合（m_subtitleFailed を
    // 落とす）、取得を開始した場合はいずれも false。取得完了後の生成はコンストラクタで接続した
    // ModelDownloader::finished のハンドラが進める。呼び出し側は ModelDownloader::isRunning と m_subtitleFailed で false の理由を
    // 見分け、字幕を OFF へ戻すか ERR 表示にするかを決める
    bool ensureSubtitleModel();

    // 現在のファイルの字幕生成を開始する
    // 字幕 OFF・未ロード・音声のみ・音声ストリーム無しのいずれかなら何もしない。
    // ffmpeg 不在、またはモデル取得中でないのにモデルの実体が無いときは失敗状態（ERR 表示）にする。
    // モデル取得中は失敗にせず見送り、取得完了のハンドラが改めて呼ぶ。表示の更新は呼び出し元が行う。
    // ファイル切替と ON 切替の両方から呼ぶ
    void startSubtitleTranscription();

    // 字幕生成を止め、蓄積したキューとオーバーレイ表示を消す
    void stopSubtitleTranscription();

    // 字幕ラベルの表示を現在の状態に応じて更新する
    // 常時表示で「Subtitle:ON/OFF/N/A/ERR/DL NN%/NN%」を表示する。モデル取得中は DL に続けて
    // その完了率、認識中は認識の完了率、完了で ON、失敗で ERR。
    // N/A は ON だが現在のファイルが音声のみ・音声ストリーム無しで字幕を出せない状態。
    // メニュー項目のチェック状態も同期する
    void updateSubtitleDisplay();

    // 再生位置 ms の字幕テキストをオーバーレイへ反映する（同じテキストなら何もしない）
    void updateSubtitleOverlay(qint64 ms);

    // g キー押下時のトグル動作
    // 1 回目で再生速度/音量/音声強調を全て「中立値」へ揃え、
    // 2 回目で速度・音量を起動時に読み込んだ TOML 値へ復元する（音声強調は両回とも OFF）
    void toggleGReset();

    // 再生速度・音量を一括適用し、音声強調は常に OFF へ倒す
    // toggleGReset 専用の内部ヘルパで、m_gResetActive フラグは操作しない（呼び出し側で管理）。
    // 音声強調は永続化しない仕様のため、中立値復元・起動時値復元のいずれでも OFF が正となる
    void applyPlaybackState(qreal rate, qreal vol);

    // 最大化を解いたときに戻る位置の維持
    void keepRestorePosition();

    // 再生状態に応じてウィンドウの最前面表示を切り替える
    // Settings::topmostWhilePlaying が true かつ playing なら topmost、それ以外は解除
    void applyTopmostState();

    // メニューアクションの enabled 状態を現在の文脈に合わせて更新する
    void updateMenuActionEnabled();

    // 指定した画面座標にコンテキストメニューを表示する
    // contextMenuEvent と VideoView 経由のシグナルから共通で呼び出す
    void showContextMenuAt(const QPoint& globalPos);

    // キー・マウス操作一覧ダイアログの表示
    // 初回に生成して以後は使い回す。非モーダルのため再生は止まらない。
    // 表示中もアプリ全体のイベントフィルタが効くため、再生操作キーはそのまま使える。
    // 表示中の再呼び出しは前面化だけ行う
    void showShortcutHelp();

    // シーク要求（シークバー、キー、ホイール、コマ送り）の受け口
    // 最新値だけを保留し、発行条件を満たしていれば即時に発行する
    void requestSeek(qint64 ms);
    // シークを即時発行し、最小間隔タイマとフレーム待ちを開始する
    // 末尾で自動停止した後の、末尾以降へのシークは破棄する
    void issueSeek(qint64 ms);
    // 保留中のシーク要求があり、最小間隔の満了とフレーム到達の両方を満たしていれば発行する
    void flushPendingSeek();
    // 保留中のシーク要求があれば、間隔とフレーム到達を待たずに発行する
    // 再生を再開する操作の直前に呼び、古い位置の音声が鳴るのを防ぐ。togglePlayback は一時停止の直後にも呼ぶ
    void issuePendingSeekNow();
    // 再生と一時停止の切り替え。末尾へシークして止まっているときは先頭から再生する。
    // 再生中は一時停止してから、保留中のシークを発行する
    void togglePlayback();
    // 相対シークの起点位置（ms）。保留中のシーク要求があればその目標、無ければ再生位置を返す
    qint64 seekBasePosition() const;
    // 区間の端に使う現在位置（秒）
    double rangePointSec() const;

    // 現在のシークスライダー位置から SeekPreview の表示位置を更新する
    void updateSeekPreviewPosition(int x);

    // 現在の m_hoverPendingSec を対象にサムネイル抽出を要求する
    // 完了 callback 内で最新ホバー位置が遷移していたら自分自身を再呼び出しして連鎖追従する
    void requestHoverThumbnail();

    // 動画情報
    QString   m_filePath;
    VideoInfo m_info;
    double    m_inSec  = 0.0;
    double    m_outSec = 0.0;
    bool      m_inSet  = false;
    bool      m_outSet = false;

    // 設定
    QString m_ffmpegPath;
    int     m_seekLeftMs       = 5000;
    int     m_seekRightMs      = 5000;
    int     m_seekShiftLeftMs  = 20000;
    int     m_seekShiftRightMs = 20000;
    int     m_seekWheelForwardMs = 5000;
    int     m_seekWheelBackMs    = 5000;

    // 動画読込時の初期ウィンドウサイズ上限のモニタ比率（avply.toml の [window].initial_screen_ratio）
    double m_initialScreenRatio = 0.7;

    // 現在の再生速度（1.0 = 等速）
    qreal m_playbackRate = 1.0;

    // 現在の再生音量（0.0〜1.0）
    qreal m_volume = 1.0;

    // 現在の音声強調 ON/OFF
    // 永続化しないためインスタンス生存中のみ保持する（起動時は常に OFF）
    bool m_speechEnhanceEnabled = false;

    // 現在の字幕 ON/OFF
    // 永続化しないためインスタンス生存中のみ保持する（起動時は常に OFF）
    bool m_subtitleEnabled = false;

    // 字幕生成の設定（avply.toml の [subtitle]）と SRT キャッシュの置き場
    // m_modelPath は解決済みの絶対パス。m_modelUrl は自動ダウンロード先で、
    // 設定でモデルをパス指定した場合は空（自動取得しない印）
    QString m_modelPath;
    QString m_modelUrl;
    QString m_subtitleLanguage;
    QString m_subtitlePrompt;
    QString m_subtitleCacheDir;

    // 現在のファイルの字幕。生成中は cueAdded のたびに増える
    SubtitleTrack m_subtitles;

    // オーバーレイに出している字幕テキスト。positionChanged ごとの再設定を避ける
    QString m_subtitleShown;

    // 字幕生成の進捗（%）。-1 は生成を走らせていない状態（未ロード等）で、
    // 0〜99 は生成中、100 は完了。認識エンジンの進捗通知をそのまま入れる
    int m_subtitlePercent = -1;

    // 字幕を出せない失敗状態（ERR 表示）。生成の失敗のほか、モデルの取得失敗、
    // 取得中でないときのモデル不在、ffmpeg 不在でも立てる。stop で false に戻す
    bool m_subtitleFailed = false;

    // モデル取得の進捗（%）。-1 は取得していない状態で、0〜100 が取得中
    int m_modelDownloadPercent = -1;

    // g キーで参照する起動時デフォルト値のスナップショット
    // TOML から初回読込した値をコンストラクタで保存する
    qreal m_initialPlaybackRate   = 1.0;
    qreal m_initialVolume         = 1.0;

    // g キーによる「全リセット状態」フラグ
    // true の間に手動で速度/音量/音声強調のいずれかが変わると自動で false に戻り、
    // 次の g キー押下は再び「全リセット」として動作する
    bool  m_gResetActive = false;

    // ウィンドウのアスペクト比連動用状態
    // m_videoAspect は WM_SIZING 中に参照する動画の基準比率（動画未読込時は 16:9）
    // m_lowerUiH は下部 UI（seekRow + statusBar + 余白）の自然高合計
    double m_videoAspect            = 16.0 / 9.0;
    int    m_lowerUiH               = 0;

    // ウィジェット
    VideoView*    m_videoView;
    QPushButton*  m_playPauseBtn;
    QPushButton*  m_stopBtn;

    // 再生状態切替で頻繁に差し替えるアイコンはコンストラクタで一度だけ生成して保持する
    QIcon m_iconPlay;
    QIcon m_iconPause;
    QLabel*       m_posLabel;
    QLabel*       m_speedLabel;
    QLabel*       m_volumeLabel;
    QLabel*       m_speechEnhanceLabel;
    QLabel*       m_subtitleLabel;
    RangeSlider*  m_seekSlider;
    QPushButton*  m_setInBtn;
    QPushButton*  m_setOutBtn;
    QPushButton*  m_trimBtn;
    QLabel*       m_videoInfoLabel;
    QLabel*       m_outputLabel;

    // コンテキストメニュー（右クリック）の各項目
    // 「変換」は実行中に「中止」表記へ切り替え、「トリム」はメインの m_trimBtn と同期する
    QAction*      m_actOpen          = nullptr;
    QAction*      m_actCopyPath      = nullptr;
    // キー・マウス操作一覧ダイアログを開く。? キーと同じ処理を呼ぶ。常に有効
    QAction*      m_actShortcutHelp  = nullptr;
    // キー・マウス操作一覧。初回表示時に生成して以後使い回す
    ShortcutHelpDialog* m_shortcutHelp = nullptr;
    QAction*      m_actConvert       = nullptr;
    QAction*      m_actTrim          = nullptr;
    QAction*      m_actTopmost       = nullptr;
    QAction*      m_actSingleInst    = nullptr;
    QAction*      m_actPriority      = nullptr;
    // 音声強調・字幕の ON/OFF（チェック付き）。キー操作と同じトグル関数を呼ぶ。
    // チェック状態は各 update*Display が実態へ同期する（triggered 接続のため同期で再発火しない）
    QAction*      m_actClarity       = nullptr;
    QAction*      m_actSubtitle      = nullptr;

    // 現在の再生状態（applyTopmostState で参照）
    bool m_isPlaying = false;

    // シークバードラッグ開始時点の再生状態
    // ドラッグ終了時の再生再開可否判定に使う（開始前に停止していたら再開しない）
    bool m_wasPlayingBeforeDrag = false;

    Encoder* m_encoder = nullptr;

    // 同名上書きのためにプレイヤー等のファイルハンドルを解放済みかのフラグ
    // onEncoderReleaseFile で立て、onEncoderFinished で落とす。
    // 退避リネーム失敗等で置換に至らなかったとき、解放したファイルを開き直す判定に使う
    bool m_fileReleasedForOverwrite = false;

    // 実行中の波形生成プロセス。新規ファイル読込時に kill して入れ替える
    QProcess* m_waveformProc = nullptr;

    // 実行中の ffprobe プロセス。新規ファイル読込時に kill して旧結果を破棄する
    QProcess* m_probeProc = nullptr;

    // loadFile の世代番号（呼び出しごとに加算）
    // 追い越された古いロードの probe コールバックを無視するために使う。起動失敗の通知は
    // QueuedConnection で遅れて届き、loadFile の旧 probe 破棄では止まらないためだ
    // 0 は一度もロードしていない状態で、起動時の初期ファイルが先着のロードを上書きしない判定にも使う
    quint64 m_loadGeneration = 0;

    // 現在生成中プロセスの出力先 PNG パス。kill 時に部分書き込みファイルを削除するため保持する
    QString m_waveformProcOutPath;

    // シークバーホバープレビュー
    SeekPreview*        m_seekPreview    = nullptr;
    ThumbnailExtractor* m_thumbExtractor = nullptr;

    // 最新の量子化済みホバー秒数（-1 = 未設定。シークバー外・ファイル未読込の初期状態）
    int    m_hoverPendingSec = -1;
    int    m_hoverLastX      = 0;

    // 実行中の操作種別。None ならアイドル
    Operation m_runningOp = Operation::None;

    // 再生エラーのダイアログ表示中の loadFile 再入抑止フラグ（showPlaybackError の全経路が対象）
    // QMessageBox::critical のネストイベントループ中に D&D 等で loadFile が呼ばれても無視する
    bool m_loadInhibited = false;

    // シーク要求のスロットル（シークバーのドラッグ、キーの長押し、ホイールの連続入力を間引く）
    // 次のシークは、最小間隔 m_seekTimer の満了と、直前シークの映像フレーム到達の両方を待って発行する。
    // フレームが届かない場合（映像の終端の直前へのシーク等）は m_seekFrameTimeout で待ちを打ち切る
    // 再生を再開する操作では、待たずに最終値を発行する（issuePendingSeekNow）
    QTimer  m_seekTimer;
    QTimer  m_seekFrameTimeout;
    QTimer  m_endReachTimeout;
    qint64  m_pendingSeekMs = -1;
    bool    m_seekAwaitingFrame = false;
    bool    m_soughtToEnd = false;

    // BT ヘッドセットのアイドル復帰時プチノイズ抑制用の常時不可聴トーン出力
    // QMediaPlayer とは独立した QAudioSink で 1kHz / 約 -80dBFS を流し続け、
    // 出力デバイスが省電力状態に落ちて再エンゲージするときの音切れを防ぐ
    SilenceTone* m_silenceTone = nullptr;

    // 字幕生成（ffmpeg 抽出 → 組み込み whisper.cpp）とキャッシュを担う
    SubtitleTranscriber* m_subtitleTranscriber = nullptr;

    // 字幕モデルのダウンローダ
    ModelDownloader* m_modelDownloader = nullptr;
};
