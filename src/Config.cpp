#include "Config.h"
#define NOMINMAX
#include <windows.h>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTextStream>
#include <QStringConverter>
#include <QDebug>
#include <algorithm>
#include <cmath>
#include <vector>

namespace {

// 値文字列からクォート外の行末コメントを切り捨てる
// TOML 慣習で `speed = 1.25  # コメント` を許容する。
// クォート内の `#` はリテラルとして保持する（パス等での誤切断を防ぐ）。
// `\"` のエスケープに対応する。直前の連続バックスラッシュ個数が奇数なら `"` はエスケープ済みとして
// 扱い、偶数（0 含む）なら通常の閉じクォートとして扱う。これにより Windows パス
// `"C:\\Tools\\ffmpeg.exe"` のように `\\` が連続するケースでも、最後の `"` が誤って
// エスケープ判定されない。クォート未閉じの場合は qWarning で警告する
QString stripInlineComment(const QString& raw)
{
    bool inQuote = false;
    for (int i = 0; i < raw.size(); ++i) {
        const QChar c = raw.at(i);
        if (c == '"') {
            int backslashes = 0;
            for (int j = i - 1; j >= 0 && raw.at(j) == '\\'; --j) {
                ++backslashes;
            }
            if ((backslashes % 2) == 0) {
                inQuote = !inQuote;
            }
        }
        else if (c == '#' && !inQuote) {
            return raw.left(i).trimmed();
        }
    }
    if (inQuote) {
        qWarning() << "Config: unclosed quote detected in value:" << raw;
    }
    return raw;
}

// セクションヘッダ行か判定し、セクション名を抽出する
// [section] 形式（行末コメントを許容）に一致した場合のみ true を返す
bool parseSection(const QString& line, QString& section)
{
    const QString trimmed = line.trimmed();
    if (!trimmed.startsWith('[')) return false;
    const QString header = stripInlineComment(trimmed);
    if (!header.endsWith(']')) return false;
    section = header.mid(1, header.size() - 2).trimmed();
    return !section.isEmpty();
}

// key = "value" 形式の 1 行を解釈する
// コメント（# 始まり）と空行は無視。値はダブルクォートを除去し、行末コメントも切り捨てる
bool parseKeyValue(const QString& line, QString& key, QString& value)
{
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith('#')) return false;

    const int eq = trimmed.indexOf('=');
    if (eq <= 0) return false;

    key = trimmed.left(eq).trimmed();
    QString raw = stripInlineComment(trimmed.mid(eq + 1).trimmed());
    if (raw.size() >= 2 && raw.startsWith('"') && raw.endsWith('"')) {
        raw = raw.mid(1, raw.size() - 2);
    }
    value = raw;
    return !key.isEmpty();
}

// TOML ファイルを読み込み、cfg をセクション単位で上書きする
// ファイル不存在時は何もしない
void mergeFromFile(const QString& path, AppConfig& cfg)
{
    QFile file(path);
    if (!file.exists() || !file.open(QIODevice::ReadOnly | QIODevice::Text)) return;

    QTextStream in(&file);
    in.setEncoding(QStringConverter::Utf8);

    QString section;
    while (!in.atEnd()) {
        const QString line = in.readLine();

        QString sectionName;
        if (parseSection(line, sectionName)) {
            section = sectionName;
            continue;
        }

        QString key, value;
        if (!parseKeyValue(line, key, value)) continue;

        if (section == "ffmpeg" && key == "path") cfg.ffmpegPath = value;

        // 整数値として解釈する。変換失敗時は既定値を保持する
        auto assignInt = [&](int& target) {
            bool ok;
            const int v = value.toInt(&ok);
            if (ok) target = v;
        };
        if (section == "seek" && key == "left_ms")         assignInt(cfg.seekLeftMs);
        if (section == "seek" && key == "right_ms")        assignInt(cfg.seekRightMs);
        if (section == "seek" && key == "shift_left_ms")   assignInt(cfg.seekShiftLeftMs);
        if (section == "seek" && key == "shift_right_ms")  assignInt(cfg.seekShiftRightMs);
        if (section == "seek" && key == "wheel_forward_ms") assignInt(cfg.wheelForwardMs);
        if (section == "seek" && key == "wheel_back_ms")    assignInt(cfg.wheelBackMs);

        // 浮動小数点値として解釈する。変換失敗時と NaN は既定値を保持する
        auto assignDouble = [&](double& target) {
            bool ok;
            const double v = value.toDouble(&ok);
            if (ok && !std::isnan(v)) target = v;
        };
        if (section == "playback" && key == "speed") assignDouble(cfg.playbackSpeed);
        if (section == "window"   && key == "initial_screen_ratio") assignDouble(cfg.initialScreenRatio);
        if (section == "audio"    && key == "volume")               assignDouble(cfg.audioVolume);
        if (section == "audio"    && key == "silence_tone_freq_hz") assignDouble(cfg.silenceToneFreqHz);
        if (section == "audio"    && key == "silence_tone_amp")     assignDouble(cfg.silenceToneAmp);

        // 真偽値（true / false / 1 / 0 を受理。それ以外は無視）
        auto assignBool = [&](bool& target) {
            const QString v = value.trimmed().toLower();
            if (v == "true" || v == "1") {
                target = true;
            }
            else if (v == "false" || v == "0") {
                target = false;
            }
        };
        if (section == "audio" && key == "silence_tone_enabled") assignBool(cfg.silenceToneEnabled);

        // 文字列値（[playback] の HW デコード関連）
        // 空文字を明示すれば Qt 自動選択 / -hwaccel 指定スキップへフォールバックできる
        if (section == "playback" && key == "hw_decoder_priority") cfg.hwDecoderPriority = value;
        if (section == "playback" && key == "thumbnail_hwaccel")   cfg.thumbnailHwaccel  = value;

        // 字幕生成。空指定は「既定のまま」と解釈する（無効な空モデル名を持たせない）
        if (section == "subtitle" && key == "model" && !value.trimmed().isEmpty()) {
            cfg.subtitleModel = value.trimmed();
        }
        if (section == "subtitle" && key == "model_url" && !value.trimmed().isEmpty()) {
            cfg.subtitleModelUrl = value.trimmed();
        }
        if (section == "subtitle" && key == "language" && !value.trimmed().isEmpty()) {
            cfg.subtitleLanguage = value.trimmed();
        }
        // prompt は空指定を「事前文脈なし」として受理する
        // 上のモデル系と違い、空に落としても機能が壊れない。avply.local.toml で
        // avply.toml の指定を打ち消せるようにするため、空チェックを掛けない。
        // trimmed で空白だけの指定も「なし」へ寄せる。前後の空白は認識へ効かないのに、
        // 残すと whisper へ無意味な文脈を渡し、キャッシュも別扱いになってしまう
        if (section == "subtitle" && key == "prompt") cfg.subtitlePrompt = value.trimmed();

        // 字幕の表示色。空指定と QColor が解釈できない値は既定値のままにする
        auto assignColor = [&](QColor& target) {
            const QColor c = QColor::fromString(value.trimmed());
            if (c.isValid()) target = c;
        };
        if (section == "subtitle" && key == "text_color")         assignColor(cfg.subtitleTextColor);
        if (section == "subtitle" && key == "background_color")   assignColor(cfg.subtitleBackgroundColor);
        if (section == "subtitle" && key == "background_opacity") assignDouble(cfg.subtitleBackgroundOpacity);
    }
}

