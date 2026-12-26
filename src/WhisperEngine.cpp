#include "WhisperEngine.h"
#include "Config.h"
#include <QFile>
#include <QThread>
#include <QStringList>
#include <QDebug>
#include <vector>
#include <exception>
#include <limits>
#include <new>
#include <utility>

#include <whisper.h>
#include <ggml.h>
#include <ggml-backend.h>

namespace {

// whisper / ggml のログを avply.log へ転送するコールバック
// GUI アプリは stderr を持たないため、ライブラリ既定の出力先では診断できない。
// INFO 以下はモデル構成やテンソル配置の詳細で量が多く、常用の診断に要らないため落とす
void logToQt(ggml_log_level level, const char* text, void* /*user*/)
{
    if (level != GGML_LOG_LEVEL_WARN && level != GGML_LOG_LEVEL_ERROR) return;
    qWarning().noquote() << "whisper:" << QString::fromUtf8(text).trimmed();
}

// ggml のバックエンド DLL を 1 回だけ読み込み、結果をログへ残す
// ggml_backend_load_all_from_path() に exe と同階層のディレクトリを渡し、そこの ggml-*.dll だけを走査する。
// 環境変数 GGML_BACKEND_PATH があれば、ggml はそれが指す DLL も追加で読み込む（ggml の仕様で、引数では止められない）。
// 引数なしの ggml_backend_load_all() はカレントディレクトリも探索先に加える。エクスプローラから
// メディアを開くとカレントディレクトリはメディアのフォルダになり、そこに置かれた ggml-*.dll を
// 読み込んでしまう（DLL プランティング）ため使わない。パスは UTF-8 で渡す（ggml が UTF-16 へ変換する）。
// 渡すパスは末尾に区切りを付ける。Config::exeDirectory() はドライブ直下で "D:" のように区切りのない値を返し、
// それはドライブ相対パスのため ggml の探索先がカレントディレクトリへずれるからだ（空のときは足さない。"/" は
// カレントドライブのルートという別の探索先になる）。
// バックエンド DLL が名前で解決する依存 DLL（vulkan-1.dll 等）をカレントディレクトリから読まない保証は、main() の SetDllDirectoryW(L"") が担う。
// ggml-vulkan.dll があっても Vulkan 対応ドライバが無ければロードに失敗して無視され、CPU バックエンドだけが残る。
// どのバックエンドが有効かは GPU 利用の可否を切り分ける唯一の手掛かりのため、必ず記録する
void loadBackendsOnce()
{
    static bool loaded = false;
    if (loaded) return;
    loaded = true;

    QString dir = Config::exeDirectory();
    if (!dir.isEmpty()) dir += '/';
    ggml_backend_load_all_from_path(dir.toUtf8().constData());

    QStringList names;
    const size_t count = ggml_backend_reg_count();
    for (size_t i = 0; i < count; ++i) {
        names << QString::fromUtf8(ggml_backend_reg_name(ggml_backend_reg_get(i)));
    }
    qWarning().noquote() << "WhisperEngine: backends=" << names.join(',');
}

} // namespace

WhisperEngine::WhisperEngine(QObject* parent)
    : QObject(parent)
{
    // ログ経路の差し替えはプロセス全体に効くため、バックエンドのロードより前に済ませる
    whisper_log_set(logToQt, nullptr);
    ggml_log_set(logToQt, nullptr);
}

WhisperEngine::~WhisperEngine()
{
    releaseModel();
}

void WhisperEngine::releaseModel()
{
    whisper_context* ctx = std::exchange(m_ctx, nullptr);
    m_loadedModelPath.clear();
    if (!ctx) return;
    try {
        whisper_free(ctx);
    }
    catch (const std::exception& e) {
        disable(e);
    }
}

void WhisperEngine::disable(const std::exception& e)
{
    qWarning() << "WhisperEngine: 例外のため、再起動まで字幕の認識を止める:" << e.what();
    m_ctx = nullptr;
    m_loadedModelPath.clear();
    m_disabled = true;
}

