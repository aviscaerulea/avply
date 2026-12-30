#include "MainWindow.h"
#include "Config.h"
#include "OutputNamer.h"
#include "Settings.h"
#include "StartupTrace.h"
#include <QApplication>
#include <QClipboard>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QMessageBox>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QUrl>
#include <QSignalBlocker>
#include <QTimer>
#include <QStatusBar>
#include <QKeyEvent>
#include <QGuiApplication>
#include <QScreen>
#include <QStyle>
#include <QIcon>
#include <QPixmap>
#include <QFont>
#include <QProcess>
#include <QStandardPaths>
#include <QDateTime>
#include <QCryptographicHash>
#include <QAction>
#include <QMenu>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QWindow>
#include <QThreadPool>
#include <QCollator>
#include <algorithm>
#include <cmath>

// WM_SIZING / WMSZ_* 定数のため Windows API ヘッダを取り込む
// NOMINMAX を先に定義しないと windows.h の min / max マクロが std::min / std::max と衝突する
#define NOMINMAX
#include <windows.h>

// シークスライダーの分解能
// 0〜10000 の固定分解能だ（duration の 0.01% 刻み）。
// 短尺ではフレーム未満の精度、長尺（30fps で約 5.5 分超）では 1 目盛が複数フレームに相当する。
// シークバーの表示とマウスでのシークに使う刻みで、区間の端は再生位置（ms）から求める
static constexpr int kSliderMax = 10000;

// 再生速度の増減刻み（Ctrl+↑ / Ctrl+↓ キー、Ctrl + ホイール）
static constexpr qreal kPlaybackRateStep = 0.05;
// 音量の増減刻み（↑ / ↓ キー、Shift + ホイール）
static constexpr qreal kVolumeStep = 0.05;
// 再生速度の下限（これ以下は音声の時間伸張が破綻するため許可しない）
static constexpr qreal kPlaybackRateMin = 0.05;
// 再生速度の上限（これ以上は音声が判別できず実用に耐えないため許可しない）
// toml の [playback].speed も Config.cpp の clampConfig が同じ 4.0 で丸める
static constexpr qreal kPlaybackRateMax = 4.0;

// キー入力の修飾子判定に用いるマスク集合
// Shift / Ctrl / Alt / Meta だけを見る。KeypadModifier はテンキー押下で付与される
// 意味的に中立な修飾子のため除外し、テンキーの ↑ / ↓ もメインキーと同じ動作で扱う
static constexpr Qt::KeyboardModifiers kModifierMask =
    Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier;

// 起動時の初期ウィンドウサイズ（最小サイズも兼ねる）
// 動画ロード後に動画サイズへリサイズするまでの暫定表示用
static constexpr int kInitialWindowW = 500;
static constexpr int kInitialWindowH = 375;

// 起動時の透明化を強制解除するまでの猶予（ms）
// QQuickView の初回フレームが来ない異常時（RHI 初期化失敗など）にウィンドウが
// 不可視のまま残るのを防ぐ。初回フレームが単に遅いだけの環境でも発火し、その場合は
// 白いサーフェスが見える。不可視のまま残るより白が見えるほうを優先する判断だ。
// 実測（Qt 6.10 / D3D11）の初回フレームはコールド起動でも約 240ms で、1 秒は十分な余裕
static constexpr int kOpacityRestoreTimeoutMs = 1000;

// 音声波形 PNG の生成サイズ
// シークバーはウィンドウ幅に追従する。物理幅が 2048px を超えるとき（例：幅 2560px の画面での最大化）は拡大描画になる。
// 高さ 48px はトラック高 28px への縮小描画でも詳細が潰れない解像度
static constexpr int kWaveformW = 2048;
static constexpr int kWaveformH = 48;

namespace {

// ステータスバーラベル先頭の絵文字プレフィックス
// 🎬 = 再生速度、🔊 = 音量。MSVC の文字リテラル経路を避けるため UTF-8 バイト列で直書きする
// 表示ラベルには Segoe UI Emoji を明示する。設定箇所はコンストラクタのラベル生成部を参照
const QString kSpeedPrefix     = QString::fromUtf8("  \xf0\x9f\x8e\xac ");
const QString kVolumePrefix    = QString::fromUtf8("  \xf0\x9f\x94\x8a ");
// ステータスバー常時表示ラベルのプレフィックス
// 後ろに "ON" / "OFF" を連結して表示する
const QString kSpeechEnhancePrefix = "  Clarity:";
const QString kSubtitlePrefix      = "  Subtitle:";

// メニューの角丸抑制スタイル
// Windows 11 ネイティブ装飾の強い角丸を抑え、ほぼ角張った見た目にする。
// コンテキストメニューとその設定サブメニューの両方へ適用する
const QString kMenuStyle = QStringLiteral("QMenu { border-radius: 2px; }");

// 受け入れ可能なメディア拡張子（小文字、ドットなし）
// QFileDialog のフィルタ生成・D&D 判定・音声/動画振り分けで共通使用する
const QStringList kVideoExts = { "mp4", "mkv", "mov", "avi", "webm" };
const QStringList kAudioExts = { "mp3", "wav", "flac", "ogg", "opus" };

// QFileDialog のフィルタ文字列を生成する
// "*.mp4 *.mkv ..." 形式のスペース区切り
QString dialogFilterFromExts()
{
    QStringList globs;
    for (const QString& e : kVideoExts) globs << ("*." + e);
    for (const QString& e : kAudioExts) globs << ("*." + e);
    return globs.join(' ');
}

// 古い波形キャッシュ PNG を削除する
// mtime キーで命名済みのため、ユーザがソースを更新すると古い PNG が残り続ける。
// 60 日 atime/mtime しきい値で削除する（再生頻度の低いファイル分のみ自動清掃）。
// 起動時に QThreadPool 経由でワーカースレッドから呼び出す（UI スレッドの I/O ブロックを避けるため）
void purgeOldWaveformCache()
{
    const QString tmpDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    QDir dir(tmpDir);
    if (!dir.exists()) return;
    const QDateTime threshold = QDateTime::currentDateTime().addDays(-60);
    const QFileInfoList entries = dir.entryInfoList(
        { "avply_wave_*.png" }, QDir::Files);
    for (const QFileInfo& fi : entries) {
        // 最後アクセス時刻が取れる環境では atime、取れなければ mtime を見る
        const QDateTime ref = fi.lastRead().isValid() && !fi.lastRead().isNull()
                              ? fi.lastRead() : fi.lastModified();
        if (ref < threshold) {
            QFile::remove(fi.absoluteFilePath());
        }
    }
}

} // namespace

