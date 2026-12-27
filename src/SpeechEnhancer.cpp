#include "SpeechEnhancer.h"

#include <webrtc/modules/audio_processing/include/audio_processing.h>

#include <QDebug>
#include <algorithm>
#include <vector>

namespace {

// 出力 FIFO 圧縮閾値
// 取り出し済みプレフィックスがこのサンプル数を超えたら先頭詰めして再確保を抑える。
constexpr qsizetype kOutCompactThreshold = 48000; // 約 0.5 秒（48kHz 2ch interleaved 換算で十分小さい）

// APM 入力プリアッテネーション係数（約 -6dB）
// WebRTC AGC2 は VoIP のマイクレベル入力（full-scale から余裕のある音量）を前提に設計されており、
// 既にほぼ full-scale で録れた会議音声をそのまま入れると adaptive ゲインが過剰ブーストし、
// 最終リミッタがピークを 1.0 へハードクリップして単発クリック（プチノイズ）を生む。
// 入力をあらかじめ減衰させて AGC2 が期待する余裕を作ることで、小音量発言の持ち上げを保ったまま
// クリップを根絶する。実測で -6dB ならクリップフレーム 0。
constexpr float kInputPreGain = 0.5f;

// AGC2 適応ブースト上限（dB）
// adaptive_digital.max_gain_db。会議音声の小声は headroom で決まる出力ターゲット
// までの持ち上げで足り、適応ゲインがこの天井に届くことはない。offline 計測で 30/40/50dB の
// いずれでも小声・大声の出力レベル・クリップ指標が完全に一致した。
// 極端な小声向けの保険として中庸な 40dB をコード固定する（toml 非公開）。
constexpr float kMaxGainDb = 40.0f;

// NS（ノイズ抑制）レベル
// ON 時は Moderate 固定。High 以上は声質が削れ、Low ではこもり除去が不足するため中庸を採る。
// 旧 3 段階（標準=Moderate / 強=High）を ON/OFF の 2 値へ簡素化した際、副作用の少ない標準相当へ一本化した。
constexpr auto kNsLevel = webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;

// ON/OFF 切替時の混合の長さ（ms）
// APM は初期化の約 7ms 後に小さな段差を出すため、それを抑えられる長さにする（実測で 5ms では 20ms の約 3 倍の段差が残る）
constexpr int kSwitchBlendMs = 20;

} // namespace

// SpeechEnhancer 実装本体
// webrtc ヘッダの露出を本ファイルに限定するため pimpl とする。
struct SpeechEnhancer::Impl {
    int sampleRate;
    int channels;
    int frameSize; // sampleRate / 100（10ms 分の 1ch サンプル数）
    bool enabled;

    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    webrtc::StreamConfig monoConfig; // (sampleRate, 1ch)

    std::vector<float> monoFrame;    // APM 入力用モノラル作業領域
    std::vector<float> monoFrameOut; // APM 出力用モノラル作業領域
    std::vector<float> inMono;    // ダウンミックス済みで未処理のモノラルサンプル
    std::vector<float> outBuf;    // 処理済み interleaved 出力 FIFO
    qsizetype outRead = 0;

    // ON/OFF 切替時の混合（各 vector は channels 個）
    std::vector<float> lastPulled; // 最後に取り出したフレーム
    std::vector<float> blendFrom;  // 混合の起点になる、切替直前の出力フレーム
    int blendTotal = 0;            // 混合の全フレーム数
    int blendLeft = 0;             // 混合の残りフレーム数

    // ON 用 Config 構築
    // NS / AGC2 / HPF を有効化し、AEC は使わない（再生済み音声のため）。
    webrtc::AudioProcessing::Config buildConfig() const
    {
        webrtc::AudioProcessing::Config c;
        c.pipeline.maximum_internal_processing_rate = 48000;
        c.high_pass_filter.enabled = true;
        c.noise_suppression.enabled = true;
        c.noise_suppression.level = kNsLevel;
        c.gain_controller2.enabled = true;
        c.gain_controller2.adaptive_digital.enabled = true;
        c.gain_controller2.adaptive_digital.max_gain_db = kMaxGainDb;
        // 出力ターゲットレベル（小声の持ち上げ量を支配する）
        // headroom は full-scale から差し引いた値が AGC2 の出力ターゲットになる。値が小さいほど
        // ターゲットが上がり、ターゲット未満の小声ほど強く持ち上がる。大声は既にターゲット以上の
        // ため影響を受けず、クリップ耐性も入力プリアッテネーションで担保されるため変わらない。
        // 当初はクリップフレーム 0 を実測できた 4dB を採用した。しかし ON 時の全体レベルが
        // わずかに高いとの聴感評価により 6dB へ緩めた（持ち上げ量 -2dB）。
        // ターゲットを下げる方向の変更のためクリップ耐性は 4dB 時より安全側に働く。
        // initial_gain は既定 15dB から控えめにして再生直後の過大ブーストを避ける。
        c.gain_controller2.adaptive_digital.headroom_db = 6.0f;
        c.gain_controller2.adaptive_digital.initial_gain_db = 6.0f;
        // ゲイン収束速度の上限（小声発話冒頭の立ち上がりを速める）
        // 既定 6dB/s では小声を +24dB 持ち上げるのに約 4 秒かかり、発話冒頭がゲイン追従に
        // 間に合わず聞こえない。レートリミッタを大きく開放してゲインが目標へほぼ即座に追従するようにする。
        // 速めても offline 計測でクリップフレーム 0・maxDisc 不変のためクリックは再発しない（実測）。
        // 100dB/s 以上は全体平均が頭打ち（実質の律速は AGC 内部の小声検知レイテンシ）だが、
        // 各発話冒頭の追従を可能な限りタイトにするため余裕を持って 300dB/s を採る。
        c.gain_controller2.adaptive_digital.max_gain_change_db_per_second = 300.0f;
        // fixed_digital は使わない（明示的に 0 固定）
        // adaptive ゲインの後・最終リミッタの前に効く固定ブーストで、APM のリミッタが
        // ピークを 1.0 へハードクリップして単発クリックを生む決定的要因だった。実測で
        // fixed +3/+6dB は入力プリアッテネーション併用でも再クリップしたため恒久的に無効化する。
        c.gain_controller2.fixed_digital.gain_db = 0.0f;
        return c;
    }