bool WhisperEngine::ensureModel(const QString& modelPath)
{
    if (m_ctx && m_loadedModelPath == modelPath) return true;

    releaseModel();
    if (m_disabled) return false;
    loadBackendsOnce();

    // CPU バックエンドが無いと whisper の初期化は内部の GGML_ASSERT で abort する（例外ではないため捕捉できない）。
    // 初期化へ進まず失敗で終える。モデルの破損ではないため modelLoadFailed は出さない
    // （出すと呼び出し側が正常なモデルを削除する）
    if (ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU) == nullptr) {
        qWarning() << "WhisperEngine: CPU バックエンド（ggml-cpu.dll）を読めず whisper を初期化できない";
        return false;
    }

    whisper_context_params cparams = whisper_context_default_params();
    // 利用可能な GPU バックエンドがあれば使う。無ければ whisper が CPU へ落とす
    cparams.use_gpu = true;

    m_ctx = whisper_init_from_file_with_params(modelPath.toUtf8().constData(), cparams);
    if (!m_ctx) {
        qWarning() << "WhisperEngine: モデルのロードに失敗:" << modelPath;
        emit modelLoadFailed(modelPath);
        return false;
    }
    m_loadedModelPath = modelPath;
    return true;
}

void WhisperEngine::transcribe(quint64 jobId, const QString& modelPath,
                               const QString& pcmPath, const QString& language,
                               const QString& prompt)
{
    m_jobId = jobId;
    // キューで待つ間に取り消されたジョブは、モデルのロードにも入らず終える
    if (jobId <= m_cancelBelow.load(std::memory_order_relaxed)) {
        emit finished(jobId, false);
        return;
    }

    bool ok = false;
    try {
        ok = recognize(modelPath, pcmPath, language, prompt);
    }
    catch (const std::bad_alloc&) {
        qWarning() << "WhisperEngine: メモリ不足で認識を中断:" << pcmPath;
        releaseModel();
    }
    catch (const std::exception& e) {
        disable(e);
    }
    emit finished(jobId, ok);
}

bool WhisperEngine::isLanguageAccepted(const QString& language) const
{
    if (language == "auto" || !whisper_is_multilingual(m_ctx)) return true;
    if (whisper_lang_id(language.toUtf8().constData()) >= 0) return true;
    qWarning() << "WhisperEngine: [subtitle].language に未知の言語コードを指定:" << language;
    return false;
}