MainWindow::MainWindow(const QString& initialPath, QWidget* parent)
    : QMainWindow(parent)
{
    StartupTrace::mark("mainwindow_ctor_begin");
    setWindowTitle("avply");
    setAcceptDrops(true);

    // リサイズで露出した領域の未描画ギャップを軽減する
    // 新たに露出した領域がパレット既定色で即時クリアされ、「外枠だけ新サイズ・内側未描画」の
    // 描画追従ラグによる隙間が見えにくくなる
    setAutoFillBackground(true);

    // --- 動画プレビュー（クリックで再生/停止トグル、D&D でファイル読み込み） ---
    m_videoView = new VideoView;
    // QML コンパイル + audio thread 起動 + QMediaPlayer 生成の合計コスト
    StartupTrace::mark("videoview_ready");
    connect(m_videoView, &VideoView::positionChanged,
            this, &MainWindow::onPlayerPositionChanged);
    connect(m_videoView, &VideoView::fileDropped,
            this, [this](const QString& path) {
        if (m_runningOp == Operation::None && isAcceptedMedia(path)) loadFile(path);
    });
    connect(m_videoView, &VideoView::wheelScrolled,
            this, &MainWindow::handleWheelInput);
    connect(m_videoView, &VideoView::playToggleRequested, this, &MainWindow::togglePlayback);
    // QMediaPlayer のロード失敗（InvalidMedia）をユーザへ通知する
    // ffprobe は成功するが Qt backend がデコードできないケース（コーデック非対応等）で発火する
    connect(m_videoView, &VideoView::loadFailed,
            this, [this](const QString& error) {
        showLoadError("メディアを再生できませんでした：\n" + error);
    });
    // シグナルは QMediaPlayer::play() の中から届くため、ダイアログのイベントループを
    // その中で回さないよう QueuedConnection で受ける
    connect(m_videoView, &VideoView::trackUnplayable,
            this, [this](const QString& error) {
        showPlaybackError("対応していない形式のため、映像か音声を再生できませんでした：\n" + error);
    }, Qt::QueuedConnection);
    // QQuickView はネイティブ子ウィンドウのため右クリックが MainWindow へ伝搬しない。
    // VideoView から転送されたシグナルでメニューを表示する
    connect(m_videoView, &VideoView::contextMenuRequested,
            this, &MainWindow::showContextMenuAt);

    // --- 再生位置ラベル（ステータスバー右端に配置） ---
    // 先頭 2 半角スペースは項目間の区切りとして機能する
    m_posLabel = new QLabel("  --:--:-- / --:--:--");

    // --- 再生速度ラベル（ステータスバー右端、再生位置の右に配置） ---
    // 先頭の 🎬（カチンコ）はラベル種別の視覚的区別のため付与する
    m_speedLabel = new QLabel(kSpeedPrefix + "x1.00");
    // 絵文字を持つフォントを明示し、初回描画時のフォールバック検索（Segoe UI に無い字形を
    // 代替フォント群から順に探す処理）を避ける。この検索が起動時に約 300ms かかっていた（実測）。
    // family だけ差し替え、サイズは既定フォントに揃える
    QFont emojiFont = m_speedLabel->font();
    emojiFont.setFamily("Segoe UI Emoji");
    m_speedLabel->setFont(emojiFont);

    // --- 音量ラベル（再生速度の右に配置） ---
    // 初期値は avply.toml の [audio].volume から取得し、カーソルキー（上下）と Shift+ホイールで動的に変更する
    // 先頭の 🔊 はラベル種別の視覚的区別のため付与する
    m_volumeLabel = new QLabel(kVolumePrefix + "100%");
    m_volumeLabel->setFont(emojiFont);

    // --- 音声強調ラベル（常時表示。ON/OFF） ---
    m_speechEnhanceLabel = new QLabel(kSpeechEnhancePrefix + "OFF");

    // --- 字幕ラベル（常時表示。ON/OFF/N/A/ERR/完了率） ---
    m_subtitleLabel = new QLabel(kSubtitlePrefix + "OFF");

    // --- シークスライダー ---
    m_seekSlider = new RangeSlider(Qt::Horizontal);
    m_seekSlider->setRange(0, kSliderMax);
    m_seekSlider->setEnabled(false);
    // valueChanged を使うことでクリックジャンプの位置も拾える
    connect(m_seekSlider, &QSlider::valueChanged,
            this, &MainWindow::onSeekSliderChanged);
    connect(m_seekSlider, &RangeSlider::wheelScrolled,
            this, &MainWindow::handleWheelInput);

    // シークバードラッグ中は再生を一時停止し、離したら元の再生状態へ復帰する
    // ドラッグ開始前から一時停止していた場合と、末尾で自動停止した場合は、離しても停止を維持する
    connect(m_seekSlider, &RangeSlider::dragStarted, this, [this]() {
        m_wasPlayingBeforeDrag = m_videoView->isPlaying();
        if (m_wasPlayingBeforeDrag) m_videoView->pause();
    });
    connect(m_seekSlider, &RangeSlider::dragEnded, this, [this]() {
        if (m_wasPlayingBeforeDrag) {
            issuePendingSeekNow();
            if (!m_videoView->isPausedAtEnd()) m_videoView->play();
        }
    });

    // --- シークバーホバープレビュー（MPC-HC 風） ---
    m_seekPreview    = new SeekPreview(this);
    m_thumbExtractor = new ThumbnailExtractor(this);
    StartupTrace::mark("widgets_ready");

    connect(m_seekSlider, &RangeSlider::hoverMoved,
            this, &MainWindow::onSeekHoverMoved);
    connect(m_seekSlider, &RangeSlider::hoverLeft,
            this, &MainWindow::onSeekHoverLeft);

    // アイコン式ボタン共通スタイル
    // 外枠と内側パディングを消し、ホバー時のみ薄いグレーで反応を示す
    // padding: 0 を入れないとテキストボタン（【】）でホバー範囲が縦に膨らみ、
    // アイコンボタン（再生・停止）と見た目のサイズが揃わない
    const QString iconBtnStyle =
        "QPushButton { border: none; padding: 0; }"
        "QPushButton:hover { background-color: rgba(255, 255, 255, 30); }";
    // アイコン式ボタンの基準サイズ（再生・停止・トリムの正方形 3 ボタンへ適用し、【】は高さのみ揃える）
    // 【】テキストの見た目に揃うようコンパクトにし、アイコンも一回り小さくする
    const QSize iconBtnSize(28, 28);
    const QSize iconImgSize(18, 18);

    // --- 再生/一時停止ボタン（シークバー左、再生状態の視認も兼ねる） ---
    // PNG アイコンを使用する
    m_iconPlay  = QIcon(":/icons/play.png");
    m_iconPause = QIcon(":/icons/pause.png");
    StartupTrace::mark("icons_loaded");
    m_playPauseBtn = new QPushButton;
    m_playPauseBtn->setIcon(m_iconPlay);
    m_playPauseBtn->setIconSize(iconImgSize);
    connect(m_playPauseBtn, &QPushButton::clicked, this, [this]() {
        if (m_info.valid) togglePlayback();
    });
    connect(m_videoView, &VideoView::playbackStateChanged,
            this, [this](bool playing) {
        m_playPauseBtn->setIcon(playing ? m_iconPause : m_iconPlay);
        m_isPlaying = playing;
        if (playing) m_soughtToEnd = false;
        applyTopmostState();
    });

    // --- 停止ボタン（シーク位置を 0 に戻し、開始/終了マーカーをクリアする） ---
    m_stopBtn = new QPushButton;
    m_stopBtn->setIcon(QIcon(":/icons/stop.png"));
    m_stopBtn->setIconSize(iconImgSize);
    connect(m_stopBtn, &QPushButton::clicked, this, &MainWindow::onStop);

    // --- 開始/終了 設定ボタン（再生/停止と同じアイコン式スタイルに揃える） ---
    // [ / ] キーでも操作できるようキーボードショートカットを割り当てる
    m_setInBtn  = new QPushButton("【");
    m_setOutBtn = new QPushButton("】");
    m_setInBtn ->setShortcut(QKeySequence(Qt::Key_BracketLeft));
    m_setOutBtn->setShortcut(QKeySequence(Qt::Key_BracketRight));
    connect(m_setInBtn,  &QPushButton::clicked, this, &MainWindow::onSetIn);
    connect(m_setOutBtn, &QPushButton::clicked, this, &MainWindow::onSetOut);

    // --- トリムボタン（シークバー行の右側、他アイコンボタンと同サイズに揃える） ---
    // 「変換」はコンテキストメニュー側に移行済み
    // Segoe UI Symbol を明示することで Segoe UI Emoji へのフォールバック（カラー絵文字化）を回避し
    // 他の PNG アイコンと同トーンの線画モノクロで表示する
    m_trimBtn = new QPushButton(QString::fromUtf8(u8"✂"));
    QFont trimFont("Segoe UI Symbol");
    trimFont.setPixelSize(16);
    m_trimBtn->setFont(trimFont);
    StartupTrace::mark("trim_font_set");
    m_trimBtn->setToolTip("トリム");
    connect(m_trimBtn, &QPushButton::clicked, this, &MainWindow::onTrimOrCancel);

    // 3 つの正方形アイコンボタンに共通スタイルとサイズを一括適用する
    // 28x28 でシークバー上段トラック高（RangeSlider::kTrackH）と縦中心を合わせる
    for (QPushButton* b : { m_playPauseBtn, m_stopBtn, m_trimBtn }) {
        b->setStyleSheet(iconBtnStyle);
        b->setFixedSize(iconBtnSize);
        b->setEnabled(false);
    }
    // 【】は横幅を正方形の半分にしてシークバーへの密着感を出す（縦は揃える）
    const QSize bracketBtnSize(iconBtnSize.width() / 2, iconBtnSize.height());
    for (QPushButton* b : { m_setInBtn, m_setOutBtn }) {
        b->setStyleSheet(iconBtnStyle);
        b->setFixedSize(bracketBtnSize);
        b->setEnabled(false);
    }

    // 左側アイコン群を内側レイアウトでまとめ、ボタン同士をピッタリ隣接させる
    auto* leftIconRow = new QHBoxLayout;
    leftIconRow->setSpacing(0);
    leftIconRow->setContentsMargins(0, 0, 0, 0);
    leftIconRow->addWidget(m_playPauseBtn);
    leftIconRow->addWidget(m_stopBtn);
    leftIconRow->addWidget(m_setInBtn);

    // 行内要素を上端で揃える
    // 左側アイコンボタン高がスライダー上段トラック高（RangeSlider::kTrackH）と一致する前提で、
    // 波形中心とボタン中心が揃う。下段の区間バー（kRangeBarH）はボタン下に張り出して描画される
    auto* seekRow = new QHBoxLayout;
    seekRow->setSpacing(0);
    seekRow->addLayout(leftIconRow);
    seekRow->setAlignment(leftIconRow, Qt::AlignTop);
    seekRow->addWidget(m_seekSlider, 1, Qt::AlignTop);
    seekRow->addWidget(m_setOutBtn,  0, Qt::AlignTop);
    seekRow->addWidget(m_trimBtn,    0, Qt::AlignTop);

    // --- 動画情報ラベル（ステータスバー左端、解像度・動画形式・音声形式） ---
    m_videoInfoLabel = new QLabel;
    m_videoInfoLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    // Qt は幅が足りないと情報欄と一緒に再生位置も縮めるため、情報欄だけを先に縮める
    m_videoInfoLabel->setMinimumWidth(1);

    // --- 出力ファイルラベル（ステータスバー、動画情報の右） ---
    m_outputLabel = new QLabel;
    m_outputLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    // --- メインレイアウト ---
    auto* central = new QWidget;
    auto* main    = new QVBoxLayout(central);
    main->setSpacing(8);
    // bottom はわずかな余白だけ残して開始/終了行とステータスバーの間隔を詰める
    main->setContentsMargins(12, 12, 12, 2);
    // 余剰スペースを全てプレビューに割り当ててウィンドウリサイズに追従させる
    main->addWidget(m_videoView, 1);
    main->addLayout(seekRow);

    setCentralWidget(central);

    // --- ステータスバー：左から動画情報・出力状況、右に再生位置・再生速度・音量・音声強調・字幕 ---
    // 項目間の縦罫線を非表示にして、ラベル先頭の半角スペースのみで間隔を作る
    statusBar()->setStyleSheet("QStatusBar::item { border: none; }");
    StartupTrace::mark("statusbar_created");
    statusBar()->addWidget(m_videoInfoLabel);
    statusBar()->addWidget(m_outputLabel, 1);
    statusBar()->addPermanentWidget(m_posLabel);
    statusBar()->addPermanentWidget(m_speedLabel);
    statusBar()->addPermanentWidget(m_volumeLabel);
    statusBar()->addPermanentWidget(m_speechEnhanceLabel);
    statusBar()->addPermanentWidget(m_subtitleLabel);
    StartupTrace::mark("statusbar_widgets_added");

    // シーク要求スロットル：先頭は即時、後続は最小 40ms 間隔かつ直前シークの映像フレーム到達後に最新値を反映する。
    // 固定間隔だけで発行すると、長い GOP の動画（キーフレーム 5 秒間隔の AV1 等）で 1 回のシークが
    // 間隔内に表示まで至らず次のシークに上書きされ続け、ドラッグや長押しの間は映像が止まったままになるためだ。
    // タイムアウト 1000ms は、フレームが届かないシーク（映像の終端の直前等）で待ちが永続しないための上限
    m_seekTimer.setSingleShot(true);
    m_seekTimer.setInterval(40);
    connect(&m_seekTimer, &QTimer::timeout, this, &MainWindow::flushPendingSeek);
    // Qt が末尾への到達を通知するのは、末尾へのシークから数十 ms 後だ。
    // 実際より短い尺を持つファイルでは通知が来ずに再生が続くため、待ちを打ち切る
    m_endReachTimeout.setSingleShot(true);
    m_endReachTimeout.setInterval(500);
    connect(&m_endReachTimeout, &QTimer::timeout, this, [this]() {
        if (m_videoView->isPlaying()) m_soughtToEnd = false;
    });
    m_seekFrameTimeout.setSingleShot(true);
    m_seekFrameTimeout.setInterval(1000);
    connect(&m_seekFrameTimeout, &QTimer::timeout, this, [this]() {
        m_seekAwaitingFrame = false;
        flushPendingSeek();
    });
    connect(m_videoView, &VideoView::videoFrameArrived, this, [this]() {
        if (!m_seekAwaitingFrame) return;
        m_seekAwaitingFrame = false;
        m_seekFrameTimeout.stop();
        flushPendingSeek();
    });

    // 設定読込
    const AppConfig cfg = Config::load();
    StartupTrace::mark("config_loaded_mw");
    m_ffmpegPath           = cfg.ffmpegPath;
    m_seekLeftMs           = cfg.seekLeftMs;
    m_seekRightMs          = cfg.seekRightMs;
    m_seekShiftLeftMs      = cfg.seekShiftLeftMs;
    m_seekShiftRightMs     = cfg.seekShiftRightMs;
    m_seekWheelForwardMs   = cfg.wheelForwardMs;
    m_seekWheelBackMs      = cfg.wheelBackMs;
    m_initialScreenRatio   = cfg.initialScreenRatio;
    m_playbackRate         = cfg.playbackSpeed;
    m_volume               = cfg.audioVolume;
    m_subtitleLanguage     = cfg.subtitleLanguage;
    m_subtitlePrompt       = cfg.subtitlePrompt;
    // 字幕の表示色は起動時に 1 回だけ渡す（再生中の変更手段は持たない）
    QColor subtitleBg = cfg.subtitleBackgroundColor;
    subtitleBg.setAlphaF(cfg.subtitleBackgroundOpacity);
    m_videoView->setSubtitleStyle(cfg.subtitleTextColor, subtitleBg);
    // モデルはファイル名指定なら実行ファイル同階層の model/ へ自動ダウンロードする。
    // 絶対パス指定はその実体を使い、URL を空にして自動取得の対象から外す
    if (QDir::isAbsolutePath(cfg.subtitleModel)) {
        m_modelPath = cfg.subtitleModel;
    }
    else {
        m_modelPath = Config::exeDirectory() + "/model/" + cfg.subtitleModel;
        m_modelUrl  = cfg.subtitleModelUrl + cfg.subtitleModel;
    }
    // SRT キャッシュは %TEMP% ではなく AppData に置く。生成に数分かかる成果物のため、
    // 波形 PNG と違って一時領域の掃除で消えてほしくない
    m_subtitleCacheDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                         + "/subtitles";

    // g キーの「起動時デフォルトへ復元」で参照するスナップショット
    // 以降にユーザ操作で m_playbackRate / m_volume が変わっても、ここの値は維持する
    m_initialPlaybackRate = m_playbackRate;
    m_initialVolume       = m_volume;

    m_videoView->setVolume(m_volume);
    updateSpeedDisplay();
    updateVolumeDisplay();

    // サムネイル抽出時の ffmpeg HW デコード値を反映する
    if (m_thumbExtractor) m_thumbExtractor->setHwaccel(cfg.thumbnailHwaccel);

    // --- コンテキストメニュー用アクションを構築する ---
    // contextMenuEvent ごとにメニューを組み立てる際に使い回せるようメンバとして保持する
    m_actOpen = new QAction("ファイルを開く", this);
    connect(m_actOpen, &QAction::triggered, this, &MainWindow::onOpenFile);

    m_actCopyPath = new QAction("ファイルパスをコピー", this);
    connect(m_actCopyPath, &QAction::triggered, this, &MainWindow::onCopyFilePath);

    // キー操作一覧。? キーと同じダイアログを開く（メニューから ? の存在も伝える）
    m_actShortcutHelp = new QAction("キー操作一覧（?）", this);
    connect(m_actShortcutHelp, &QAction::triggered, this, &MainWindow::showShortcutHelp);

    m_actConvert = new QAction("ファイルを変換する", this);
    connect(m_actConvert, &QAction::triggered, this, &MainWindow::onConvertOrCancel);

    m_actTrim = new QAction("ファイルをトリムする", this);
    connect(m_actTrim, &QAction::triggered, this, &MainWindow::onTrimOrCancel);

    m_actTopmost = new QAction("再生中は常に最前面に表示する", this);
    m_actTopmost->setCheckable(true);
    m_actTopmost->setChecked(Settings::instance().topmostWhilePlaying());
    connect(m_actTopmost, &QAction::toggled, this, &MainWindow::onToggleTopmost);

    m_actSingleInst = new QAction("常にひとつのプレイヤーで再生する", this);
    m_actSingleInst->setCheckable(true);
    m_actSingleInst->setChecked(Settings::instance().singleInstance());
    m_actSingleInst->setToolTip("変更は次回起動から有効");
    connect(m_actSingleInst, &QAction::toggled, this, &MainWindow::onToggleSingleInstance);

    m_actPriority = new QAction("プロセス優先度を通常以上にする", this);
    m_actPriority->setCheckable(true);
    m_actPriority->setChecked(Settings::instance().aboveNormalPriority());
    connect(m_actPriority, &QAction::toggled, this, &MainWindow::onTogglePriority);

    // 音声強調・字幕は永続化しない仕様のため起動時は常に OFF（AudioWorker も初期 OFF で生成済み）。
    // キー操作（C / S）とコンテキストメニューの両方から同じトグル関数で切り替える
    m_actClarity = new QAction("音声強調（Clarity）", this);
    m_actClarity->setCheckable(true);
    connect(m_actClarity, &QAction::triggered, this, &MainWindow::toggleSpeechEnhance);

    m_actSubtitle = new QAction("字幕（Subtitle）", this);
    m_actSubtitle->setCheckable(true);
    connect(m_actSubtitle, &QAction::triggered, this, &MainWindow::toggleSubtitle);

    updateSpeechEnhanceDisplay();

    // 字幕の生成器はキュー通知を受けて m_subtitles へ蓄積し、現在位置のオーバーレイを即時更新する。
    // 完了率は認識エンジンの進捗通知をそのまま使う。100% は finished で確定する
    m_subtitleTranscriber = new SubtitleTranscriber(this);
    connect(m_subtitleTranscriber, &SubtitleTranscriber::cueAdded, this,
            [this](const SubtitleCue& cue) {
        m_subtitles.append(cue);
        updateSubtitleOverlay(m_videoView->position());
    });
    connect(m_subtitleTranscriber, &SubtitleTranscriber::progressChanged, this,
            [this](int percent) {
        m_subtitlePercent = percent;
        updateSubtitleDisplay();
    });
    connect(m_subtitleTranscriber, &SubtitleTranscriber::finished, this, [this](bool ok) {
        if (ok) m_subtitlePercent = 100;
        m_subtitleFailed = !ok;
        updateSubtitleDisplay();
    });
    // 自動取得したモデルのロードに失敗したら、その実体を捨てて次回の ON で取り直す。
    // 中身が壊れたモデルは exists() を通ってしまい、放置すると字幕が二度と使えなくなる。
    // 利用者がパス指定したモデルは avply の管理外のため消さない
    connect(m_subtitleTranscriber, &SubtitleTranscriber::modelLoadFailed, this,
            [this](const QString& modelPath) {
        if (m_modelUrl.isEmpty()) return;
        qWarning() << "MainWindow: 壊れた字幕モデルを削除して次回の取得に備える:" << modelPath;
        QFile::remove(modelPath);
    });

    // モデル取得は GUI thread で進め、完了したらその場で生成を開始する
    m_modelDownloader = new ModelDownloader(this);
    connect(m_modelDownloader, &ModelDownloader::progress, this,
            [this](qint64 received, qint64 total) {
        m_modelDownloadPercent = (total > 0)
            ? static_cast<int>(received * 100 / total) : 0;
        updateSubtitleDisplay();
    });
    connect(m_modelDownloader, &ModelDownloader::finished, this,
            [this](bool ok, const QString& error) {
        m_modelDownloadPercent = -1;
        if (ok) {
            startSubtitleTranscription();
        }
        else {
            m_subtitleFailed = true;
            qWarning() << "MainWindow: 字幕モデルの取得に失敗:" << error;
        }
        updateSubtitleDisplay();
    });

    updateSubtitleDisplay();

    updateMenuActionEnabled();
    // アプリケーション全体のキー入力を捕捉して再生・シーク・トリム区間・ファイル切替の各操作に変換する
    qApp->installEventFilter(this);

    // 下部 UI（seekRow + statusBar + 余白）の自然高を直接合算する。
    // videoView は stretch=1 のためレイアウト後の実高は伸縮配分で揺れる。
    // 引き算ではなく構成要素の sizeHint を積み上げて算出する。
    ensurePolished();
    StartupTrace::mark("polished");
    QLayout* mainLayout = centralWidget()->layout();
    Q_ASSERT(mainLayout);
    const QMargins cm = mainLayout->contentsMargins();
    const int spacing = mainLayout->spacing();
    m_lowerUiH = cm.top() + cm.bottom()
               + RangeSlider::kTotalH + spacing
               + statusBar()->sizeHint().height();

    const bool hasInitialPath = !initialPath.isEmpty()
        && isAcceptedMedia(initialPath) && QFile::exists(initialPath);

    if (hasInitialPath && isAudioByExtension(initialPath)) {
        // 音声ファイルは可視化前にプレビュー領域を非表示にして幅 500 で見せる。
        // 最小高も m_lowerUiH に合わせ、起動直後から最終形に近い見た目で表示する
        m_videoView->hide();
        setMinimumSize(kInitialWindowW, m_lowerUiH);
        resize(kInitialWindowW, m_lowerUiH);
    }
    else {
        // 動画／ファイル指定なし共通：500x375 を初期形とする
        setMinimumSize(kInitialWindowW, kInitialWindowH);
        resize(kInitialWindowW, kInitialWindowH);
    }

    // 起動時の白フラッシュ抑制
    // Windows のネイティブウィンドウ作成直後の WM_ERASEBKGND による白塗りと、
    // QQuickView の子 HWND が初回 present するまで白いサーフェスを見せる現象は、
    // いずれも Qt 側の背景属性では抑止しきれない。そのため描画が済むまでウィンドウを
    // 透明化して視覚的に隠す。
    // 復帰契機は VideoView の可視状態で分ける。
    // - 可視（動画指定・未指定）：QQuickView の初回フレーム present（firstFrameRendered）
    // - 非表示（音声拡張子）：イベントループ 1 周目（QQuickView は露出せず frameSwapped が来ない）
    // 可視経路を singleShot(0) にすると render thread の初回 present に間に合わず白が見える。
    // フォールバックは可視経路のみに置く。RHI 初期化失敗で frameSwapped が永久に来ない場合に
    // ウィンドウが不可視のまま残るのは致命的なためだ
    setWindowOpacity(0.0);
    if (m_videoView->isHidden()) {
        QTimer::singleShot(0, this, &MainWindow::restoreWindowOpacity);
    }
    else {
        connect(m_videoView, &VideoView::firstFrameRendered,
                this, &MainWindow::restoreWindowOpacity);
        // タイムアウトで解除した場合は異常検知のため avply.log へ残す
        QTimer::singleShot(kOpacityRestoreTimeoutMs, this, [this]() {
            if (windowOpacity() < 1.0) {
                qWarning() << "MainWindow: QQuickView の初回フレームが"
                           << kOpacityRestoreTimeoutMs << "ms 以内に来ず、透明化を強制解除した";
            }
            restoreWindowOpacity();
        });
    }

    // 可視化後の初期処理は windowRevealed へ QueuedConnection で繋ぎ、接続順
    // （loadFile → validateFfmpegPath → SilenceTone）で次のイベントループから走らせる。
    // singleShot(0) で予約すると QQuickView の expose 処理より先に GUI thread を占有し、
    // 初回 WASAPI 確立の同期待ち（実測で約 550ms）の間ウィンドウが不可視のまま残る。
    // 可視化を最優先し、GUI thread を長く塞ぐ処理はその後へ回す

    // 初期ファイルのロード。ユーザにはまずデフォルトサイズのウィンドウが表示され、
    // 続いて動画サイズへリサイズされる
    if (hasInitialPath) {
        connect(this, &MainWindow::windowRevealed, this,
                [this, initialPath]() {
                    if (m_loadGeneration == 0) loadFile(initialPath, true);
                },
                Qt::QueuedConnection);
    }

    // ウィンドウ表示後に検証する（show 前のダイアログ表示を避ける）
    connect(this, &MainWindow::windowRevealed, this, &MainWindow::validateFfmpegPath,
            Qt::QueuedConnection);

    QThreadPool::globalInstance()->start([]() { purgeOldWaveformCache(); });

    // BT 機器のアイドル復帰時プチノイズ抑制用に、不可聴トーンを常時出力する
    // BT コーデックが無音区間でアイドル状態に入り、次の音声再開時にプチ音が乗る現象を防ぐ。
    // [audio].silence_tone_enabled=false で完全にスキップ可能（OS への常時音声出力を行わない）
    // 生成と開始は可視化後に行う。openSink の WASAPI セッション確立は
    // GUI thread の同期処理のため、コンストラクタ内で走らせると show() が遅れる。
    // 接続は loadFile より後に置く。トーンは最初の音声出力（デコード完了後）より前に
    // 鳴り始めれば十分で、ウィンドウ表示と初期ロード発行を優先する
    if (cfg.silenceToneEnabled) {
        const double freqHz = cfg.silenceToneFreqHz;
        const double amp    = cfg.silenceToneAmp;
        connect(this, &MainWindow::windowRevealed, this, [this, freqHz, amp]() {
            m_silenceTone = new SilenceTone(this);
            m_silenceTone->setFrequency(freqHz);
            m_silenceTone->setAmplitude(amp);
            m_silenceTone->start();
            StartupTrace::mark("silence_tone_started");
        }, Qt::QueuedConnection);
    }
}

