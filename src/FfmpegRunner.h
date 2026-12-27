#pragma once
#include <QList>
#include <QString>
#include <QSize>
#include <functional>

class QObject;
class QProcess;

// メディアファイル内のストリーム 1 本の情報
struct StreamInfo {
    enum class Kind { Video, Cover, Audio, Subtitle };
    int index = 0;           // ファイル内のストリーム番号（ffmpeg の -map 0:<番号>）
    Kind kind = Kind::Video; // カバー画像（attached_pic）は Video と区別する
    QString codec;           // コーデック名（例: aac, mov_text）
    bool decodable = true;   // 音声を ffmpeg が復号できるか（音声以外は常に true）
};

// メディアファイル（動画・音声）の基本情報
// 取得できない数値フィールドは 0（playbackAudioIndex は -1）、文字列フィールドは空文字となる
struct VideoInfo {
    double duration = 0.0;     // 総再生時間（秒）
    int width = 0;
    int height = 0;
    double frameRate = 0.0;    // 映像フレームレート（fps）
    // 映像ストリームの尺（秒）。音声が映像より長いコンテナでは duration（format 尺）より短い。
    // コマ送りの末尾判定と、シーク後に映像フレームを待つかの判定に使う。ffprobe がどの置き場にも尺を持たないコンテナでは
    // format 尺を入れる。映像があり duration > 0 なら 0 < videoDuration <= duration が成り立つ
    double videoDuration = 0.0;
    QString codec;             // 映像コーデック名（例: av1, h264）
    bool isRgb = false;        // 映像の画素形式が RGB 系（パレットを含む）か
    double videoBitrate = 0.0; // 映像ビットレート（bps）
    QString audioCodec;        // 再生する音声のコーデック名（例: aac, opus）
    double audioBitrate = 0.0; // 再生する音声のビットレート（bps）
    int audioSampleRate = 0;   // 再生する音声のサンプリングレート（Hz）
    int audioChannels = 0;     // 再生する音声のチャンネル数
    // Qt が再生する音声のストリーム番号（ffmpeg の 0:<番号>）。音声がなければ -1。
    // Qt は default フラグ付きの最初の音声を選び、なければ先頭の音声を選ぶ
    int playbackAudioIndex = -1;
    int audioStreamCount = 0;  // 音声ストリームの本数（ffmpeg が形式を識別できないものも含む）
    QList<StreamInfo> streams; // 映像、カバー画像、音声、字幕のストリーム（ffmpeg が形式を識別できたものだけ）
    bool valid = false;

    // 再生する音声があり、ffmpeg がその形式を識別できたか
    // 「音声のみか（映像なしか）」とは別軸の判定。波形生成可否などに使う
    bool hasAudio() const { return !audioCodec.isEmpty(); }
};

// ffprobe/ffmpeg 実行結果
struct FfmpegResult {
    bool ok = false;
    QString err;
};

// ffprobe/ffmpeg 実行ユーティリティ
namespace Ffmpeg {
    // QProcess の起動失敗（FailedToStart）を捕捉する共通ガード
    // FailedToStart 時に proc の全接続を切り、onFailed をキューイングして start() の
    // リターン後に発火させ、実行後に proc を削除予約する。起動成功後の Crashed 等は
    // finished が発火するため対象外。キューイングするのは、Windows の QProcess が
    // CreateProcess 失敗時に errorOccurred を start() のスタック内で同期 emit するため。
    // 同期実行すると呼び出し元の「戻り値 QProcess* をメンバへ代入」より先に
    // callback 内のポインタクリアが走り、削除予約済みポインタがメンバへ書き戻される
    void connectStartFailureGuard(QProcess* proc, QObject* context,
                                  std::function<void()> onFailed);

    // QProcess の破棄予約
    // 終了済みなら deleteLater し、実行中なら finished の発火後に deleteLater する。
    // 実行中のまま破棄すると ~QProcess() の waitForFinished(30000) が呼び出しスレッドを止めるため、
    // kill 後に終了を確認できないプロセスはこの関数で手放す
    void deleteWhenFinished(QProcess* proc);

    // 入力の読み取りが途中で止まったかの判定
    // ffmpeg は入力の読み取りエラーでも、そこまでの分を書いて exit 0 で終わるため、出力の文言で判定する。
    // output は ffmpeg の標準エラー出力で、理由（I/O エラー、データ破損）は区別しない
    bool hasDemuxError(const QString& output);

    // ffprobe で動画情報を非同期取得する
    // QProcess は parent の子として生成され、完了時に callback を呼んだ後 deleteLater される。
    // 戻り値は呼び出し側で保持し、新ファイル読込時の kill キャンセル用ハンドルとして使う
    QProcess* probeAsync(
        const QString& ffprobePath,
        const QString& filePath,
        QObject* parent,
        std::function<void(const VideoInfo& info, const FfmpegResult& result)> callback);

    // av1_nvenc エンコーダが利用可能か確認する
    // ffmpegPath を `-encoders` で同期実行し、結果をプロセス内でキャッシュする。
    // タイムアウト（5 秒）時は false を返す。タイムアウトと ffmpeg の異常終了（クラッシュ、非 0 終了）の
    // 結果はキャッシュせず、次の呼び出しで判定し直す
    bool checkAv1Nvenc(const QString& ffmpegPath);

    // ffmpeg パスから ffprobe パスを生成する（同一ディレクトリを想定）
    // ffmpegPath が空なら空を返す（CWD 基準のパスを作って CWD の実行ファイルを起動しないため）
    QString ffprobePath(const QString& ffmpegPath);

    // 音声波形 PNG を非同期生成する
    // showwavespic フィルタで全長分の波形を 1 枚の PNG に出力する。完了時に callback を呼び出す。
    // audioStreamIndex は描く音声のストリーム番号（ffmpeg の 0:<番号>）。
    // durationSec はメディアの尺（秒）で、音声のない区間は無音として描く。0 以下なら末尾を補わない。
    // 10 分以上のメディアでは、使用メモリを抑えるため音声を間引いて描く。
    // 失敗時（無音動画・ffmpeg 不在・データ破損以外の入力の読み取りエラーなど）は、出力 PNG を残さず
    // callback(false, "") で通知する。データ破損で読み取りが途中で止まっても、ffmpeg が正常終了すれば、
    // 読めた範囲の波形を成功として通知する。
    // QProcess は parent の子オブジェクトとして生成され、finished 後に deleteLater される。
    // 戻り値の QProcess* は途中キャンセル用（kill 呼び出し）として保持できる。
    // -hwaccel は意図的に渡さない。showwavespic は CPU パスで十分高速なため、
    // ThumbnailExtractor と非対称になるが GPU 初期化オーバーヘッドを避ける
    QProcess* generateWaveform(
        const QString& ffmpegPath,
        const QString& inputPath,
        int audioStreamIndex,
        const QString& outputPath,
        const QSize& size,
        double durationSec,
        QObject* parent,
        std::function<void(bool ok, const QString& outputPath)> callback);
} // namespace Ffmpeg
