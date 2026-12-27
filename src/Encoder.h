#pragma once
#include "FfmpegRunner.h"
#include <QObject>
#include <QString>
#include <QProcess>

// 変換処理モード
enum class EncodeMode {
    Reencode,    // av1_nvenc + libopus 再エンコード（高品質・低速）
    StreamCopy,  // -c copy ストリームコピー（高速・キーフレーム単位カット。flac だけは可逆で再圧縮）
};

// ffmpeg に渡す変換パラメータ
struct EncodeParams {
    EncodeMode mode = EncodeMode::Reencode;
    QString inputPath;
    QString outputPath;
    double inSec = 0.0;        // カット開始位置（秒）
    double outSec = 0.0;       // カット終了位置（秒）
    bool hasVideo = true;      // 入力に映像ストリームを含むか（false なら音声のみ）
    QString videoCodec;        // 入力映像のコーデック名（ffprobe の表記。例: av1, h264）
    bool inputIsRgb = false;   // 入力映像の画素形式が RGB 系か（出力の色空間の指定に使用）
    QList<StreamInfo> streams; // 入力のストリーム（出力に残すトラックの選択に使用）
    bool allowOverwrite = false; // 出力先が既存でも置換上書きを許可する（入力名が _mod 形式のとき）
};

// ffmpeg による変換・トリムを管理するクラス
// 再エンコード / ストリームコピーの開始・中断・進捗通知を担う
class Encoder : public QObject {
    Q_OBJECT
public:
    explicit Encoder(const QString& ffmpegPath, QObject* parent = nullptr);
    ~Encoder() override;

    // 変換を開始する
    void encode(const EncodeParams& params);

    // 変換を中断する
    void cancel();

    // 走行中の ffmpeg プロセスの終了待ち
    // 既に停止済みなら即時 true。タイムアウトすると false。デストラクタの終了応答性確保用
    bool waitForFinished(int timeoutMs);

    bool isRunning() const;

signals:
    // 進捗変化（0〜100）
    void progressChanged(int pct);

    // 変換完了。ok=false の場合は err にエラー内容が入る（ユーザによる中止では空文字）
    void finished(bool ok, const QString& outputPath, const QString& err);

    // 同名上書きの退避リネーム直前通知
    // path を開いているファイルハンドル（再生中プレイヤー等）の解放を呼び出し側へ依頼する。
    // 同一スレッドの direct 接続で同期実行される前提
    void releaseFileRequested(const QString& path);

private slots:
    void onReadyReadOutput();
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);

private:
    QString m_ffmpegPath;
    QProcess* m_process = nullptr;
    EncodeParams m_params;
    double m_totalDuration = 0.0; // out - in（秒）
    bool m_cancelled = false;     // ユーザによる cancel() 呼び出しフラグ
    QString m_tempPath;           // %TEMP% 内の一時出力パス
    QString m_outputTail;         // ffmpeg の merged 出力末尾（失敗時のエラー説明に使用）
};