MainWindow::~MainWindow()
{
    // 子プロセスとシグナル経路の安全終了
    // デストラクタ実行中にコールバックが発火すると this が破棄済みとなり未定義動作になるため、
    // waitForFinished を挟んで確実に終わらせる。
    // Encoder は親子破棄でも QProcess の dtor が kill+wait するが、
    // av1_nvenc が長く残るケースを考慮して先制 cancel を入れて終了応答性を確保する。

    // Encoder 以外の子 QObject を先に静止させ、破棄中の this へシグナルが届く経路を断つ
    stopWaveformProcess();
    if (m_subtitleTranscriber) m_subtitleTranscriber->stop();
    if (m_thumbExtractor) m_thumbExtractor->cancelInflight(true);
    if (m_probeProc) {
        disconnect(m_probeProc, nullptr, this, nullptr);
        m_probeProc->kill();
        m_probeProc->waitForFinished(1000);
        // 親子破棄経路に乗せると ~QProcess() の waitForFinished(30000) が
        // ここで上乗せされ最長 31 秒ブロックする。setParent(nullptr) + deleteLater で切り離す
        m_probeProc->setParent(nullptr);
        m_probeProc->deleteLater();
        m_probeProc = nullptr;
    }

    // Encoder の cancel+wait
    // disconnect で finished / progress 等のシグナルがデストラクタ進行中に発火して
    // 半壊状態の this を触らないようにしてから cancel+wait する
    if (m_encoder) {
        disconnect(m_encoder, nullptr, this, nullptr);
        if (m_encoder->isRunning()) {
            m_encoder->cancel();
            if (!m_encoder->waitForFinished(3000)) {
                qWarning("MainWindow: Encoder の終了待ちが 3 秒でタイムアウトしました（プロセス終了で OS が回収します）");
                // タイムアウト時は QObject 親子破棄経路から外して破棄自体を諦める
                // 親子破棄ルートだと QProcess::~QProcess() の kill+waitForFinished(30000) が
                // ここに上乗せされ MainWindow デストラクタが最長 33 秒ブロックする。
                // setParent(nullptr) で親子破棄を切り離せばウィンドウ閉鎖は即時化できる。
                // ~MainWindow() は app.exec() リターン後に走るため deleteLater は発火せず Encoder は
                // 孤立リークするが、QApplication 終了直後にプロセスが exit するため OS が回収する。
                // 走行中の ffmpeg 子プロセスも親 Windows プロセス終了で OS により kill される
                m_encoder->setParent(nullptr);
                m_encoder->deleteLater();
                m_encoder = nullptr;
            }
        }
    }
}

// ---- ドラッグ＆ドロップ ----

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasUrls()) return;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (url.isLocalFile() && isAcceptedMedia(url.toLocalFile())) {
            // 常にコピー扱いで受理する
            // 提案アクションのまま受理すると Shift ドラッグの MoveAction を返してしまい、
            // Explorer が「移動完了」と解釈して元ファイルを削除する
            event->setDropAction(Qt::CopyAction);
            event->accept();
            return;
        }
    }
}

void MainWindow::dropEvent(QDropEvent* event)
{
    for (const QUrl& url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        const QString path = url.toLocalFile();
        if (isAcceptedMedia(path)) {
            loadFile(path);
            // dragEnterEvent と同じ理由でコピー扱いに固定する
            event->setDropAction(Qt::CopyAction);
            event->accept();
            return;
        }
    }
}

// ---- スロット実装 ----

void MainWindow::onOpenFile()
{
    const QString filter = QString("メディアファイル (%1);;すべてのファイル (*)")
        .arg(dialogFilterFromExts());
    const QString path = QFileDialog::getOpenFileName(
        this, "メディアファイルを開く", openDialogStartDir(), filter);
    if (path.isEmpty()) return;
    loadFile(path);
}

void MainWindow::onCopyFilePath()
{
    if (m_filePath.isEmpty()) return;
    QApplication::clipboard()->setText(QDir::toNativeSeparators(m_filePath));
}

void MainWindow::onSeekSliderChanged(int value)
{
    if (m_info.duration <= 0.0) return;
    const qint64 ms = static_cast<qint64>(sliderToSec(value) * 1000.0);
    requestSeek(ms);
}

void MainWindow::requestSeek(qint64 ms)
{
    m_pendingSeekMs = ms;
    flushPendingSeek();
}

void MainWindow::issueSeek(qint64 ms)
{
    // 末尾で自動停止した後に末尾以降へシークすると、位置が変わらないのに VideoView の末尾停止フラグだけが
    // 落ち、次の再生要求が先頭へ戻らなくなるため破棄する。
    // 末尾の位置は QMediaPlayer と ffprobe の尺で数 ms ずれるため、短いほうと比べる
    const qint64 endMs = qMin(m_videoView->position(), static_cast<qint64>(m_info.duration * 1000.0));
    if (m_videoView->isPausedAtEnd() && ms >= endMs) {
        m_pendingSeekMs = -1;
        return;
    }
    const qint64 videoDurationMs = static_cast<qint64>(m_info.videoDuration * 1000.0);
    const bool leavesVideo = !isAudioOnly() && m_videoView->position() < videoDurationMs && ms >= videoDurationMs;
    m_videoView->setPosition(ms);
    // Qt は映像の終端以降へのシークで映像フレームを届けず、シーク前の絵が残る
    if (leavesVideo) m_videoView->clearVideoOutput();
    // 実際より短い尺を持つファイルでは、QMediaPlayer が尺を過ぎた再生位置を尺の値で返す。
    // 停止した位置が末尾かを再生位置からは判定できないため、シーク先で覚える
    const qint64 mediaEndMs = std::min(m_videoView->duration(), static_cast<qint64>(m_info.duration * 1000.0));
    m_soughtToEnd = mediaEndMs > 0 && ms >= mediaEndMs;
    if (m_soughtToEnd) m_endReachTimeout.start();
    m_pendingSeekMs = -1;
    m_seekTimer.start();
    // 音声のみのファイルと、映像の終端以降へのシークでは映像フレームが届かないため、
    // フレームを待たず最小間隔だけで間引く
    m_seekAwaitingFrame = !isAudioOnly() && ms < videoDurationMs;
    if (m_seekAwaitingFrame) {
        m_seekFrameTimeout.start();
    }
    else {
        m_seekFrameTimeout.stop();
    }
}

void MainWindow::flushPendingSeek()
{
    if (m_pendingSeekMs < 0) return;
    if (m_seekTimer.isActive() || m_seekAwaitingFrame) return;
    issueSeek(m_pendingSeekMs);
}

void MainWindow::issuePendingSeekNow()
{
    if (m_pendingSeekMs >= 0) issueSeek(m_pendingSeekMs);
}

void MainWindow::togglePlayback()
{
    if (m_videoView->isPlaying()) {
        m_videoView->togglePlay();
        issuePendingSeekNow();
        return;
    }
    issuePendingSeekNow();
    if (m_soughtToEnd) issueSeek(0);
    m_videoView->togglePlay();
}

qint64 MainWindow::seekBasePosition() const
{
    return m_pendingSeekMs >= 0 ? m_pendingSeekMs : m_videoView->position();
}

double MainWindow::rangePointSec() const
{
    if (m_info.duration <= 0.0) return 0.0;
    // 末尾で自動停止したときと、停止中に末尾へシークしたときの位置は QMediaPlayer の尺で決まり、
    // ffprobe の尺より短いことがあるため、全長として扱う
    if (m_pendingSeekMs < 0 && (m_videoView->isPausedAtEnd() || m_soughtToEnd)) return m_info.duration;
    return std::min(seekBasePosition() / 1000.0, m_info.duration);
}

void MainWindow::onPlayerPositionChanged(qint64 ms)
{
    const double sec = ms / 1000.0;
    m_posLabel->setText("  " + formatSec(sec) + " / " + formatSec(m_info.duration));
    updateSubtitleOverlay(ms);

    if (m_info.duration <= 0.0) return;
    // ffprobe の duration と QMediaPlayer の duration がわずかにずれて末尾で kSliderMax 超になることがあるため明示クランプする
    const int value = std::clamp(static_cast<int>(sec / m_info.duration * kSliderMax), 0, kSliderMax);
    QSignalBlocker block(m_seekSlider);
    m_seekSlider->setValue(value);
}

