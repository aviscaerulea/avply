#include "FfmpegRunner.h"
#include <QProcess>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QRegularExpression>
#include <QFileInfo>
#include <QFile>
#include <QDir>
#include <QObject>
#include <algorithm>
#include <cmath>
#include <optional>

namespace Ffmpeg {

namespace {

constexpr const char* kDemuxErrorText = "Error during demuxing";
constexpr double kWaveformThinMinSec = 600.0;

// 入力の読み取りエラーのうち、データ破損以外によるものの判定
bool hasDemuxIoError(const QString& output)
{
    // ogg と opus は、末尾に余分なデータが付いたファイルを最後まで読めたときも、同じ文言を理由 Invalid data で出力する
    static const QRegularExpression re(
        QString::fromLatin1(kDemuxErrorText) + QStringLiteral(": (?!Invalid data found)"));
    return re.match(output).hasMatch();
}

// JSON 値を double として取り出す
// ffprobe は通常 bit_rate / sample_rate 等を文字列で返すが、
// 一部のソース・コーデックでは数値型で返ることがある。
// どちらの型でも欠落（0.0）と本来 0 を区別せずに扱う
double jsonToDouble(const QJsonValue& v)
{
    if (v.isDouble()) return v.toDouble();
    if (v.isString()) return v.toString().toDouble();
    return 0.0;
}

// JSON 値を int として取り出す
// jsonToDouble と同じく、ffprobe のフィールド型ゆらぎを吸収する
int jsonToInt(const QJsonValue& v)
{
    if (v.isDouble()) return v.toInt();
    if (v.isString()) return v.toString().toInt();
    return 0;
}

// ストリームの尺（秒）を取り出す
// matroska / webm は stream 直下の duration を持たず、代わりに tags の DURATION へ
// "HH:MM:SS.nnnnnnnnn" 形式で入れる。両方の置き場を見ないと、音声が映像より長いコンテナで
// 映像ストリームの尺を取り損ねる。どちらも無ければ 0.0 を返す
double streamDuration(const QJsonObject& stream)
{
    const double direct = jsonToDouble(stream["duration"]);
    if (direct > 0.0) return direct;

    // タグ名は muxer により大小文字が揺れるため、大小文字を区別せず DURATION を探し、値が時分秒形式のときだけ採る
    const QJsonObject tags = stream["tags"].toObject();
    static const QRegularExpression re(
        R"(^(\d+):(\d{1,2}):(\d{1,2}(?:\.\d+)?)$)");
    for (auto it = tags.begin(); it != tags.end(); ++it) {
        if (it.key().compare("DURATION", Qt::CaseInsensitive) != 0) continue;
        const auto m = re.match(it.value().toString());
        if (!m.hasMatch()) break;
        return m.captured(1).toDouble() * 3600.0
             + m.captured(2).toDouble() * 60.0
             + m.captured(3).toDouble();
    }
    return 0.0;
}

// ffprobe の JSON のストリーム 1 本から StreamInfo を組み立てる
std::optional<StreamInfo> parseStream(const QJsonObject& s, bool isCover)
{
    // ffmpeg が識別できない形式では codec_name が無く、復号器の無い音声では sample_fmt が無い
    const QString codec = s["codec_name"].toString();
    if (codec.isEmpty()) return std::nullopt;

    StreamInfo stream;
    stream.index = s["index"].toInt();
    stream.codec = codec;
    const QString type = s["codec_type"].toString();
    if (type == "video") {
        stream.kind = isCover ? StreamInfo::Kind::Cover : StreamInfo::Kind::Video;
    }
    else if (type == "audio") {
        stream.kind = StreamInfo::Kind::Audio;
        stream.decodable = !s["sample_fmt"].toString().isEmpty();
    }
    else if (type == "subtitle") {
        stream.kind = StreamInfo::Kind::Subtitle;
    }
    else {
        return std::nullopt;
    }
    return stream;
}

// ffprobe の JSON 出力から VideoInfo を組み立てる
// probeAsync 内のラムダから呼ぶ純粋関数。Qt 依存は QJson* に限る
VideoInfo parseProbeJson(const QByteArray& jsonBytes, FfmpegResult& result)
{
    VideoInfo info;
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        result = {false, "ffprobe JSON パースエラー：" + parseError.errorString()};
        return info;
    }

    const QJsonObject root = doc.object();
    const QJsonObject fmt = root["format"].toObject();
    info.duration = jsonToDouble(fmt["duration"]);