    // interleaved 1 フレームのモノラルダウンミックス
    // channels 全チャンネルの平均を返す。
    float downmix(const float* frame) const
    {
        if (channels == 1) {
            return frame[0];
        }
        float sum = 0.0f;
        for (int c = 0; c < channels; ++c) {
            sum += frame[c];
        }
        return sum / static_cast<float>(channels);
    }

    // 出力 FIFO 圧縮
    // 取り出し済みプレフィックスを破棄して先頭へ詰める。
    void compactOut()
    {
        if (outRead == 0) {
            return;
        }
        const qsizetype remain = std::max<qsizetype>(0, static_cast<qsizetype>(outBuf.size()) - outRead);
        if (remain > 0) {
            std::move(outBuf.begin() + outRead, outBuf.end(), outBuf.begin());
        }
        outBuf.resize(static_cast<size_t>(remain));
        outRead = 0;
    }

    // 切替時の混合の開始
    // 次に出力されるサンプルの直前のフレームを起点にする。
    void startBlend()
    {
        if (static_cast<qsizetype>(outBuf.size()) > outRead) {
            std::copy(outBuf.end() - channels, outBuf.end(), blendFrom.begin());
        }
        else {
            blendFrom = lastPulled;
        }
        blendLeft = blendTotal;
    }

    // 出力 FIFO の begin 以降（今回積んだ分）への混合の適用
    // 起点の値から新しい音声へ線形に移し、切替の段差を抑える。
    void applyBlend(size_t begin)
    {
        for (size_t i = begin; blendLeft > 0 && i < outBuf.size(); i += static_cast<size_t>(channels)) {
            const float g = static_cast<float>(blendTotal - blendLeft + 1) / static_cast<float>(blendTotal);
            for (int c = 0; c < channels; ++c) {
                float& s = outBuf[i + static_cast<size_t>(c)];
                s = s * g + blendFrom[static_cast<size_t>(c)] * (1.0f - g);
            }
            --blendLeft;
        }
    }
};

// コンストラクタ
// APM を生成する。初期状態は OFF（素通し）のため Config 適用は setEnabled(true) 時まで遅延する。
SpeechEnhancer::SpeechEnhancer(int sampleRate, int channels)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->sampleRate = sampleRate;
    m_impl->channels = channels;
    m_impl->frameSize = sampleRate / 100;
    m_impl->enabled = false;
    m_impl->monoConfig = webrtc::StreamConfig(sampleRate, 1);
    m_impl->monoFrame.resize(static_cast<size_t>(m_impl->frameSize));
    m_impl->monoFrameOut.resize(static_cast<size_t>(m_impl->frameSize));
    m_impl->lastPulled.resize(static_cast<size_t>(channels), 0.0f);
    m_impl->blendFrom.resize(static_cast<size_t>(channels), 0.0f);
    m_impl->blendTotal = sampleRate * kSwitchBlendMs / 1000;

    m_impl->apm = webrtc::AudioProcessingBuilder().Create();
    if (!m_impl->apm) {
        qWarning() << "SpeechEnhancer: AudioProcessingBuilder().Create() が失敗しました。OFF（素通し）で動作します。";
    }
}

SpeechEnhancer::~SpeechEnhancer() = default;