void MainWindow::onSetIn()
{
    m_inSec = rangePointSec();
    m_inSet = true;
    updateRangeMarkers();
}

void MainWindow::onSetOut()
{
    m_outSec = rangePointSec();
    m_outSet = true;
    updateRangeMarkers();
}

void MainWindow::onStop()
{
    if (!m_info.valid) return;

    m_videoView->pause();
    m_pendingSeekMs = -1;
    m_soughtToEnd = false;
    m_videoView->setPosition(0);

    m_inSet  = false;
    m_outSet = false;
    m_inSec  = 0.0;
    m_outSec = m_info.duration;
    updateRangeMarkers();
}

void MainWindow::onConvertOrCancel()
{
    startOrCancel(EncodeMode::Reencode);
}

void MainWindow::onTrimOrCancel()
{
    startOrCancel(EncodeMode::StreamCopy);
}

void MainWindow::startOrCancel(EncodeMode mode)
{
    // 同モード実行中なら中止する（異モード実行中はボタン非活性で到達しない想定）
    if (m_encoder && m_encoder->isRunning()) {
        m_encoder->cancel();
        return;
    }

    // --- バリデーション ---
    if (!isFfmpegAvailable()) {
        QMessageBox::warning(this, "設定エラー",
            "ffmpeg.exe のパスが正しく設定されていません。\n"
            "avply.toml を確認してください。");
        return;
    }
    if (m_filePath.isEmpty()) {
        QMessageBox::warning(this, "入力エラー", "メディアファイルを選択してください。");
        return;
    }
    if (m_info.duration <= 0.0) {
        QMessageBox::warning(this, "入力エラー", "メディアの長さを取得できませんでした。");
        return;
    }

    // IN/OUT 未指定なら全長を自動指定する
    // 中断時に赤バーを残すことで実際に処理対象だった範囲をユーザに示す
    if (!m_inSet) {
        m_inSec = 0.0;
        m_inSet = true;
    }
    if (!m_outSet) {
        m_outSec = m_info.duration;
        m_outSet = true;
    }
    updateRangeMarkers();

    const double effectiveIn  = m_inSec;
    const double effectiveOut = m_outSec;
    if (effectiveIn >= effectiveOut) {
        QMessageBox::warning(this, "範囲エラー", "開始は終了より前に設定してください。");
        return;
    }

    // 動画の再エンコードは NVENC を使うため対応確認を行う。音声のみは libopus のみで NVENC 不要
    if (mode == EncodeMode::Reencode && !isAudioOnly()) {
        if (!Ffmpeg::checkAv1Nvenc(m_ffmpegPath)) {
            QMessageBox::critical(this, "GPU エラー",
                "av1_nvenc エンコーダが利用できません。\n"
                "NVIDIA GPU と最新ドライバを確認してください。");
            return;
        }
    }

    // 出力拡張子を決定する：
    //   変換 + 動画 → mp4、変換 + 音声 → opus、トリム → 入力拡張子を維持
    QString outExt;
    if (mode == EncodeMode::Reencode) {
        outExt = isAudioOnly() ? "opus" : "mp4";
    }
    else {
        outExt = QFileInfo(m_filePath).suffix().toLower();
    }
    const QString outputPath = OutputNamer::generate(m_filePath, outExt);

    EncodeParams params;
    params.mode         = mode;
    params.inputPath    = m_filePath;
    params.outputPath   = outputPath;
    params.inSec        = effectiveIn;
    params.outSec       = effectiveOut;
    params.hasVideo     = !isAudioOnly();
    params.videoCodec   = m_info.codec;
    params.inputIsRgb   = m_info.isRgb;
    params.streams      = m_info.streams;
    // 入力名が既に _mod 形式なら OutputNamer は同名パスを返すため、置換上書きを許可する
    params.allowOverwrite = OutputNamer::isModName(m_filePath);

    // 旧 Encoder を破棄してから新規生成する
    if (m_encoder) {
        disconnect(m_encoder, nullptr, this, nullptr);
        m_encoder->deleteLater();
        m_encoder = nullptr;
    }
    m_encoder = new Encoder(m_ffmpegPath, this);
    connect(m_encoder, &Encoder::progressChanged, this, &MainWindow::onEncoderProgress);
    connect(m_encoder, &Encoder::finished,        this, &MainWindow::onEncoderFinished);
    connect(m_encoder, &Encoder::releaseFileRequested, this, &MainWindow::onEncoderReleaseFile);

    const Operation op = (mode == EncodeMode::StreamCopy) ? Operation::Trim : Operation::Convert;
    const QString label = (op == Operation::Trim) ? "トリム中" : "変換中";
    m_outputLabel->setText(QString("  %1：0%").arg(label));
    m_seekSlider->setProgress(0);
    setRunning(op);

    m_encoder->encode(params);
}

void MainWindow::onEncoderProgress(int pct)
{
    m_seekSlider->setProgress(pct);
    const QString label = (m_runningOp == Operation::Trim) ? "トリム中" : "変換中";
    m_outputLabel->setText(QString("  %1：%2%").arg(label).arg(pct));
}

void MainWindow::onEncoderFinished(bool ok, const QString& outputPath, const QString& err)
{
    // 失敗表示に使う種別は setRunning(None) で m_runningOp が消える前に退避する
    const QString label = (m_runningOp == Operation::Trim) ? "トリム失敗" : "変換失敗";
    // ダイアログタイトルは label と語彙が異なるため別に退避する
    const QString title = (m_runningOp == Operation::Trim) ? "トリムエラー" : "変換エラー";
    setRunning(Operation::None);

    if (ok) {
        m_fileReleasedForOverwrite = false;
        // 完了直後に出力ファイルを開き直す
        // loadFile 冒頭のリセットが区間マーカー・進捗・各ラベルを消すため、
        // 進捗 100% や完了ラベルの設定は不要（直後に上書きされる）
        loadFile(outputPath, false);
        return;
    }

    // 中止・失敗時は進捗オーバーレイを除去して区間表示を元に戻す
    m_seekSlider->clearProgress();

    // 同名上書きのために解放したファイルを開き直す
    // 退避リネーム失敗等で置換に至らなかった場合、プレイヤーが空のまま残るため。
    // 復元失敗の異常系では元ファイルが存在しないことがあり、そのときは開き直さない
    if (m_fileReleasedForOverwrite) {
        m_fileReleasedForOverwrite = false;
        if (QFile::exists(m_filePath)) loadFile(m_filePath, false);
    }

    // ユーザ中止：err 空文字 → ダイアログ抑制、ステータス表示もクリアのみ
    // 進捗オーバーレイの消失で中止は十分認識可能
    if (err.isEmpty()) {
        m_outputLabel->clear();
        return;
    }

    // 詳細（ffmpeg 出力末尾等）は複数行でステータスバーを崩すためダイアログのみに出す。
    // ステータスバーは種別の短文表示に留める
    m_outputLabel->setText(QString("  %1").arg(label));
    QMessageBox::critical(this, title, err);
}

void MainWindow::onEncoderReleaseFile(const QString& path)
{
    // 解放対象が現在開いているファイルでなければ何もしない
    // （変換でコンテナが変わると出力先が別パスの既存ファイルになるケースがある）
    // Windows のパスは大文字小文字を区別しないため CaseInsensitive で比較する
    if (QString::compare(QFileInfo(path).absoluteFilePath(),
                         QFileInfo(m_filePath).absoluteFilePath(),
                         Qt::CaseInsensitive) != 0) {
        return;
    }

    // 波形生成・サムネイル抽出・字幕用音声抽出の ffmpeg 子プロセスも入力ファイルを開いている
    // 可能性があるため、プレイヤー解放と合わせて同期停止する。
    // 直後の onEncoderFinished → loadFile で同パスを開き直すため、クリアは一瞬で済む
    // （字幕はその再ロードで生成し直す）
    stopWaveformProcess();
    stopSubtitleTranscription();
    if (m_thumbExtractor) m_thumbExtractor->cancelInflight(true);
    m_videoView->clear(/*keepVisible=*/true);
    m_fileReleasedForOverwrite = true;
}

// ---- 内部ユーティリティ ----

void MainWindow::showLoadError(const QString& message)
{
    m_videoView->clear();
    showPlaybackError(message);
}

void MainWindow::showPlaybackError(const QString& message)
{
    // 抑止フラグは直接 false 代入せず旧値へ戻す。
    // 破損ファイル 1 個に対して VideoView::loadFailed 経由と ffprobe コールバック経由が
    // 相前後して発火し得るため、外側ダイアログのネストイベントループ中に本関数が再入する。
    // 直接 false にすると内側ダイアログを閉じた時点で外側の抑止まで解け、
    // モーダル入力ブロックの対象外である IPC 経由のロードが通ってしまう
    const bool prevInhibited = m_loadInhibited;
    m_loadInhibited = true;
    QMessageBox::critical(this, "エラー", message);
    m_loadInhibited = prevInhibited;
}

void MainWindow::loadFile(const QString& rawPath, bool centerOnMonitor)
{
    if (m_loadInhibited) return;

    // 空パス・空白のみパスの早期 return
    // IPC 経由で空ペイロードが渡ると QFileInfo("").absoluteFilePath() が cwd を返してしまい、
    // 下流の setSource / ffprobe に意味のないパスが渡って追跡困難なエラーになる。
    // 半角スペース・タブのみのゴミ入力も isEmpty() では false になるため trimmed() で同時に弾く
    if (rawPath.trimmed().isEmpty()) return;

    // 入口で絶対パスに正規化する
    // CLI 引数経由でハイフン始まりの相対パス（"-bad.mp4" 等）が渡ると、
    // 下流の ffmpeg/ffprobe で `-i` 直後のトークンがオプションとして誤解釈される。
    // Windows では絶対パスは必ずドライブレター（"C:\..."）または UNC（"\\..."）で始まるため、
    // 正規化するだけでハイフン誤解釈リスクを構造的に排除できる
    const QString path = QFileInfo(rawPath).absoluteFilePath();

    // probe 完了までファイル依存 UI を一旦無効化する。
    // setSource() より前に invalidate しておくことで、setSource 経由で発火し得る
    // mediaStatusChanged 等の同期コールバックでも旧 m_info / m_filePath が参照されない
    // 同じ理由で世代番号の加算も setSource() より前に置く。setSource が同期的に InvalidMedia を
    // 出すと showLoadError の QMessageBox がネストイベントループを回し、その間に旧 probe の
    // コールバックが発火し得るため、加算が後だと旧世代がガードを通過して旧パスの結果を反映してしまう
    // 保留中のシーク要求とフレーム待ちも同時に破棄する。スロットルの待ち中にファイルが切り替わると、
    // 旧ファイル基準の位置が新ソースへ適用され、新ファイルが先頭から始まらないためだ
    m_seekTimer.stop();
    m_seekFrameTimeout.stop();
    m_seekAwaitingFrame = false;
    m_pendingSeekMs = -1;
    m_soughtToEnd = false;
    m_info = VideoInfo();
    m_filePath.clear();
    setWindowTitle(QStringLiteral("avply"));
    setUiEnabled(false);
    // 前ファイル由来の表示と非同期生成を一掃する
    // 字幕が ON なら probe 完了後に新ファイルで再開する
    clearFileDependentUi();
    StartupTrace::mark("loadfile_begin");

    // 再入検出用の世代番号を進める（m_loadGeneration のヘッダコメント参照）
    const quint64 gen = ++m_loadGeneration;

    // QMediaPlayer の非同期ロードを ffprobe 実行と並行させて先頭フレーム表示を早める
    m_videoView->setSource(path);
    StartupTrace::mark("setsource_done");

    // ソース設定直後に現在の再生速度を確定させる
    // probe 完了を待つと、LoadedMedia 到達による自動再生が先行して冒頭が等速で鳴る。
    // loadFile は全ロード経路が合流する唯一の入口のため、
    // この位置に置けば rate 適用を一様に前倒しできる
    m_videoView->setPlaybackRate(m_playbackRate);

    // 旧 probe を破棄してから新規発行する。
    // 連続 D&D などで前ファイルの probe 結果が遅れて到着し、新ファイルの状態を上書きするのを防ぐ。
    // 破棄対象をローカルへ移し、メンバは先にクリアする
    if (m_probeProc) {
        QProcess* oldProbe = m_probeProc;
        m_probeProc = nullptr;
        disconnect(oldProbe, nullptr, this, nullptr);
        oldProbe->kill();
        // Running のまま破棄すると ~QProcess() の waitForFinished(30000) が GUI thread で
        // 同期実行されるため、1 秒で終わらなければ finished まで破棄を遅らせる
        oldProbe->waitForFinished(1000);
        oldProbe->setParent(nullptr);
        Ffmpeg::deleteWhenFinished(oldProbe);
    }

    // waitForFinished は他のイベントを配送しないため、待機中に別の loadFile は割り込まない。
    // 世代が進んでいた場合に probe を二重発行しないための保険
    if (gen != m_loadGeneration) return;

    const QString ffprobePath = Ffmpeg::ffprobePath(m_ffmpegPath);
    m_probeProc = Ffmpeg::probeAsync(ffprobePath, path, this,
        [this, path, centerOnMonitor, gen](const VideoInfo& info, const FfmpegResult& result) {
        // 新しいロードに追い越されていたら何もしない。
        // 起動失敗経路（FfmpegRunner の errorOccurred）は QueuedConnection で遅延発火し、
        // コンテキストが proc 側のため loadFile の旧 probe 破棄では止まらない。
        // このガードは m_probeProc のクリアより前に置く。世代が古い場合の m_probeProc は
        // 既に新 probe を指しており、クリアすると稼働中のハンドルを失う
        if (gen != m_loadGeneration) return;

        // callback 返却後に FfmpegRunner 側が m_probeProc を deleteLater するため、
        // 解放済みポインタへの再アクセス（次回 loadFile 時の kill/waitForFinished 等）を
        // 避けるためポインタのみ先にクリアする
        m_probeProc = nullptr;
        m_filePath = path;

        if (!result.ok) {
            showLoadError("動画情報を取得できませんでした：\n" + result.err);
            return;
        }
        if (!info.valid || info.duration <= 0.0) {
            showLoadError("有効なメディアファイルではありません。");
            return;
        }
        onProbeFinished(path, info, centerOnMonitor);
    });
    StartupTrace::mark("probe_started");
}

