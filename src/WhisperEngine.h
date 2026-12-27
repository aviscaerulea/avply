#pragma once
#include <QObject>
#include <QString>
#include <atomic>
#include <exception>
#include "SubtitleTrack.h"

struct whisper_context;
struct whisper_state;

// whisper.cpp による音声認識エンジン
// 専用スレッドへ moveToThread して使う（AudioWorker と同じ構成）。認識は whisper_pcm_to_mel で
// mel スペクトログラムを default state へ作って PCM を解放したあと、whisper_full の単一呼び出しで
// 完結し、区間が確定するたびコールバックが cueAdded を emit する。
//
// モデルはロードしたまま保持し、同じパスの次の認識で再利用する。ロードは数秒かかるため、
// ファイルを切り替えるたびの再ロードを避ける狙いだ。モデルは数百 MB〜1GB を
// 占めるため、利用側は字幕 OFF で releaseModel() を呼んで返す。このほか、別のパスのモデルを指定されたとき、
// メモリ不足で認識を中断したとき、本オブジェクトの破棄時にも解放する。
//
// ggml のバックエンドは初回ロード時に ggml_backend_load_all_from_path() が、exe と同階層の ggml-*.dll と、
// 環境変数 GGML_BACKEND_PATH があればそれが指す DLL を読み込む（カレントディレクトリは探索しない）。
// ggml-vulkan.dll があり Vulkan 対応ドライバがあれば GPU、無ければ CPU で動く。
// GPU を失うと（ドライバの更新、スリープ復帰など）ggml は C++ 例外を投げ、同じプロセスでは復帰できない。
// 以後の認識はすべて失敗で終え、アプリの再起動まで字幕だけを使えなくする。
// モデルパスは UTF-8 で渡してよい（whisper.cpp が MSVC 向けに UTF-16 へ変換して開く）
class WhisperEngine : public QObject {
    Q_OBJECT
public:
    explicit WhisperEngine(QObject* parent = nullptr);
    ~WhisperEngine() override;

    // jobId 以下のジョブを取り消す
    // 任意のスレッドから呼べる（アトミックな基準値を更新するだけ）。認識中のジョブは abort コールバックで
    // 止まる。モデルのロード、PCM の読み込み、mel 計算は途中では止まらず、次の段階へ進む前の確認で終わる。
    // キュー待ちのジョブは開始せずに終わる。
    // 認識は数分かかるため、停止要求が実行中のジョブにしか効かないと、待ち行列の
    // 古いジョブが後から丸ごと走ってしまう。両方を 1 つの基準値で止める
    void cancelUpTo(quint64 jobId) { m_cancelBelow.store(jobId, std::memory_order_relaxed); }

public slots:
    // pcmPath（16kHz モノラル float32 の生 PCM）を認識する
    // jobId は結果の識別子で、呼び出し側は自分が最後に発行した id 以外の通知を捨てる。
    // モデルが未ロード、または前回と違うパスならロードし直す。
    // prompt は認識を寄せたい固有名詞や専門用語の事前文脈で、空なら何も渡さない
    void transcribe(quint64 jobId, const QString& modelPath, const QString& pcmPath,
                    const QString& language, const QString& prompt);

    // ロード済みモデルを解放してメモリを返す（未ロードなら何もしない）
    void releaseModel();

signals:
    // 区間が 1 件確定したとき発火する
    void cueAdded(quint64 jobId, const SubtitleCue& cue);

    // 認識の進捗が変化したとき発火する（0〜99。100 は finished が確定する）
    void progressChanged(quint64 jobId, int percent);

    // 認識が終了したとき発火する。ok=false は CPU バックエンドの不在・モデルのロード失敗・未知の言語コード・
    // PCM 読み込み失敗・mel 計算失敗・認識失敗・メモリ不足・GPU の喪失・取り消し
    void finished(quint64 jobId, bool ok);

    // モデルのロードに失敗したとき、finished より先に発火する
    // ファイルの削除や再取得はエンジンの責務ではないため、判断を呼び出し側へ委ねる。
    // 中身が壊れたモデルを放置すると、以後は毎回同じ失敗を繰り返して字幕が使えなくなる
    void modelLoadFailed(const QString& modelPath);

private:
    // モデルをロードする（同じパスがロード済みなら何もしない）
    // 初回呼び出しでバックエンド DLL の読み込みと、読み込めたバックエンド名のログ出力も行う
    // CPU バックエンドが無ければ whisper が abort するため、ロードへ進まず false を返す（modelLoadFailed は出さない）
    bool ensureModel(const QString& modelPath);

    // 言語コードをロード済みモデルが受け付けるかの判定
    bool isLanguageAccepted(const QString& language) const;

    // transcribe の本体。取り消しと失敗では false を返す
    bool recognize(const QString& modelPath, const QString& pcmPath,
                   const QString& language, const QString& prompt);

    // モデルを解放せずに手放し、以後の認識を止める
    void disable(const std::exception& e);

    // whisper へ渡すコールバック群（user_data は this）
    // whisper_full の呼び出しスレッド（本オブジェクトの所属スレッド）から同期実行される
    static void newSegmentCb(whisper_context* ctx, whisper_state* state, int nNew, void* user);
    static void progressCb(whisper_context* ctx, whisper_state* state, int progress, void* user);
    static bool abortCb(void* user);

    whisper_context* m_ctx = nullptr;
    QString          m_loadedModelPath;
    bool             m_disabled = false;
    // 取り消しの基準値。この値以下の jobId は実行しない（cancelUpTo のコメント参照）
    std::atomic<quint64> m_cancelBelow{0};
    // 実行中ジョブの識別子。コールバックが emit に添える
    quint64          m_jobId = 0;
};