// ON/OFF 切替
// 未処理の端数モノラルサンプルを破棄（<10ms）し、ON なら Config を適用する。
// 素通しからの復帰時は内部状態を初期化して過去のゲイン追従を持ち越さない。
void SpeechEnhancer::setEnabled(bool enabled)
{
    if (enabled == m_impl->enabled) {
        return;
    }
    m_impl->enabled = enabled;
    m_impl->inMono.clear();

    if (enabled && m_impl->apm) {
        m_impl->apm->ApplyConfig(m_impl->buildConfig());
        // OFF → ON 遷移時：素通しで積まれた outBuf を破棄し、AGC 追従状態をリセットする。
        // outBuf を残すと full-scale の素通しサンプルと Initialize 直後の処理済みサンプル
        // （プリアッテネーション + ゲイン立ち上がり中）が混在し、段差がポップノイズになる
        m_impl->outBuf.clear();
        m_impl->outRead = 0;
        m_impl->apm->Initialize();
    }
    // ON → OFF 遷移では outBuf を意図的にクリアしない（OFF → ON と非対称）。
    // 残量は正しい時系列の処理済みサンプルで、破棄すると FIFO 残量分（最大数十 ms）の
    // 音声欠落そのものが不連続音源になる。
    // どちらの向きでも繋ぎ目で波形が飛ぶため、直前の出力から新しい音声へ混合して段差を抑える。
    // 音質・音量の変化は ON/OFF 操作の期待動作の範囲に収まる
    m_impl->startBlend();
}

bool SpeechEnhancer::isEnabled() const
{
    return m_impl->enabled;
}

// interleaved サンプル投入
// OFF は素通しでそのまま出力 FIFO へ。ON はモノラル化して 10ms フレーム単位に APM 処理する。
void SpeechEnhancer::pushInterleaved(const float* in, qsizetype frames)
{
    if (frames <= 0) {
        return;
    }
    const size_t begin = m_impl->outBuf.size();

    if (!m_impl->enabled || !m_impl->apm) {
        const qsizetype n = frames * m_impl->channels;
        m_impl->outBuf.insert(m_impl->outBuf.end(), in, in + n);
        m_impl->applyBlend(begin);
        return;
    }

    const int ch = m_impl->channels;
    const int fs = m_impl->frameSize;

    for (qsizetype i = 0; i < frames; ++i) {
        m_impl->inMono.push_back(m_impl->downmix(in + i * ch) * kInputPreGain);
    }

    // 10ms フレーム単位の APM 処理
    // filled はループ外で固定する。今回 push したサンプルも含めた全蓄積から fs（480）刻みで取り出す
    qsizetype pos = 0;
    const qsizetype filled = static_cast<qsizetype>(m_impl->inMono.size());
    while (filled - pos >= fs) {
        std::copy(m_impl->inMono.begin() + pos,
                  m_impl->inMono.begin() + pos + fs,
                  m_impl->monoFrame.begin());

        float* inPtr  = m_impl->monoFrame.data();
        float* outPtr = m_impl->monoFrameOut.data();
        const int err = m_impl->apm->ProcessStream(&inPtr, m_impl->monoConfig, m_impl->monoConfig, &outPtr);
        if (err != 0) {
            qWarning() << "SpeechEnhancer: ProcessStream が失敗しました。エラーコード：" << err;
            std::fill(m_impl->monoFrameOut.begin(), m_impl->monoFrameOut.end(), 0.0f);
        }

        for (int j = 0; j < fs; ++j) {
            const float s = m_impl->monoFrameOut[static_cast<size_t>(j)];
            for (int c = 0; c < ch; ++c) {
                m_impl->outBuf.push_back(s);
            }
        }
        pos += fs;
    }
    m_impl->applyBlend(begin);

    // 端数（<fs）を次回へ持ち越し
    // 残留は最大 fs-1 サンプルのため erase の先頭詰めコストは無視できる
    if (pos > 0) {
        m_impl->inMono.erase(m_impl->inMono.begin(), m_impl->inMono.begin() + pos);
    }
}

// 処理済み interleaved サンプル取り出し
qsizetype SpeechEnhancer::pullInterleaved(float* out, qsizetype maxFrames)
{
    const int ch = m_impl->channels;
    const qsizetype avail = availableFrames();
    const qsizetype n = std::min(avail, maxFrames);
    if (n <= 0) {
        return 0;
    }

    const float* src = m_impl->outBuf.data() + m_impl->outRead;
    std::copy(src, src + n * ch, out);
    m_impl->outRead += n * ch;
    std::copy(src + (n - 1) * ch, src + n * ch, m_impl->lastPulled.begin());

    if (m_impl->outRead >= kOutCompactThreshold) {
        m_impl->compactOut();
    }
    return n;
}

qsizetype SpeechEnhancer::availableFrames() const
{
    const qsizetype remain = std::max<qsizetype>(0, static_cast<qsizetype>(m_impl->outBuf.size()) - m_impl->outRead);
    return remain / m_impl->channels;
}

bool SpeechEnhancer::hasPendingInput() const
{
    return !m_impl->inMono.empty();
}

// 出力バッファの破棄
// overflow guard を除く呼び出し側は破棄の後を無音から始めるため、混合を打ち切り、起点も無音へ戻す。
void SpeechEnhancer::discardOutput()
{
    m_impl->outBuf.clear();
    m_impl->outRead = 0;
    std::fill(m_impl->lastPulled.begin(), m_impl->lastPulled.end(), 0.0f);
    m_impl->blendLeft = 0;
}

// 内部状態クリア
// APM を Initialize し蓄積 / 出力バッファを破棄する。
void SpeechEnhancer::reset()
{
    if (m_impl->apm) {
        m_impl->apm->Initialize();
    }
    m_impl->inMono.clear();
    discardOutput();
}