// フォルダ内の前後メディアファイルへ切替
// 列挙はキー押下ごとに行いキャッシュしない（フォルダ内容の変化へ常に追従し、実装も単純なため）。
// ソートは QCollator の numeric mode で、エクスプローラの並び（file2 < file10）と一致させる
void MainWindow::loadNeighborFile(int step)
{
    if (m_filePath.isEmpty()) return;

    const QFileInfo cur(m_filePath);
    QStringList nameFilters;
    for (const QString& ext : kVideoExts + kAudioExts) {
        nameFilters << ("*." + ext);
    }
    QFileInfoList entries = cur.absoluteDir().entryInfoList(nameFilters, QDir::Files);

    // Windows のファイル名は大文字小文字を区別しないため無視で比較する
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(entries.begin(), entries.end(),
              [&collator](const QFileInfo& a, const QFileInfo& b) {
                  return collator.compare(a.fileName(), b.fileName()) < 0;
              });

    int idx = -1;
    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].absoluteFilePath().compare(cur.absoluteFilePath(), Qt::CaseInsensitive) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return; // 現在ファイルが削除済み等で列挙に無い

    const int next = idx + step;
    if (next < 0 || next >= entries.size()) return; // 端ではラップしない

    loadFile(entries[next].absoluteFilePath(), false);
}

void MainWindow::onProbeFinished(const QString& path, const VideoInfo& info, bool centerOnMonitor)
{
    StartupTrace::mark("probe_finished");
    m_filePath = path;
    m_info     = info;
    m_inSet    = false;
    m_outSet   = false;
    m_inSec    = 0.0;
    m_outSec   = info.duration;

    setWindowTitle(QString("avply - %1").arg(QFileInfo(path).fileName()));
    {
        QSignalBlocker block(m_seekSlider);
        m_seekSlider->setValue(0);
    }
    m_seekSlider->clearRangeMarkers();
    m_seekSlider->clearProgress();
    m_outputLabel->clear();
    m_posLabel->setText("  00:00:00 / " + formatSec(info.duration));

    // メディア情報をステータスバー左端に表示する
    // 動画形式：解像度  fps  映像コーデック ビットレート  音声コーデック ビットレート サンプリング ch
    // 音声のみ：先頭の解像度・fps・映像コーデック表示は省略する
    QString videoInfo;
    if (!isAudioOnly()) {
        videoInfo = QString("  %1x%2").arg(info.width).arg(info.height);
        if (info.frameRate > 0.0) {
            videoInfo += "  " + QString::number(info.frameRate, 'g', 4) + "fps";
        }
        if (!info.codec.isEmpty()) {
            videoInfo += "  " + info.codec;
            if (info.videoBitrate > 0.0) {
                videoInfo += " " + QString::number(info.videoBitrate / 1.0e6, 'f', 1) + "Mbps";
            }
        }
    }
    if (!info.audioCodec.isEmpty()) {
        videoInfo += "  " + info.audioCodec;
        if (info.audioBitrate > 0.0) {
            videoInfo += " " + QString::number(static_cast<int>(info.audioBitrate / 1000.0)) + "kbps";
        }
        if (info.audioSampleRate > 0) {
            videoInfo += " " + QString::number(info.audioSampleRate / 1000.0, 'g', 3) + "kHz";
        }
        if (info.audioChannels > 0) {
            videoInfo += " " + QString::number(info.audioChannels) + "ch";
        }
    }
    m_videoInfoLabel->setText(videoInfo);

    // 読込完了に応じて動画プレビュー領域の表示／非表示を切り替える
    // 音声のみ：プレビュー領域を完全に消し、下部 UI のみのコンパクト表示にする
    // 動画あり：QQuickView コンテナの遅延表示は VideoView::mediaStatusChanged ハンドラに委ねる
    if (isAudioOnly()) {
        m_videoView->hide();
    }
    else {
        m_videoView->show();
    }

    // 読込が完了したのでファイル依存ボタンをまとめて活性化する
    setUiEnabled(true);

    // 音声波形を非同期生成する。音声ストリームが無いファイルは中央基線で代替する
    m_seekSlider->clearWaveform();
    if (!info.hasAudio()) {
        m_seekSlider->setBaseline(true);
    }
    else {
        startWaveformGeneration(path);
    }

    // 字幕 ON はファイル切替をまたいで保持するため、新ファイルでも生成を再開する
    // （音声のみ等で出せない場合は startSubtitleTranscription 側が見送り、ラベルは N/A になる）
    startSubtitleTranscription();
    updateSubtitleDisplay();

    // ホバープレビューのソース更新
    // 音声のみは QSize() を渡して抽出を抑止する。動画は scale フィルタが
    // force_original_aspect_ratio で縦横比を保つため、固定サイズを渡せば
    // 実際の出力画像は元動画比に合わせて縮小される
    if (m_seekPreview) m_seekPreview->hide();
    if (m_thumbExtractor) {
        const QSize thumbSize = isAudioOnly() ? QSize() : QSize(240, 135);
        m_thumbExtractor->setSource(m_ffmpegPath, path, thumbSize);
        // probe で得た framerate を渡して preSeek を可変化する
        // 0 を渡しても ThumbnailExtractor 側で固定値フォールバックに切り替わる
        m_thumbExtractor->setFramerate(info.frameRate);
    }
    m_hoverPendingSec = -1;

    // probe 完了時点でも現在の再生速度を再適用する
    // 主たる適用は loadFile のソース設定直後だ。ここは backend がソース確定の過程で
    // rate を落とした場合の保険で、値が同じなら再適用しても副作用はない。
    // 再生速度はインスタンス起動中ずっと保持するためファイル間でリセットしない
    m_videoView->setPlaybackRate(m_playbackRate);

    // ウィンドウサイズを決定する：動画はアスペクト比連動、音声は下部 UI 高にあわせる
    // primaryScreen() も null を返しうる（QGuiApplication 初期化失敗時など）。
    // スクリーン取得不能ならサイズ調整・センタリングをスキップして安全側で抜ける
    const QScreen* sc = screen() ? screen() : QGuiApplication::primaryScreen();
    if (!sc) return;
    const QRect geom = sc->availableGeometry();

    // Qt は最大化中の resize を OS の最大化を解かずに適用し、縮んだまま元に戻せなくなる
    if (isMaximized()) setWindowState(windowState() & ~Qt::WindowMaximized);

    if (isAudioOnly()) {
        // 音声専用：プレビュー領域がないため縦サイズを下部 UI 高に固定する
        // setFixedHeight は最小・最大の双方を同値に設定するため、Qt が WM_GETMINMAXINFO 経由で
        // OS にこの制約を伝え、Windows 自身がウィンドウの縦ドラッグを禁止する
        setMinimumWidth(kInitialWindowW);
        setMaximumWidth(QWIDGETSIZE_MAX);
        setFixedHeight(m_lowerUiH);

        // 動画→音声切替時にも最小幅へ縮める（音声 UI は最小幅で十分）
        resize(kInitialWindowW, m_lowerUiH);
    }
    else {
        // 動画のアスペクト比をウィンドウ連動の基準として更新する
        m_videoAspect = (info.height > 0)
            ? static_cast<double>(info.width) / info.height
            : 16.0 / 9.0;

        // 音声モードからの切替で残った setFixedHeight を解除する
        // setMinimumSize だけでは setFixedHeight が設定した最大高さが残るため、
        // 明示的に setMaximumHeight を呼んで縦伸縮を解放する必要がある
        setMaximumHeight(QWIDGETSIZE_MAX);
        setMinimumSize(kInitialWindowW, kInitialWindowH);

        // モニタ作業領域の指定比率を上限としてアスペクト比維持で動画サイズを縮める
        // 比率は avply.toml の [window].initial_screen_ratio で変更可能（デフォルト 0.7）
        const double maxWindowW  = geom.width()  * m_initialScreenRatio;
        const double maxWindowH  = geom.height() * m_initialScreenRatio;
        const double maxPreviewH = maxWindowH - m_lowerUiH;

        // 元動画サイズに対するスケール係数（1.0 を超えない範囲で最も小さい制約を採用）
        double scale = 1.0;
        if (info.width > maxWindowW) {
            scale = std::min(scale, maxWindowW / info.width);
        }
        if (maxPreviewH > 0 && info.height > maxPreviewH) {
            scale = std::min(scale, maxPreviewH / info.height);
        }

        const int previewW = qRound(info.width  * scale);
        const int previewH = qRound(info.height * scale);

        resize(std::max(kInitialWindowW, previewW), previewH + m_lowerUiH);
    }

    // タイトルバーを含むフレーム矩形をモニタ作業領域の中心に合わせる
    // frameGeometry は resize 直後も Windows では即時反映されるため安全
    if (centerOnMonitor) {
        QRect frame = frameGeometry();
        frame.moveCenter(geom.center());
        move(frame.topLeft());
    }
    StartupTrace::mark("window_resized");
}

bool MainWindow::isAcceptedMedia(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    return kVideoExts.contains(ext) || kAudioExts.contains(ext);
}

bool MainWindow::isAudioByExtension(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    return kAudioExts.contains(ext);
}

void MainWindow::setUiEnabled(bool enabled)
{
    // ファイル依存ボタンは「enabled かつ動画読込済」のときのみ活性化する
    const bool fileLoaded = enabled && m_info.valid;
    const bool ffmpegOk = isFfmpegAvailable();
    m_seekSlider->setEnabled(fileLoaded);
    m_playPauseBtn->setEnabled(fileLoaded);
    m_stopBtn->setEnabled(fileLoaded);
    m_setInBtn->setEnabled(fileLoaded);
    m_setOutBtn->setEnabled(fileLoaded);
    m_trimBtn   ->setEnabled(fileLoaded && ffmpegOk && isTrimMeaningful());
    updateMenuActionEnabled();
}

void MainWindow::updateMenuActionEnabled()
{
    // 「開く」は実行中以外（m_runningOp==None）なら常に許可
    // 「変換」「トリム」はファイル読込済 + ffmpeg 存在を要求し、トリムはさらに範囲が有効である必要がある
    const bool idle      = (m_runningOp == Operation::None);
    const bool ffmpegOk  = isFfmpegAvailable();
    const bool fileReady = m_info.valid;

    if (m_actOpen)     m_actOpen->setEnabled(idle);
    if (m_actCopyPath) m_actCopyPath->setEnabled(!m_filePath.isEmpty());
    if (m_actConvert) {
        // 実行中（変換のみ）は中止操作のため有効のまま
        const bool running = (m_runningOp == Operation::Convert);
        m_actConvert->setEnabled(running || (idle && fileReady && ffmpegOk));
    }
    if (m_actTrim) {
        const bool running = (m_runningOp == Operation::Trim);
        m_actTrim->setEnabled(running || (idle && fileReady && ffmpegOk && isTrimMeaningful()));
    }
    // 音声強調・字幕はキー操作と同じく実行中（変換・トリム）は受け付けない
    if (m_actClarity)  m_actClarity->setEnabled(idle);
    if (m_actSubtitle) m_actSubtitle->setEnabled(idle);
}

bool MainWindow::isTrimMeaningful() const
{
    // 実効範囲（IN/OUT 未指定なら全長）が動画全長と一致する場合、トリムは無意味
    // 浮動小数比較は秒数のため 1ms のしきい値で誤差を吸収して判定する
    if (m_info.duration <= 0.0) return false;
    const double effectiveIn  = m_inSet  ? m_inSec  : 0.0;
    const double effectiveOut = m_outSet ? m_outSec : m_info.duration;
    constexpr double eps = 0.001;
    return effectiveIn > eps || effectiveOut < m_info.duration - eps;
}

bool MainWindow::isFfmpegAvailable() const
{
    return !m_ffmpegPath.isEmpty() && QFile::exists(m_ffmpegPath);
}

void MainWindow::setRunning(Operation op)
{
    m_runningOp = op;
    const bool running = (op != Operation::None);
    if (running) m_videoView->pause();

    setUiEnabled(!running);
    // 実行中はウィンドウ全体への D&D を拒否する
    // プレビュー領域の D&D は QML DropArea 経由のため fileDropped ハンドラ側で抑止する
    setAcceptDrops(!running);
    // 実行中はプレビュー領域のマウスクリックでの再生トグルも封じる
    m_videoView->setInteractive(!running);

    // 操作中のラベル切替
    // 変換はメニュー項目のテキストを、トリムはメインボタンとメニュー項目の双方を切り替える
    if (m_actConvert) {
        m_actConvert->setText(op == Operation::Convert ? "変換を中止する" : "ファイルを変換する");
    }
    if (m_actTrim) {
        m_actTrim->setText(op == Operation::Trim ? "トリムを中止する" : "ファイルをトリムする");
    }
    // 実行中は停止記号「■」へ差し替え、停止可能であることを視覚化する
    m_trimBtn->setText(op == Operation::Trim ? QString::fromUtf8(u8"■") : QString::fromUtf8(u8"✂"));
    m_trimBtn->setToolTip(op == Operation::Trim ? "中止" : "トリム");
    if (op == Operation::Trim) m_trimBtn->setEnabled(true);

    updateMenuActionEnabled();
}