// 設定値を安全範囲にクランプする
// 全 toml ファイル読込後に一度だけ呼ぶ。範囲外の入力が QMediaPlayer や音声出力経路へ渡るのを防ぐ
void clampConfig(AppConfig& cfg)
{
    // 再生速度は MainWindow の Ctrl+↑/↓ と Ctrl+ホイールの速度操作と同じ範囲（0.05〜4.0）に丸める
    cfg.playbackSpeed = std::clamp(cfg.playbackSpeed, 0.05, 4.0);
    // モニタ比率は 0.1〜1.0 にクランプ（0 以下で初期サイズ破綻、1.0 超でタスクバー侵入）
    cfg.initialScreenRatio = std::clamp(cfg.initialScreenRatio, 0.1, 1.0);
    // 音量は AudioWorker が乗算するリニアゲインで、有効範囲 0.0〜1.0 にクランプする。
    // 下流の VideoView::setVolume も同じ範囲へ丸めるため、ここは toml 由来の異常値の水際で弾く役割だ
    cfg.audioVolume = std::clamp(cfg.audioVolume, 0.0, 1.0);
    // サイレンストーン周波数は 20〜20000Hz、振幅は 0.0〜0.01 にクランプ
    // 振幅 0.01（-40dB）は明確に可聴で常用には不適。設定ミス時の保険として上限を低く取る
    cfg.silenceToneFreqHz = std::clamp(cfg.silenceToneFreqHz, 20.0, 20000.0);
    cfg.silenceToneAmp    = std::clamp(cfg.silenceToneAmp, 0.0, 0.01);
    // 字幕背景の不透明度は 0.0〜1.0 にクランプする（範囲外は QColor のアルファとして解釈できない）
    cfg.subtitleBackgroundOpacity = std::clamp(cfg.subtitleBackgroundOpacity, 0.0, 1.0);
}

// scoop デフォルトの ffmpeg.exe パスを返す
QString scoopFallback()
{
    return QDir::homePath() + "/scoop/apps/ffmpeg/current/bin/ffmpeg.exe";
}

// 実行ファイルのパスを解決する
// 明示値が空なら scoop 既定パス → PATH 解決の順に補う。どこにも無ければ空のまま返す。
// scoop 以外（chocolatey、winget、手動配置）でも設定不要で動作させるための順序だ
QString resolveExecutable(const QString& explicitPath, const QString& scoopPath,
                          const QString& executableName)
{
    if (!explicitPath.isEmpty()) return explicitPath;
    if (QFile::exists(scoopPath)) return scoopPath;
    return QStandardPaths::findExecutable(executableName);
}

} // namespace

QString Config::exeDirectory()
{
    std::vector<wchar_t> buf(MAX_PATH);
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (n != 0 && n >= buf.size()) {
        buf.resize(buf.size() * 2);
        n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (n == 0) return QString();

    QString path = QString::fromWCharArray(buf.data(), static_cast<int>(n));
    const int slash = path.lastIndexOf('/');
    const int back  = path.lastIndexOf('\\');
    const int sep   = std::max(slash, back);
    return (sep >= 0) ? path.left(sep) : QString();
}

AppConfig Config::load()
{
    const QString exeDir = Config::exeDirectory();
    AppConfig cfg;

    mergeFromFile(exeDir + "/avply.toml",       cfg);
    mergeFromFile(exeDir + "/avply.local.toml", cfg);

    cfg.ffmpegPath = resolveExecutable(cfg.ffmpegPath, scoopFallback(), "ffmpeg");

    clampConfig(cfg);
    return cfg;
}