    // 映像・音声ストリームの情報を取得（最初に見つかったものを採用）
    // カバー画像（attached_pic）は映像とみなさない
    const QJsonArray streams = root["streams"].toArray();
    bool gotVideo = false;
    bool gotAudio = false;
    bool gotDefaultAudio = false;
    for (const QJsonValue& v : streams) {
        const QJsonObject s = v.toObject();
        const QString type = s["codec_type"].toString();
        const bool isCover = s["disposition"].toObject()["attached_pic"].toInt() != 0;
        if (const auto stream = parseStream(s, isCover)) info.streams.append(*stream);
        if (type == "audio") {
            ++info.audioStreamCount;
            const bool isDefault = s["disposition"].toObject()["default"].toInt() != 0;
            if (info.playbackAudioIndex < 0 || (isDefault && !gotDefaultAudio)) {
                info.playbackAudioIndex = s["index"].toInt();
            }
            gotDefaultAudio = gotDefaultAudio || isDefault;
        }
        if (!gotVideo && type == "video" && !isCover) {
            info.codec = s["codec_name"].toString();
            info.width = s["width"].toInt();
            info.height = s["height"].toInt();
            const QString pixFmt = s["pix_fmt"].toString();
            info.isRgb = pixFmt.contains("rgb") || pixFmt.contains("bgr")
                         || pixFmt.contains("gbr") || pixFmt == "pal8";
            info.videoBitrate = jsonToDouble(s["bit_rate"]);
            // フレームレートは "num/den" 形式の文字列で格納されている
            const QString fr = s["avg_frame_rate"].toString();
            const auto parts = fr.split('/');
            if (parts.size() == 2) {
                const double num = parts[0].toDouble();
                const double den = parts[1].toDouble();
                if (den > 0.0) info.frameRate = num / den;
            }
            // どの置き場にも尺が無いコンテナでは format 尺へ倒す。この場合コマ送りの末尾判定は
            // 従来どおりコンテナ尺基準となり、音声が映像より長いファイルでの空振りは残る
            info.videoDuration = streamDuration(s);
            if (info.videoDuration <= 0.0 || info.videoDuration > info.duration) {
                info.videoDuration = info.duration;
            }
            gotVideo = true;
        }
        else if (!gotAudio && type == "audio") {
            info.audioCodec = s["codec_name"].toString();
            info.audioBitrate = jsonToDouble(s["bit_rate"]);
            info.audioSampleRate = jsonToInt(s["sample_rate"]);
            info.audioChannels = jsonToInt(s["channels"]);
            gotAudio = true;
        }
    }

    info.valid = true;
    result = {true, {}};
    return info;
}

// 波形 PNG を描くフィルタ列の組み立て
QString waveformFilter(int audioStreamIndex, const QSize& size, double durationSec)
{
    QString filter = QStringLiteral("[0:%1]").arg(audioStreamIndex);
    const bool thin = durationSec >= kWaveformThinMinSec;
    if (thin) {
        // showwavespic は全サンプルをメモリに溜めてから描くため、長尺では音量の平均を保って間引く。
        // 1 列あたりのサンプル数の端数を切り捨てて描くので、1 列 4096 サンプル以上を残して横ずれを防ぐ
        const int rate = std::max(1000, static_cast<int>(std::ceil(4096.0 * size.width() / durationSec)));
        filter += QStringLiteral("aresample=16000,aeval=abs(val(ch)):c=same,aresample=%1,aformat=s16p,").arg(rate);
    }
    // showwavespic は音声のある部分だけを全幅に描くため、先頭と途中と末尾の空白を無音で埋めて全長に揃える
    filter += QStringLiteral("aresample=async=1:first_pts=0,");
    if (durationSec > 0.0) {
        filter += QStringLiteral("apad=whole_dur=%1,").arg(QString::number(durationSec, 'f', 6));
    }
    if (thin) {
        filter += QStringLiteral("asetnsamples=n=4096:p=0,");
    }
    // scale=cbrt で小音量サンプルをさらに強調（会議録の小声を浮き上がらせる）、
    // draw=full で各サンプルの画素を直接描く（既定の draw=scale は画素値をスケールして描く）
    filter += QStringLiteral("showwavespic=s=%1x%2:colors=#4080C0:scale=cbrt:draw=full")
        .arg(size.width()).arg(size.height());
    return filter;
}

} // namespace

void connectStartFailureGuard(QProcess* proc, QObject* context,
                              std::function<void()> onFailed)
{
    // 契約・キューイング理由はヘッダ宣言コメント参照
    QObject::connect(proc, &QProcess::errorOccurred, context,
        [proc, onFailed](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;

        // finished 経路と二重発火しないよう、ここで disconnect する
        QObject::disconnect(proc, nullptr, nullptr, nullptr);
        QMetaObject::invokeMethod(proc, [proc, onFailed]() {
            onFailed();
            proc->deleteLater();
        }, Qt::QueuedConnection);
    });
}

void deleteWhenFinished(QProcess* proc)
{
    if (proc->state() == QProcess::NotRunning) {
        proc->deleteLater();
        return;
    }
    QObject::connect(proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        proc, &QObject::deleteLater);
}

bool hasDemuxError(const QString& output)
{
    return output.contains(QLatin1String(kDemuxErrorText));
}