bool WhisperEngine::recognize(const QString& modelPath, const QString& pcmPath,
                              const QString& language, const QString& prompt)
{
    if (!ensureModel(modelPath)) return false;
    if (!isLanguageAccepted(language)) return false;
    if (abortCb(this)) return false;

    // PCM を float 列の領域へ直接読む。一時バッファへ読んでから複製すると、長尺で PCM 全体の
    // 2 倍が一時的に常駐するためだ。PCM は抽出が終わった通常ファイルのため、サイズを事前に検証できる。
    // whisper_pcm_to_mel の n_samples が int のため、int に収まらない PCM（16kHz で約 37 時間超）は認識できず拒否する。
    // 呼び出し側が停止時に削除できるよう、読み終えた時点でファイルを閉じる（QFile のスコープ）
    std::vector<float> samples;
    {
        QFile f(pcmPath);
        if (!f.open(QIODevice::ReadOnly)) {
            qWarning() << "WhisperEngine: PCM を開けない:" << pcmPath;
            return false;
        }
        const qint64 bytes = f.size();
        if (bytes <= 0 || (bytes % static_cast<qint64>(sizeof(float))) != 0) {
            qWarning() << "WhisperEngine: PCM のサイズが float 列として不正:" << bytes;
            return false;
        }
        if (bytes / static_cast<qint64>(sizeof(float)) > std::numeric_limits<int>::max()) {
            qWarning() << "WhisperEngine: PCM のサンプル数が whisper の上限（int）を超える:" << bytes;
            return false;
        }
        samples.resize(static_cast<size_t>(bytes) / sizeof(float));
        if (f.read(reinterpret_cast<char*>(samples.data()), bytes) != bytes) {
            qWarning() << "WhisperEngine: PCM の読み込みに失敗:" << pcmPath;
            return false;
        }
    }

    if (abortCb(this)) return false;

    whisper_full_params params = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    // 認識は本スレッドを占有するが、GUI thread と audio thread を圧迫しないよう 1 本残す
    params.n_threads = qMax(1, QThread::idealThreadCount() - 1);
    // ライブラリ側の標準出力への表示はすべて止め、結果はコールバックだけで受け取る
    params.print_special    = false;
    params.print_progress   = false;
    params.print_realtime   = false;
    params.print_timestamps = false;
    params.translate        = false;
    params.no_timestamps    = false;

    // language と initial_prompt は params が const char* で保持し、whisper_full が実行中ずっと
    // 参照する。いずれも QByteArray をこのスコープで保持して寿命を合わせる
    const QByteArray lang = language.toUtf8();
    params.language = lang.constData();

    // 事前文脈を与えて固有名詞や専門用語へ認識を寄せる
    // carry_initial_prompt を立てるのは、既定の false では 30 秒のデコード窓ごとに
    // 直前の認識結果が文脈を埋め、長い録画の後半で用語のヒントが消えるためだ。
    // 代償として直前のテキストへの条件付けは弱まるが、会議録では用語の一貫性を優先する
    const QByteArray promptUtf8 = prompt.toUtf8();
    if (!promptUtf8.isEmpty()) {
        params.initial_prompt       = promptUtf8.constData();
        params.carry_initial_prompt = true;
    }

    params.new_segment_callback           = &WhisperEngine::newSegmentCb;
    params.new_segment_callback_user_data = this;
    params.progress_callback              = &WhisperEngine::progressCb;
    params.progress_callback_user_data    = this;
    params.abort_callback                 = &WhisperEngine::abortCb;
    params.abort_callback_user_data       = this;

    // mel スペクトログラムを先に default state へ作り、PCM の領域を解放してから認識に入る
    // whisper_full は samples を冒頭の mel 計算にしか使わず、認識ループは default state の mel だけを読む。
    // 認識は CPU では数十分かかるため、その間に不要な PCM（1 時間あたり約 230MB）を抱えないよう、
    // mel の完成後に領域を返す。n_threads は whisper_full が内部の mel 計算に使う値と同じ params.n_threads を渡す。
    // この手順は whisper.cpp v1.9.4 の次の挙動に依存する（whisper.h には明文化されていない）。
    // - whisper_full に n_samples == 0 を渡すと mel 計算を飛ばし、default state にある既存の mel で認識する
    // - token_timestamps と vad が既定の false のため、whisper_full が samples を読む経路は mel 計算だけになる
    // CMakeLists.txt の GIT_TAG を上げるときは、whisper_full（vad の分岐）と whisper_full_with_state
    // （mel 計算と token_timestamps の samples 参照）でこの 2 点が保たれているかを確かめる。
    // 副作用として default state の mel は次の認識か releaseModel（whisper_free）まで残る
    if (whisper_pcm_to_mel(m_ctx, samples.data(), static_cast<int>(samples.size()), params.n_threads) != 0) {
        qWarning() << "WhisperEngine: mel スペクトログラムの計算に失敗:" << pcmPath;
        return false;
    }
    std::vector<float>().swap(samples);

    if (abortCb(this)) return false;

    const int rc = whisper_full(m_ctx, params, nullptr, 0);
    const bool cancelled = abortCb(this);
    if (rc != 0 && !cancelled) {
        qWarning() << "WhisperEngine: 認識に失敗 rc=" << rc;
    }
    return rc == 0 && !cancelled;
}

void WhisperEngine::newSegmentCb(whisper_context* ctx, whisper_state* /*state*/,
                                 int nNew, void* user)
{
    auto* self = static_cast<WhisperEngine*>(user);
    const int n = whisper_full_n_segments(ctx);
    for (int i = n - nNew; i < n; ++i) {
        const QString text = QString::fromUtf8(whisper_full_get_segment_text(ctx, i)).trimmed();
        if (text.isEmpty()) continue;
        SubtitleCue cue;
        // whisper の区間時刻はセンチ秒。SubtitleCue はミリ秒
        cue.startMs = whisper_full_get_segment_t0(ctx, i) * 10;
        cue.endMs   = whisper_full_get_segment_t1(ctx, i) * 10;
        cue.text    = text;
        emit self->cueAdded(self->m_jobId, cue);
    }
}

void WhisperEngine::progressCb(whisper_context* /*ctx*/, whisper_state* /*state*/,
                               int progress, void* user)
{
    auto* self = static_cast<WhisperEngine*>(user);
    // 100% は finished の受信で確定させるため、進捗の上限は 99 に抑える
    emit self->progressChanged(self->m_jobId, qBound(0, progress, 99));
}

bool WhisperEngine::abortCb(void* user)
{
    auto* self = static_cast<WhisperEngine*>(user);
    return self->m_jobId <= self->m_cancelBelow.load(std::memory_order_relaxed);
}