namespace {

// WM_SIZING で使う、ウィンドウフレーム外周→クライアント領域への差分マージン
struct FrameMargins {
    int left;
    int top;
    int right;
    int bottom;
};

// フレーム外周とクライアント領域の差分マージンを求める
FrameMargins computeFrameMargins(const QRect& frameGeom, const QRect& clientGeom)
{
    return {
        clientGeom.left()   - frameGeom.left(),
        clientGeom.top()    - frameGeom.top(),
        frameGeom.right()   - clientGeom.right(),
        frameGeom.bottom()  - clientGeom.bottom(),
    };
}

// ドラッグ辺をアンカー反対側に固定した上で newW/newH に書き換える
void anchorRectByEdge(RECT* r, WPARAM edge, int newW, int newH)
{
    switch (edge) {
    case WMSZ_LEFT:
        r->left   = r->right  - newW;
        r->bottom = r->top    + newH;
        break;
    case WMSZ_RIGHT:
        r->right  = r->left   + newW;
        r->bottom = r->top    + newH;
        break;
    case WMSZ_TOP:
        r->top    = r->bottom - newH;
        r->right  = r->left   + newW;
        break;
    case WMSZ_BOTTOM:
        r->bottom = r->top    + newH;
        r->right  = r->left   + newW;
        break;
    case WMSZ_TOPLEFT:
        r->top    = r->bottom - newH;
        r->left   = r->right  - newW;
        break;
    case WMSZ_TOPRIGHT:
        r->top    = r->bottom - newH;
        r->right  = r->left   + newW;
        break;
    case WMSZ_BOTTOMLEFT:
        r->bottom = r->top    + newH;
        r->left   = r->right  - newW;
        break;
    case WMSZ_BOTTOMRIGHT:
        r->bottom = r->top    + newH;
        r->right  = r->left   + newW;
        break;
    default:
        break;
    }
}

} // namespace

void MainWindow::keepRestorePosition()
{
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    if (!GetWindowPlacement(hwnd, &placement)) return;
    // Qt はこの後、最大化を解いたときの位置を画面座標のまま上書きする。
    // OS は作業領域の座標として扱うため、タスクバーが上か左にあると、その分ずれた位置へ戻る
    QTimer::singleShot(0, this, [hwnd, placement]() {
        if (IsZoomed(hwnd)) SetWindowPlacement(hwnd, &placement);
    });
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
    // WM_SIZING を捕まえて RECT を直接書き換え、ドラッグ中もアスペクト比を維持する。
    // 事後補正方式と異なりマウスドラッグの毎フレームに反映されるため、
    // リリース時のスナップバック（ドラッグ中サイズと最終サイズの食い違い）が起きない。
    // RECT は物理 px、Qt のジオメトリ・下部 UI 高・最小サイズは論理 px のため、
    // 計算は論理 px で行い、書き戻すときだけ物理 px へ変換する（表示倍率 100% では恒等）
    if (eventType != "windows_generic_MSG") {
        return QMainWindow::nativeEvent(eventType, message, result);
    }
    MSG* msg = static_cast<MSG*>(message);
    if (msg->message == WM_SIZE && msg->wParam == SIZE_MAXIMIZED && (!isMaximized() || isMinimized())) {
        keepRestorePosition();
    }
    if (msg->message != WM_SIZING) {
        return QMainWindow::nativeEvent(eventType, message, result);
    }

    // 動画モード以外（音声・未読込）はアスペクト維持の対象外。
    // 音声モードは setFixedHeight により Qt 側で縦が固定されているため別途介在不要
    const bool stateExcluded =
        windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen | Qt::WindowMinimized);
    if (isAudioOnly() || !m_info.valid || m_lowerUiH <= 0
        || m_videoAspect <= 0.0 || stateExcluded) {
        return QMainWindow::nativeEvent(eventType, message, result);
    }

    RECT* r = reinterpret_cast<RECT*>(msg->lParam);
    const WPARAM edge = msg->wParam;

    const qreal dpr = devicePixelRatioF();
    const FrameMargins fm = computeFrameMargins(frameGeometry(), geometry());

    int clientW = qRound((r->right - r->left) / dpr) - fm.left - fm.right;
    int clientH = qRound((r->bottom - r->top) / dpr) - fm.top - fm.bottom;

    // 上下辺ドラッグは高さマスター、それ以外（左右辺・角）は幅マスターとして扱う
    const bool heightMaster = (edge == WMSZ_TOP || edge == WMSZ_BOTTOM);
    if (heightMaster) {
        const int previewH = clientH - m_lowerUiH;
        if (previewH <= 0) return QMainWindow::nativeEvent(eventType, message, result);
        clientW = qRound(previewH * m_videoAspect);
    }
    else {
        const int previewH = qRound(clientW / m_videoAspect);
        clientH = previewH + m_lowerUiH;
    }

    // 最小サイズへのクランプ。
    // WM_GETMINMAXINFO 経由の Qt 最小サイズ制約は WM_SIZING の RECT 書き換え後にも適用されるが、
    // クランプによりアスペクト比が崩れるためこちら側で先に整合させる
    if (clientW < kInitialWindowW) {
        clientW = kInitialWindowW;
        clientH = qRound(clientW / m_videoAspect) + m_lowerUiH;
    }
    if (clientH < kInitialWindowH) {
        clientH = kInitialWindowH;
        const int previewH = clientH - m_lowerUiH;
        if (previewH > 0) clientW = qRound(previewH * m_videoAspect);
    }

    const int newW = qRound((clientW + fm.left + fm.right) * dpr);
    const int newH = qRound((clientH + fm.top + fm.bottom) * dpr);

    anchorRectByEdge(r, edge, newW, newH);

    *result = TRUE;
    return true;
}

void MainWindow::updateRangeMarkers()
{
    // 区間が変わったら過去の進捗オーバーレイは無効になる
    m_seekSlider->clearProgress();

    // 区間変化に追従してトリムボタンの活性状態を更新する
    // 実行中はこの直後に setRunning() → setUiEnabled(false) で再度無効化される
    const bool ffmpegOk = isFfmpegAvailable();
    m_trimBtn->setEnabled(m_info.valid && ffmpegOk && isTrimMeaningful());

    // 区間更新でメニュー側の「トリム」項目の活性条件も変わる
    updateMenuActionEnabled();

    if ((!m_inSet && !m_outSet) || m_info.duration <= 0.0) {
        m_seekSlider->clearRangeMarkers();
        return;
    }
    const double effectiveIn  = m_inSet  ? m_inSec  : 0.0;
    const double effectiveOut = m_outSet ? m_outSec : m_info.duration;
    const double inRatio  = effectiveIn  / m_info.duration;
    const double outRatio = effectiveOut / m_info.duration;
    m_seekSlider->setRangeMarkers(inRatio, outRatio);
}

double MainWindow::sliderToSec(int value) const
{
    if (m_info.duration <= 0.0) return 0.0;
    return static_cast<double>(value) / kSliderMax * m_info.duration;
}

QString MainWindow::formatSec(double sec)
{
    if (sec < 0.0) sec = 0.0;
    const int total = static_cast<int>(sec);
    return QString("%1:%2:%3")
        .arg(total / 3600,          2, 10, QChar('0'))
        .arg((total % 3600) / 60,   2, 10, QChar('0'))
        .arg(total % 60,            2, 10, QChar('0'));
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() != QEvent::KeyPress) {
        return QMainWindow::eventFilter(watched, event);
    }
    // モーダルダイアログ・ポップアップ表示中は素通しする
    // （ファイル選択や警告ダイアログ、コンテキストメニューを誤動作させない。
    // QMenu はモーダル扱いされないため activePopupWidget の併用が必要）
    if (QApplication::activeModalWidget() || QApplication::activePopupWidget()) {
        return QMainWindow::eventFilter(watched, event);
    }
    // 実行中（変換またはトリム）はメディア操作キーのみ無効化する。
    // システムキーやアプリ全体のショートカットは素通しし、ウィンドウ閉鎖やフォーカス移動をブロックしない。
    // 素通しの経路は 2 系統ある。アプリが case を持たないキー（Alt+F4・Tab 等）は switch の
    // default で素通しし、case を持つキーの修飾子付き入力（Ctrl+C・Ctrl+G 等）は各 case 先頭の
    // 修飾子ガードで素通しする。switch は修飾子を含まない key() で分岐するため、
    // Ctrl+C も case Qt::Key_C へ入り default へは到達しないためだ。
    // 例外はアプリが割当を持つ修飾子付き入力だ。Shift+←→（大きくシーク）、
    // Alt+←→（フォルダ内の前後ファイル切替）、Ctrl+←→（1 フレームステップ）、
    // Ctrl+↑↓（再生速度）は修飾子付きでも消費する。
    // Alt と Ctrl の割当は MPC-HC の既定キーに揃えたものだ。
    // ただし実行中は各 case の running ガードが修飾子ガードより先に走るため、
    // case を持つキーは修飾子付きでも消費する（実行中のメディア操作キー無効化を優先する仕様）。
    // eventFilter で扱うメディア操作キーは、下の switch の case 列挙が唯一の定義であり、
    // 各 case 先頭の running ガード（消費のみして処理しない）で実行中無効化を実現する。
    // 区間設定の [ と ] は【】ボタンのショートカットで、実行中は setUiEnabled がボタンごと無効化する。
    // キー追加時は case を足せば実行中無効化も同時に効き、抑止リストとの二重管理は生じない。
    // 例外は ?（操作一覧の表示）で、メディア操作ではないため running ガードを持たず実行中も開ける
    // トグル系キー（Space・G・C・S）はオートリピートを無視し、1 回の押下で 1 回だけ反転する。
    // 長押しで反転が続くと最終状態が押下時間で決まるためだ。シーク・音量・速度・コマ送りはリピートを受け付ける
    const auto* ke = static_cast<QKeyEvent*>(event);
    const bool running = (m_runningOp != Operation::None);

    switch (ke->key()) {
    case Qt::Key_Left:
    case Qt::Key_Right: {
        // 無修飾は通常シーク。Shift 単独付きは大シーク（avply.toml [seek] の shift_*_ms）。
        // Alt 単独付きはフォルダ内の前後ファイル切替。Ctrl 単独付きは 1 フレームステップ
        //（MPC-HC の既定キーと同一）。
        // 実行中は修飾子の有無に関わらず消費する（↑↓ キーと同挙動）。
        // 上記以外の修飾子付き（Ctrl+Shift+← 等）は素通しする。冒頭コメントのシステムキー契約を守るためだ。
        if (running) return true;
        const bool forward = (ke->key() == Qt::Key_Right);
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods == Qt::AltModifier) {
            loadNeighborFile(forward ? +1 : -1);
            return true;
        }
        if (mods == Qt::ControlModifier) {
            stepFrame(forward ? +1 : -1);
            return true;
        }
        if (mods != Qt::NoModifier && mods != Qt::ShiftModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        // 0 以下の設定はシーク無効（avply.toml [seek] の文書仕様、ホイール側ガードと統一）
        const bool shift = (mods == Qt::ShiftModifier);
        const int ms = forward ? (shift ? m_seekShiftRightMs : m_seekRightMs)
                               : (shift ? m_seekShiftLeftMs  : m_seekLeftMs);
        if (ms > 0) seekRelative(forward ? ms : -ms);
        return true;
    }
    case Qt::Key_Space: {
        // 再生 / 一時停止のトグル
        // 実行中は修飾子の有無に関わらず消費する（↑↓ キーと同挙動）。
        // 修飾子付き（Alt+Space のシステムメニュー、Ctrl+Space の IME 切替等）は
        // システムショートカットと衝突するため素通しし、
        // 冒頭コメントのシステムキー契約を守る（↑↓ キーと同型のガード）
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        // オートリピートは消費だけして処理しない（冒頭コメントのトグル系キーの契約）
        if (ke->isAutoRepeat()) return true;
        if (m_info.duration > 0.0) togglePlayback();
        return true;
    }
    case Qt::Key_Up:
    case Qt::Key_Down: {
        // 無修飾は音量 ±0.05。Ctrl 単独付きは再生速度 ±0.05（MPC-HC の既定キーと同一）。
        // 実行中は修飾子の有無に関わらず消費する（従来の抑止リストと同挙動）。
        // 上記以外の修飾子付き（Shift/Alt/Meta）は OS/IME ショートカットと衝突しうるため素通し。
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        const bool up = (ke->key() == Qt::Key_Up);
        if (mods == Qt::ControlModifier) {
            changePlaybackRate(up ? kPlaybackRateStep : -kPlaybackRateStep);
            return true;
        }
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        changeVolume(up ? kVolumeStep : -kVolumeStep);
        return true;
    }
    case Qt::Key_G: {
        // 再生条件（速度/音量/音声強調）の全リセット ↔ 起動時デフォルト復元のトグル
        // 実行中は修飾子の有無に関わらず消費する（↑↓ キーと同挙動）。
        // 修飾子付き（Ctrl+G 等）はシステムショートカットと衝突するため素通しし、
        // 冒頭コメントのシステムキー契約を守る（↑↓ キーと同型のガード）
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        // オートリピートは消費だけして処理しない（冒頭コメントのトグル系キーの契約）
        if (ke->isAutoRepeat()) return true;
        toggleGReset();
        return true;
    }
    case Qt::Key_R: {
        // 区間マーカーのみクリア（再生位置・再生状態は維持する）
        // onStop は再生位置を 0 に戻すため別実装
        // 実行中は修飾子の有無に関わらず消費する（↑↓ キーと同挙動）。
        // 修飾子付き（Ctrl+R 等）はシステムショートカットと衝突するため素通しし、
        // 冒頭コメントのシステムキー契約を守る（↑↓ キーと同型のガード）
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        if (m_info.valid) {
            m_inSet  = false;
            m_outSet = false;
            m_inSec  = 0.0;
            m_outSec = m_info.duration;
            updateRangeMarkers();
        }
        return true;
    }
    case Qt::Key_C: {
        // 音声強調（Clarity）の ON/OFF トグル。C は Clarity の頭文字（旧 N キーから直観性のため変更）
        // 実行中は修飾子の有無に関わらず消費する（↑↓ キーと同挙動）。
        // 修飾子付き（Ctrl+C 等）はシステムショートカットと衝突するため素通しし、
        // 冒頭コメントの「Ctrl+C 等は素通し」契約を守る（↑↓ キーと同型のガード）。
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        // オートリピートは消費だけして処理しない（冒頭コメントのトグル系キーの契約）
        if (ke->isAutoRepeat()) return true;
        toggleSpeechEnhance();
        return true;
    }
    case Qt::Key_S: {
        // 字幕（Subtitle）の ON/OFF トグル。C キーと同型のガード
        if (running) return true;
        const auto mods = ke->modifiers() & kModifierMask;
        if (mods != Qt::NoModifier) {
            return QMainWindow::eventFilter(watched, event);
        }
        // オートリピートは消費だけして処理しない（冒頭コメントのトグル系キーの契約）
        if (ke->isAutoRepeat()) return true;
        toggleSubtitle();
        return true;
    }
    case Qt::Key_Question: {
        // キー・マウス操作一覧の表示。メディア操作ではないため running ガードを置かず、
        // 変換・トリムの実行中も開ける（冒頭コメントの例外）。
        // ? は US・JP 配列とも Shift+/ で入力し modifiers() に Shift を含むため、修飾子ガードも置かない
        showShortcutHelp();
        return true;
    }
    default:
        return QMainWindow::eventFilter(watched, event);
    }
}