QProcess* probeAsync(
    const QString& ffprobePath,
    const QString& filePath,
    QObject* parent,
    std::function<void(const VideoInfo& info, const FfmpegResult& result)> callback)
{
    const QStringList args = {
        "-v", "error",
        "-print_format", "json",
        "-show_format",
        "-show_streams",
        filePath
    };

    auto* proc = new QProcess(parent);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    QObject::connect(proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        parent,
        [proc, callback](int code, QProcess::ExitStatus status) {
        VideoInfo info;
        FfmpegResult result;
        if (status != QProcess::NormalExit) {
            result = {false, "ffprobe が異常終了しました"};
        }
        else if (code != 0) {
            result = {false, "ffprobe の実行に失敗しました："
                             + QString::fromUtf8(proc->readAllStandardError())};
        }
        else {
            info = parseProbeJson(proc->readAllStandardOutput(), result);
        }
        callback(info, result);
        proc->deleteLater();
    });

    // 起動失敗を捕捉する
    // FailedToStart のとき finished は発火しないため、
    // ここで callback を確実に呼ばないと呼び出し元が永久待機しプロセスもリークする
    connectStartFailureGuard(proc, parent, [callback]() {
        callback(VideoInfo{}, FfmpegResult{false, "ffprobe の起動に失敗しました"});
    });

    proc->start(ffprobePath, args);
    return proc;
}

bool checkAv1Nvenc(const QString& ffmpegPath)
{
    // 結果をプロセス内でキャッシュする
    // -encoders 列挙の結果は ffmpeg バイナリ固定の機能なので変換のたびに列挙し直す必要はない。
    // タイムアウトも 5 秒に短縮して AV ソフト等で ffmpeg が応答しない場合の UI 凍結を抑える
    static QString cachedPath;
    static bool cachedResult = false;
    if (cachedPath == ffmpegPath) return cachedResult;

    // ローカル変数にすると、kill が効かないときスコープ抜けの ~QProcess() が
    // waitForFinished(30000) で GUI thread を止める。ヒープに確保し、終了を確認できなければ
    // deleteWhenFinished で finished まで破棄を遅らせる
    auto* proc = new QProcess;
    proc->setProcessChannelMode(QProcess::MergedChannels);
    proc->start(ffmpegPath, {"-hide_banner", "-encoders"});
    const bool finished = proc->waitForFinished(5000);

    // タイムアウト時はキャッシュせず false を返す（次回呼び出しで再 spawn する）
    // 一時的な遅延による誤判定 false の永続キャッシュを防ぐためで、ffmpeg が常時応答しない
    // 環境では呼び出しのたびに 5〜6 秒のブロックが繰り返される既知の副作用がある
    if (!finished) {
        proc->kill();
        proc->waitForFinished(1000);
        deleteWhenFinished(proc);
        return false;
    }

    const bool available = proc->readAllStandardOutput().contains("av1_nvenc");
    if (proc->exitStatus() == QProcess::NormalExit && proc->exitCode() == 0) {
        cachedResult = available;
        cachedPath = ffmpegPath;
    }
    proc->deleteLater();
    return available;
}

QString ffprobePath(const QString& ffmpegPath)
{
    // 空のときは空を返す。QFileInfo("") の absoluteDir() は CWD になり、CWD（エクスプローラから
    // 開くとメディアのフォルダ）に置かれた ffprobe.exe を起動してしまうためだ。
    // 空のプログラム名は QProcess::start が FailedToStart にし、probeAsync の起動失敗経路で終わる
    if (ffmpegPath.isEmpty()) return QString();
    const QFileInfo fi(ffmpegPath);
    return fi.absoluteDir().filePath("ffprobe.exe");
}

QProcess* generateWaveform(
    const QString& ffmpegPath,
    const QString& inputPath,
    int audioStreamIndex,
    const QString& outputPath,
    const QSize& size,
    double durationSec,
    QObject* parent,
    std::function<void(bool ok, const QString& outputPath)> callback)
{
    const QStringList args = {
        "-y",
        "-i", inputPath,
        "-lavfi", waveformFilter(audioStreamIndex, size, durationSec),
        "-frames:v", "1",
        outputPath
    };

    auto* proc = new QProcess(parent);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    QObject::connect(proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        parent,
        [proc, outputPath, callback](int code, QProcess::ExitStatus status) {
        // 正常終了し、データ破損以外の読み取りエラーがなく、出力 PNG 実体を確認できたときのみ ok=true で通知する
        const QString output = QString::fromUtf8(proc->readAllStandardOutput());
        const bool ok = (status == QProcess::NormalExit
                         && code == 0
                         && !hasDemuxIoError(output)
                         && QFile::exists(outputPath));
        if (!ok) QFile::remove(outputPath);
        callback(ok, ok ? outputPath : QString());
        proc->deleteLater();
    });

    // 起動失敗を捕捉する
    // FailedToStart のとき finished は発火しないため、
    // ここで callback を確実に呼ばないとプロセスがリークし callback も不発になる
    connectStartFailureGuard(proc, parent, [callback]() {
        callback(false, QString());
    });

    proc->start(ffmpegPath, args);
    return proc;
}

} // namespace Ffmpeg