void MainWindow::seekRelative(int deltaMs)
{
    if (m_info.duration <= 0.0 || deltaMs == 0) return;
    const qint64 durationMs = static_cast<qint64>(m_info.duration * 1000.0);
    const qint64 pos = seekBasePosition();
    // 末尾で止まっているときの前方シークは何もしない。末尾へ丸めて setPosition を呼ぶと、位置が
    // 変わらないのに VideoView の末尾自動一時停止フラグだけが落ち、次の再生要求が先頭へ戻らなくなる
    //（stepFrame と同じ理由。VideoView::setPosition と play() のコメントを参照）
    // 末尾停止時の位置は QMediaPlayer の尺で決まり、ffprobe の尺より短いことがあるため、フラグでも判定する。
    // 保留中のシークがあるときは、起点が末尾ではなく保留値のため、位置だけで判定する
    const bool stoppedAtEnd = m_pendingSeekMs < 0 && m_videoView->isPausedAtEnd();
    if (deltaMs > 0 && (stoppedAtEnd || pos >= durationMs)) return;
    const qint64 newPos = qBound(qint64(0), pos + deltaMs, durationMs);
    requestSeek(newPos);
}

void MainWindow::stepFrame(int dir)
{
    // フレームレート不明（音声のみ、ffprobe 取得失敗）では移動先を決められないため何もしない
    if (m_info.duration <= 0.0 || m_info.frameRate <= 0.0) return;

    // 現在フレーム番号を復元し、隣のフレームの「中央時刻」へシークする。
    // position() は PTS を ms へ切り捨てた値のため、+1 で切り捨て分を補正してから
    // フレーム長で割る。目標を境界ではなく中央（+0.5 フレーム）に置くのは、ms 丸めで
    // 隣のフレームへ落ちるのを防ぐためだ。FFmpeg バックエンドは目標以前で最新の PTS を
    // 持つフレームを表示するため、中央を指せば移動先は必ず当該フレームになる
    const double frameMs = 1000.0 / m_info.frameRate;
    // 末尾判定と番号の逆算には映像ストリーム尺を使う。音声が映像より長いコンテナでは末尾自動一時停止で
    // position がコンテナ尺（映像終端より後）へ固定されるため、映像尺へクランプしてから逆算する。
    // クランプ後の idx は映像終端を指す。戻る入力を受けると最終フレームへ移る
    const qint64 videoDurationMs = static_cast<qint64>(m_info.videoDuration * 1000.0);
    const qint64 pos = std::min(seekBasePosition(), videoDurationMs);
    const qint64 idx = static_cast<qint64>(std::floor(static_cast<double>(pos + 1) / frameMs));
    const double targetMs = (static_cast<double>(idx + dir) + 0.5) * frameMs;
    // 先頭より前・末尾以降へは移動しない。範囲外を丸めて setPosition を呼ぶと、位置が変わらないのに
    // VideoView の末尾自動一時停止フラグだけが落ち、次の再生要求が先頭へ戻らなくなるためだ
    //（VideoView::setPosition と play() のコメントを参照）。先頭・末尾での無駄なシークも省ける。
    // 一時停止より前に判定するのは、移動しない入力で再生状態だけ変えないためだ
    if (targetMs < 0.0 || targetMs >= static_cast<double>(videoDurationMs)) return;

    // コマ送りは静止画の確認操作のため、再生中なら先に一時停止する（MPC-HC・mpv と同じ挙動）
    m_videoView->pause();
    requestSeek(static_cast<qint64>(std::llround(targetMs)));
}

void MainWindow::changePlaybackRate(qreal delta)
{
    if (m_info.duration <= 0.0) return;
    // 浮動小数点の累積誤差を抑えるため 0.01 単位に丸める
    const qreal next = std::round((m_playbackRate + delta) * 100.0) / 100.0;
    m_playbackRate = qBound(kPlaybackRateMin, next, kPlaybackRateMax);
    m_videoView->setPlaybackRate(m_playbackRate);
    updateSpeedDisplay();
    m_gResetActive = false;
}

void MainWindow::updateSpeedDisplay()
{
    m_speedLabel->setText(kSpeedPrefix + QString::asprintf("x%.2f", m_playbackRate));
}

void MainWindow::changeVolume(qreal delta)
{
    // 浮動小数点の累積誤差を抑えるため 0.01 単位に丸める
    const qreal next = std::round((m_volume + delta) * 100.0) / 100.0;
    m_volume = qBound(qreal(0.0), next, qreal(1.0));
    m_videoView->setVolume(m_volume);
    updateVolumeDisplay();
    m_gResetActive = false;
}

void MainWindow::updateVolumeDisplay()
{
    m_volumeLabel->setText(kVolumePrefix + QString::asprintf("%.0f%%", m_volume * 100.0));
}

void MainWindow::toggleSpeechEnhance()
{
    m_speechEnhanceEnabled = !m_speechEnhanceEnabled;
    m_videoView->setSpeechEnhanceEnabled(m_speechEnhanceEnabled);
    updateSpeechEnhanceDisplay();
    m_gResetActive = false;
}

void MainWindow::updateSpeechEnhanceDisplay()
{
    m_speechEnhanceLabel->setText(kSpeechEnhancePrefix + (m_speechEnhanceEnabled ? "ON" : "OFF"));
    if (m_actClarity) {
        QSignalBlocker block(m_actClarity);
        m_actClarity->setChecked(m_speechEnhanceEnabled);
    }
}

bool MainWindow::ensureSubtitleModel()
{
    if (QFile::exists(m_modelPath)) return true;

    if (m_modelUrl.isEmpty()) {
        // 設定でパス指定したモデルが実在しない。利用者が直すべき設定ミスのため取得しない
        qWarning() << "MainWindow: 指定された字幕モデルが見つからない:" << m_modelPath;
        m_subtitleFailed = true;
        return false;
    }
    if (m_modelDownloader->isRunning()) return false;

    const QString name = QFileInfo(m_modelPath).fileName();
    const auto answer = QMessageBox::question(this, "字幕モデルのダウンロード",
        QString("字幕には音声認識モデルが必要です。\n"
                "%1 を今すぐダウンロードしますか？\n\n"
                "初回だけ数百 MB の通信が発生します。\n"
                "保存先：%2").arg(name, QFileInfo(m_modelPath).absolutePath()));
    if (answer != QMessageBox::Yes) {
        // ダイアログ表示中はネストイベントループが回り、ffprobe 完了や IPC の読込が
        // startSubtitleTranscription を再入させて m_subtitleFailed を立て得る。
        // 断った時点でその失敗状態は捨て、呼び出し元が字幕を OFF へ戻せるようにする
        m_subtitleFailed = false;
        return false;
    }

    m_subtitleFailed       = false;
    m_modelDownloadPercent = 0;
    m_modelDownloader->start(QUrl(m_modelUrl), m_modelPath);
    return false;
}

void MainWindow::toggleSubtitle()
{
    m_subtitleEnabled = !m_subtitleEnabled;
    if (m_subtitleEnabled) {
        // モデルが未取得ならダウンロードを始め、完了時のハンドラが生成へ進める。
        // 利用者が取得を断った場合は字幕を OFF へ戻す
        if (!ensureSubtitleModel()) {
            if (!m_modelDownloader->isRunning() && !m_subtitleFailed) {
                m_subtitleEnabled = false;
            }
            updateSubtitleDisplay();
            return;
        }
        startSubtitleTranscription();
    }
    else {
        m_modelDownloader->cancel();
        m_modelDownloadPercent = -1;
        stopSubtitleTranscription();
        // 認識に使ったモデルは数百 MB を占めるため、OFF でメモリを返す
        m_subtitleTranscriber->releaseModel();
    }
    updateSubtitleDisplay();
}

void MainWindow::startSubtitleTranscription()
{
    stopSubtitleTranscription();
    if (!m_subtitleEnabled || !m_info.valid || isAudioOnly() || !m_info.hasAudio()) return;
    // モデル取得中はここで見送る。取得完了のハンドラが改めて呼ぶ。
    // ffmpeg が無い場合と、取得中でないのにモデルが無い場合（取得失敗、ロード失敗による削除、
    // パス指定の実体不在の後にファイルを切り替えたとき）は ERR にする。黙って見送ると ON 表示のまま
    // 字幕が出ず、次の S キーの OFF→ON まで再取得も始まらない。表示は呼び出し元が更新する
    if (!isFfmpegAvailable() || !QFile::exists(m_modelPath)) {
        m_subtitleFailed = !isFfmpegAvailable() || !m_modelDownloader->isRunning();
        return;
    }

    SubtitleTranscriber::Params p;
    p.ffmpegPath = m_ffmpegPath;
    p.modelPath  = m_modelPath;
    p.language   = m_subtitleLanguage;
    p.prompt     = m_subtitlePrompt;
    p.cacheDir   = m_subtitleCacheDir;
    // 音声が複数あると、ffmpeg の既定の選択は Qt が再生する音声と一致しないことがある
    if (m_info.audioStreamCount > 1) p.audioStreamIndex = m_info.playbackAudioIndex;
    // 音声抽出中は 0% を出す
    m_subtitlePercent = 0;
    m_subtitleFailed  = false;
    m_subtitleTranscriber->start(p, m_filePath);
}

void MainWindow::stopSubtitleTranscription()
{
    m_subtitleTranscriber->stop();
    m_subtitles.clear();
    m_subtitleShown.clear();
    m_videoView->setSubtitleText(QString());
    m_subtitlePercent = -1;
    m_subtitleFailed  = false;
}

void MainWindow::updateSubtitleDisplay()
{
    QString state;
    if (!m_subtitleEnabled) {
        state = "OFF";
    }
    else if (m_modelDownloadPercent >= 0) {
        state = "DL " + QString::number(m_modelDownloadPercent) + "%";
    }
    else if (m_info.valid && (isAudioOnly() || !m_info.hasAudio())) {
        state = "N/A";
    }
    else if (m_subtitleFailed) {
        state = "ERR";
    }
    else if (m_subtitlePercent >= 0 && m_subtitlePercent < 100) {
        state = QString::number(m_subtitlePercent) + "%";
    }
    else {
        state = "ON";
    }
    m_subtitleLabel->setText(kSubtitlePrefix + state);
    if (m_actSubtitle) {
        QSignalBlocker block(m_actSubtitle);
        m_actSubtitle->setChecked(m_subtitleEnabled);
    }
}

void MainWindow::updateSubtitleOverlay(qint64 ms)
{
    if (!m_subtitleEnabled) return;
    const QString text = m_subtitles.textAt(ms);
    if (text == m_subtitleShown) return;
    m_subtitleShown = text;
    m_videoView->setSubtitleText(text);
}

void MainWindow::handleWheelInput(bool forward, bool shift, bool ctrl)
{
    if (m_runningOp != Operation::None) return;
    if (ctrl) {
        changePlaybackRate(forward ? kPlaybackRateStep : -kPlaybackRateStep);
        return;
    }
    if (shift) {
        changeVolume(forward ? kVolumeStep : -kVolumeStep);
        return;
    }
    const int ms = forward ? m_seekWheelForwardMs : m_seekWheelBackMs;
    if (ms > 0) seekRelative(forward ? ms : -ms);
}

void MainWindow::toggleGReset()
{
    if (m_info.duration <= 0.0) return;
    if (!m_gResetActive) {
        // 1 回目：全リセット（速度 1.00、音量 100%、音声強調 OFF）
        applyPlaybackState(1.0, 1.0);
        m_gResetActive = true;
    }
    else {
        // 2 回目：速度・音量を起動時のデフォルト値（TOML 初回読込値）へ復元
        // 音声強調は永続化しない仕様のため起動時デフォルトは常に OFF
        applyPlaybackState(m_initialPlaybackRate, m_initialVolume);
        m_gResetActive = false;
    }
}

void MainWindow::applyPlaybackState(qreal rate, qreal vol)
{
    // 速度・音量を反映し、音声強調は OFF へ倒す
    // 各 setter 経由で AudioWorker への伝搬も同時に行う
    m_playbackRate = qBound(kPlaybackRateMin, rate, kPlaybackRateMax);
    m_videoView->setPlaybackRate(m_playbackRate);
    updateSpeedDisplay();

    m_volume = qBound(qreal(0.0), vol, qreal(1.0));
    m_videoView->setVolume(m_volume);
    updateVolumeDisplay();

    // 音声強調は常に OFF へ倒す（永続化しない仕様のため復元対象にならない）
    m_speechEnhanceEnabled = false;
    m_videoView->setSpeechEnhanceEnabled(false);
    updateSpeechEnhanceDisplay();
}

QString MainWindow::openDialogStartDir() const
{
    if (!m_filePath.isEmpty()) {
        return QFileInfo(m_filePath).absolutePath();
    }
    return QDir::homePath();
}

// 起動時の透明化を解除する（冪等）
// 初回フレーム契機とタイムアウト契機の両方から呼ばれるため、2 回目以降は何もしない
void MainWindow::restoreWindowOpacity()
{
    if (windowOpacity() >= 1.0) return;
    setWindowOpacity(1.0);
    StartupTrace::mark("opacity_restored");
    emit windowRevealed();
}

void MainWindow::validateFfmpegPath()
{
    if (isFfmpegAvailable()) return;

    // 変換メニューの活性は setUiEnabled が QFile::exists で都度判定するためここでは状態を持たない
    QMessageBox::warning(this, "設定エラー",
        "ffmpeg.exe のパスが見つかりません。\n"
        "実行ファイルと同階層の avply.toml に\n"
        "  [ffmpeg]\n"
        "  path = \"<ffmpeg.exe へのパス>\"\n"
        "を設定してから起動し直してください。");
}

QString MainWindow::waveformCachePath(const QString& inputPath) const
{
    // 入力パスと mtime を組み合わせてハッシュ化する
    // 同一パスでもファイル更新を検出して再生成する仕組み
    const QFileInfo fi(inputPath);
    // 末尾の識別子は波形の生成条件を表す。generateWaveform のフィルタか kWaveformW / kWaveformH を
    // 変えるときは、識別子も変えて新キャッシュへ移行させる
    // 旧キャッシュは別ハッシュ名のまま %TEMP% に残り、起動時の purgeOldWaveformCache が
    // 60 日アクセスのないものを削除する
    const QString key = fi.absoluteFilePath()
        + "@" + QString::number(fi.lastModified().toMSecsSinceEpoch())
        + "|cbrt|sync|thin|track";
    const QString tmpDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    // 再起動後も同じファイル名でキャッシュに当たるよう、シードで値が変わり得る qHash ではなく QCryptographicHash を使う
    const QByteArray digest = QCryptographicHash::hash(
        key.toUtf8(), QCryptographicHash::Md5).toHex();
    return tmpDir + "/avply_wave_" + QString::fromLatin1(digest) + ".png";
}

void MainWindow::startWaveformGeneration(const QString& inputPath)
{
    // 短時間でファイルを切り替えた際に古いプロセスのコールバックが新ファイルへ
    // 誤反映するのを防ぐため、新規生成前に旧プロセスを停止する
    stopWaveformProcess();

    // ffmpeg パスが無効なら波形生成は諦める。シークバーは波形なしのまま
    if (!isFfmpegAvailable()) return;

    const QString cachePath = waveformCachePath(inputPath);

    // キャッシュヒット時は ffmpeg を起動せず即時反映する
    if (QFile::exists(cachePath)) {
        const QPixmap pix(cachePath);
        if (!pix.isNull()) {
            m_seekSlider->setWaveform(pix);
            return;
        }
    }

    m_waveformProcOutPath = cachePath;
    m_waveformProc = Ffmpeg::generateWaveform(
        m_ffmpegPath, inputPath, m_info.playbackAudioIndex, cachePath,
        QSize(kWaveformW, kWaveformH), m_info.duration, this,
        [this, cachePath](bool ok, const QString& /*outputPath*/) {
        m_waveformProc = nullptr;
        m_waveformProcOutPath.clear();
        if (!ok) {
            // 生成失敗は無音動画やデコードエラー等。中央基線にフォールバックする
            m_seekSlider->setBaseline(true);
            return;
        }
        const QPixmap pix(cachePath);
        if (pix.isNull()) {
            m_seekSlider->setBaseline(true);
            return;
        }
        m_seekSlider->setWaveform(pix);
    });
}

void MainWindow::contextMenuEvent(QContextMenuEvent* event)
{
    showContextMenuAt(event->globalPos());
}

void MainWindow::showContextMenuAt(const QPoint& globalPos)
{
    QMenu menu(this);
    menu.setStyleSheet(kMenuStyle);

    // アプリ名・バージョン項目
    // クリックで GitHub のプロジェクトページをブラウザで開く
    QAction* about = menu.addAction(
        QApplication::applicationName() + " v" + QApplication::applicationVersion());
    connect(about, &QAction::triggered, this, []() {
        QDesktopServices::openUrl(QUrl("https://github.com/aviscaerulea/avply"));
    });
    menu.addAction(m_actShortcutHelp);
    menu.addSeparator();

    menu.addAction(m_actOpen);
    menu.addAction(m_actCopyPath);
    menu.addSeparator();
    menu.addAction(m_actConvert);
    menu.addAction(m_actTrim);
    menu.addSeparator();
    menu.addAction(m_actClarity);
    menu.addAction(m_actSubtitle);
    menu.addSeparator();

    QMenu* settings = menu.addMenu("設定");
    settings->setStyleSheet(kMenuStyle);
    settings->addAction(m_actTopmost);
    settings->addAction(m_actSingleInst);
    settings->addAction(m_actPriority);

    // tooltip をメニュー項目に表示するため明示有効化する
    settings->setToolTipsVisible(true);

    menu.exec(globalPos);
}

void MainWindow::showShortcutHelp()
{
    if (!m_shortcutHelp) m_shortcutHelp = new ShortcutHelpDialog(this);
    m_shortcutHelp->show();
    m_shortcutHelp->raise();
    m_shortcutHelp->activateWindow();
}

void MainWindow::onToggleTopmost(bool checked)
{
    Settings::instance().setTopmostWhilePlaying(checked);
    applyTopmostState();
}

void MainWindow::onToggleSingleInstance(bool checked)
{
    // 単一インスタンス強制：トグル時の即時反映はせず、レジストリ保存のみ
    // 既存ウィンドウの IPC サーバ起動状態を変えると状態遷移が複雑化するため、次回起動から有効とする
    Settings::instance().setSingleInstance(checked);
}

void MainWindow::onTogglePriority(bool checked)
{
    // プロセス優先度のトグル即時反映
    // SetPriorityClass はジョブオブジェクト制限やポリシーで失敗することがあるため、
    // 戻り値を確認し失敗時は Settings に保存しない（UI チェックは次回起動時にレジストリ値で整合する）。
    // ※ 失敗時の UI 即時巻き戻しは codereview-issue.local.md に「現状維持」判断で持ち越し
    const DWORD priority = checked ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    if (SetPriorityClass(GetCurrentProcess(), priority)) {
        Settings::instance().setAboveNormalPriority(checked);
    }
    else {
        qWarning("MainWindow: SetPriorityClass(%lu) に失敗しました（GetLastError=%lu）",
                 priority, GetLastError());
    }
}

void MainWindow::applyTopmostState()
{
    // ウィンドウの最前面フラグの切り替え
    // QWindow::setFlag は Qt の windowFlags 状態と Win32 の WS_EX_TOPMOST を同時に更新し、
    // QWidget::setWindowFlag のような再 show を伴わない。Qt の内部状態と Win32 拡張スタイル
    // の不一致を防ぐため SetWindowPos を直接呼ぶより安定する
    const bool wantTopmost = Settings::instance().topmostWhilePlaying() && m_isPlaying;

    // QWindow 未作成時のガード
    QWindow* w = windowHandle();
    if (w) {
        w->setFlag(Qt::WindowStaysOnTopHint, wantTopmost);
    }

    // フラグ更新後に Z オーダーを即時反映する
    // setFlag() は WS_EX_TOPMOST の付与・解除のみで、HWND_TOPMOST 順序へのソート
    // （他アプリより上に持ち上げる）は SetWindowPos を併用する必要がある
    HWND hwnd = reinterpret_cast<HWND>(winId());
    SetWindowPos(hwnd,
                 wantTopmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void MainWindow::loadFileFromIpc(const QString& path)
{
    // 別インスタンスから引数を受け取った時の取り込み口
    // 現在処理中（変換／トリム）なら割り込まずに前面化のみ行う
    if (!path.isEmpty() && m_runningOp == Operation::None && isAcceptedMedia(path) && QFile::exists(path)) {
        loadFile(path);
    }

    // ウィンドウを最前面に持ち上げてユーザに通知する
    // 最小化されている場合は復元してから activate
    if (isMinimized()) showNormal();
    raise();
    activateWindow();
}

void MainWindow::stopWaveformProcess()
{
    if (!m_waveformProc) return;

    // disconnect でコールバック経路を切ってから kill する
    // 同スレッド DirectConnection 想定だが、disconnect により受信側に二度と届かないことを保証する
    disconnect(m_waveformProc, nullptr, this, nullptr);

    // 削除対象パスをローカルに退避して即時クリアする
    const QString stalePath = m_waveformProcOutPath;
    m_waveformProcOutPath.clear();

    m_waveformProc->kill();

    // kill 後にプロセス終端を短時間待つ
    // Windows の DeleteFile は ffmpeg のファイルハンドルが残った状態では失敗するため、
    // QFile::remove より先に確実にプロセスを終了させる必要がある。
    // タイムアウト 1000ms は ffmpeg が SIGKILL 相当を受けて終了するのに十分な実測値
    m_waveformProc->waitForFinished(1000);

    // 親子破棄にも遅延削除にも ~QProcess() の waitForFinished(30000) を実行させないよう、
    // 親から切り離し、終わっていなければ finished まで破棄を遅らせる
    m_waveformProc->setParent(nullptr);
    Ffmpeg::deleteWhenFinished(m_waveformProc);
    m_waveformProc = nullptr;

    // 中途まで書かれた可能性のある PNG を削除する
    // 次回起動時に QFile::exists ヒット → QPixmap が破損ファイルを読み込む事故を防ぐ
    if (!stalePath.isEmpty()) {
        QFile::remove(stalePath);
    }
}

void MainWindow::clearFileDependentUi()
{
    // 前ファイルを入力にしている ffmpeg 子プロセスを止める
    // サムネイルは同期待ちの必要がないため cancelInflight(false) を使う
    // （onEncoderReleaseFile はファイルハンドル解放が目的のため true を渡す。ここは表示の更新が目的）
    stopWaveformProcess();
    stopSubtitleTranscription();
    if (m_thumbExtractor) m_thumbExtractor->cancelInflight(false);
    if (m_seekPreview) m_seekPreview->hide();
    m_hoverPendingSec = -1;

    // シークバーの表示要素を初期状態へ戻す
    // setValue は再生位置シークを誘発しないよう QSignalBlocker で囲う
    {
        QSignalBlocker block(m_seekSlider);
        m_seekSlider->setValue(0);
    }
    m_seekSlider->clearWaveform();
    m_seekSlider->clearRangeMarkers();
    m_seekSlider->clearProgress();

    // ステータスバーのファイル依存ラベルを未読込の表示へ戻す
    m_outputLabel->clear();
    m_posLabel->setText("  --:--:-- / --:--:--");
    m_videoInfoLabel->clear();

    // クリア結果を即時描画する
    // 呼び出し元の loadFile はこの後に旧 probe の waitForFinished(1000) を回すため、
    // 通常の再描画契機（イベントループ復帰）まで待つと最悪 1 秒ほど旧表示が残る。
    // repaint は paintEvent を直接呼ぶだけでイベントを配送しないため、再入の懸念がない
    repaint();
}

// ---- シークバーホバープレビュー ----

void MainWindow::onSeekHoverMoved(int x, int sliderValue)
{
    if (!m_info.valid || m_info.duration <= 0.0) return;
    if (!m_seekPreview) return;

    const double sec      = sliderToSec(sliderValue);
    // ThumbnailExtractor::kQuantSec の粒度に合わせて量子化する。
    // 粒度を変えるなら ThumbnailExtractor 側の定数を変えるだけで両者が連動する
    const int    quantSec = static_cast<int>(sec / ThumbnailExtractor::kQuantSec)
                            * ThumbnailExtractor::kQuantSec;

    m_hoverLastX      = x;
    m_hoverPendingSec = quantSec;

    // ポップアップ位置はマウス追従で即時更新する（内部で show() も行う）
    updateSeekPreviewPosition(x);

    const QString timeText = formatSec(sec);

    // 動画のキャッシュヒット時は同期サムネ反映
    QPixmap cached;
    const bool videoHit = !isAudioOnly()
        && m_thumbExtractor
        && m_thumbExtractor->tryGetCached(quantSec, cached);

    if (videoHit) {
        m_seekPreview->setContent(cached, timeText);
        return;
    }

    // サムネ未取得（音声 or キャッシュミス）：時刻のみ即更新する
    m_seekPreview->setTimeOnly(timeText);

    // probe 未完了時（!m_info.valid）は isAudioOnly() が動画扱いの false を返すため、
    // 旧情報のサムネ抽出が走らないよう valid ガードを併記する
    if (!m_info.valid || isAudioOnly() || !m_thumbExtractor) return;

    // 走行中なら request() 内で破棄される（完走優先）。
    // 走行中ジョブの finished で connect された callback がここを再帰呼びして最新位置を取りに行く
    requestHoverThumbnail();
}

void MainWindow::requestHoverThumbnail()
{
    // onSeekHoverMoved と同じ理由で probe 完了前は弾く
    if (m_hoverPendingSec < 0 || !m_info.valid || isAudioOnly()) return;
    if (!m_thumbExtractor || !m_seekPreview) return;
    if (!m_seekPreview->isVisible()) return;

    const int target = m_hoverPendingSec;
    m_thumbExtractor->request(target,
        [this, target](bool ok, const QPixmap& pix) {
        // 失敗時も、抽出中に最新位置が移っていれば取り直す。同じ位置なら再要求しない
        if (!ok) {
            if (m_hoverPendingSec != target) requestHoverThumbnail();
            return;
        }
        if (!m_seekPreview->isVisible()) return;

        // 完走したサムネは常に表示する（MPC-HC 風：時刻は最新ホバー位置、サムネは多少遅れて追従）。
        // target == m_hoverPendingSec の同期チェックは行わない。マウス移動中に不一致が続いて
        // 何も表示されない事態を避ける
        const int displaySec = (m_hoverPendingSec >= 0) ? m_hoverPendingSec : target;
        m_seekPreview->setContent(pix, formatSec(static_cast<double>(displaySec)));
        updateSeekPreviewPosition(m_hoverLastX);

        // 最新位置が遷移していれば次の取得を投げる（連鎖追従）
        if (m_hoverPendingSec != target) {
            requestHoverThumbnail();
        }
    });
}

void MainWindow::onSeekHoverLeft()
{
    m_hoverPendingSec = -1;
    if (m_thumbExtractor) m_thumbExtractor->cancelInflight(false);
    if (m_seekPreview) m_seekPreview->hide();
}

void MainWindow::updateSeekPreviewPosition(int x)
{
    if (!m_seekPreview || !m_seekSlider) return;
    const QPoint cursorGlobal = m_seekSlider->mapToGlobal(QPoint(x, 0));
    const QRect  sliderGlobal(m_seekSlider->mapToGlobal(QPoint(0, 0)),
                              m_seekSlider->size());
    const QScreen* sc = m_seekSlider->screen();
    const QRect avail = sc ? sc->availableGeometry() : QRect();
    m_seekPreview->showAt(cursorGlobal, sliderGlobal, avail);
}
