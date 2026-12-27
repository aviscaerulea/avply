# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""出力音声の回帰テスト（プチノイズ、音切れ、音声トラックの選択）

小音量の正弦波を再生しながら操作し、avply だけの出力を録音して波形の乱れを調べる。
"""

import time

import numpy as np
import pytest

import media
from audio_loopback import (
    SAMPLE_RATE, LoopbackRecorder, click_levels, dominant_frequency, longest_silence_ms, onset_offsets,
    silence_count,
)
from conftest import WORK_DIR

CLICK_LIMIT = 0.1
DROPOUT_LIMIT_MS = 1.0
SILENCE_MS = 300
ONSET_OFFSET_LIMIT = 0.05
RECORDER_WARMUP = SAMPLE_RATE // 10
HALF_SECOND = SAMPLE_RATE // 2

PCM = ("-c:a", "pcm_s24le")


def record(app, name: str, actions) -> np.ndarray:
    """操作の前後を含む録音"""
    with LoopbackRecorder(app.process.pid) as recorder:
        time.sleep(1)
        actions()
        time.sleep(1)
    samples = recorder.samples[RECORDER_WARMUP:]
    np.save(WORK_DIR / f"{name}.npy", samples)
    return samples


def repeat(app, keys: list[tuple[str, ...]], interval: float = 0.7):
    """一定間隔でキーを押す操作"""
    def run():
        for key, *modifiers in keys:
            app.press(key, *modifiers)
            time.sleep(interval)
    return run


def assert_no_click(samples: np.ndarray) -> None:
    """波形の段差がないことの検査"""
    levels = click_levels(samples, media.TONE_HZ, media.TONE_AMPLITUDE)
    clicks = np.flatnonzero(levels > CLICK_LIMIT)
    times = sorted({round(float(i) / SAMPLE_RATE, 2) for i in clicks})
    print(f"段差の最大 {levels.max():.4f}")
    assert not times, f"段差のある時刻（秒）：{times}、最大 {levels.max():.3f}"


def assert_no_dropout(samples: np.ndarray) -> None:
    """途中の音切れがないことの検査"""
    gap = longest_silence_ms(samples)
    print(f"最長の無音 {gap:.2f}ms")
    assert gap < DROPOUT_LIMIT_MS, f"{gap:.1f}ms の音切れがある"


def assert_full_volume(samples: np.ndarray) -> None:
    """基準音が元の大きさで鳴っていることの検査"""
    level = float(np.sqrt(np.mean(samples ** 2)) * np.sqrt(2))
    assert level == pytest.approx(media.TONE_AMPLITUDE, rel=0.1), "基準音が元の大きさで鳴っていない"


def test_steady_tone_is_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 40, *PCM))
    samples = record(app, "steady", lambda: time.sleep(8))
    assert_no_dropout(samples)
    assert_no_click(samples)
    assert_full_volume(samples)


def test_volume_change_is_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))
    keys = [("down",), ("down",), ("down",), ("up",), ("g",), ("g",)]
    samples = record(app, "volume", repeat(app, keys))
    assert_no_click(samples)
    assert_full_volume(samples[-HALF_SECOND:])


def test_zero_volume_is_silent_and_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))

    def mute_and_restore():
        repeat(app, [("down",)] * 20, 0.05)()
        time.sleep(0.7)
        app.press("g")

    samples = record(app, "volume_to_zero", mute_and_restore)
    assert silence_count(samples, SILENCE_MS) == 1, "音量 0% で無音になっていない"
    assert_no_click(samples)
    assert_full_volume(samples[-HALF_SECOND:])


def test_pause_is_silent_and_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))
    cycles = 3
    samples = record(app, "pause", repeat(app, [("space",)] * 2 * cycles))
    assert silence_count(samples, SILENCE_MS) == cycles, "一時停止で無音になっていない"
    assert_no_click(samples)
    assert_full_volume(samples[-HALF_SECOND:])


@pytest.mark.parametrize(
    ("name", "keys"),
    [
        ("seek", [("right",), ("right",), ("left",), ("right", "shift"), ("left", "shift")]),
        ("clarity", [("c",)] * 6),
        ("speed", [("up", "ctrl"), ("down", "ctrl")] * 3),
    ],
)
def test_operation_has_no_click(launch, media_dir, name, keys):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))
    samples = record(app, name, repeat(app, keys))
    assert_no_click(samples)
    assert_full_volume(samples[-HALF_SECOND:])


def test_speed_round_trip_has_no_dropout(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 90, *PCM))
    faster, slower = [("up", "ctrl")] * 4, [("down", "ctrl")] * 4
    keys = faster + slower + faster + slower + faster
    samples = record(app, "round_trip", repeat(app, keys, 0.2))
    assert_no_dropout(samples)
    assert_full_volume(samples[-HALF_SECOND:])


def test_resume_after_returning_to_normal_speed_is_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))
    cycles = 4
    keys = [("up", "ctrl"), ("space",), ("g",), ("space",)] * cycles
    samples = record(app, "resume_normal_speed", repeat(app, keys, 0.5))
    offsets = onset_offsets(samples, media.TONE_AMPLITUDE)
    print(f"再開直後の平均値のずれ {offsets}")
    assert len(offsets) == cycles, "一時停止と再開の回数が合わない"
    assert max(offsets) < ONSET_OFFSET_LIMIT, "再開直後に余分な低い音がある"
    assert_no_click(samples)
    assert_full_volume(samples[-HALF_SECOND:])


def test_stop_at_end_is_clean(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 4, *PCM))
    samples = record(app, "end", lambda: time.sleep(4))
    assert_no_click(samples)
    assert_full_volume(samples[:HALF_SECOND])


def test_plays_default_audio_track(launch, media_dir):
    app = launch(media.make_two_track_movie(media_dir / "a.mkv", 12))
    assert "flac" in app.status().info
    samples = record(app, "default_track", lambda: None)
    assert dominant_frequency(samples) == pytest.approx(media.SECOND_TONE_HZ, abs=5)


def test_plays_pcm_audio_in_mp4(launch, media_dir):
    source = media.make_telephone_movie(media_dir / "a.mp4", 12, "pcm_s16le", "mp4")
    samples = record(launch(source), "pcm_in_mp4", lambda: None)
    assert dominant_frequency(samples) == pytest.approx(media.TONE_HZ, abs=5)


def test_speed_change_keeps_pitch(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 60, *PCM))
    repeat(app, [("up", "ctrl")] * 10, 0.05)()
    assert app.status().speed == 1.5
    samples = record(app, "pitch", lambda: time.sleep(1))
    assert dominant_frequency(samples) == pytest.approx(media.TONE_HZ, abs=5)


def loudness(samples: np.ndarray) -> float:
    """音の大きさ（実効値）"""
    return float(np.sqrt(np.mean(samples ** 2)))


def clarity_levels(launch, source, name: str, settle: float) -> tuple[float, float]:
    """音声強調が OFF のときと、ON にして settle 秒後の、4 秒間の音の大きさ"""
    app = launch(source)
    original = loudness(record(app, f"{name}_off", lambda: time.sleep(2)))
    app.press("c")
    time.sleep(settle)
    enhanced = loudness(record(app, f"{name}_on", lambda: time.sleep(2)))
    app.close()
    return original, enhanced


@pytest.mark.skipif(not media.has_japanese_voice(), reason="日本語の合成音声がない")
def test_clarity_plays_right_channel_on_left(launch, media_dir):
    """CLR-2（モノラル化）"""
    source = media.make_speech(media_dir / "a.wav", 5, 0.05, "stereo|c0=0*c0|c1=c0")
    original, enhanced = clarity_levels(launch, source, "mono", 1)
    assert original < 1e-6 and enhanced > 1e-3, (original, enhanced)


def test_clarity_reduces_noise(launch, media_dir):
    """CLR-2（雑音の抑制）"""
    original, enhanced = clarity_levels(launch, media.make_noise(media_dir / "a.wav", 30), "noise", 2)
    assert enhanced < original / 2, (original, enhanced)


@pytest.mark.skipif(not media.has_japanese_voice(), reason="日本語の合成音声がない")
def test_clarity_levels_speakers(launch, configure, media_dir):
    """CLR-2（音量の差の平準化）"""
    configure({"audio": {"volume": 0.2}})
    both = "stereo|c0=c0|c1=c0"
    loud = clarity_levels(launch, media.make_speech(media_dir / "loud.wav", 8, 0.3, both), "loud", 8)
    quiet = clarity_levels(launch, media.make_speech(media_dir / "quiet.wav", 8, 0.03, both), "quiet", 8)
    print(f"大きい声 {loud}、小さい声 {quiet}")
    assert loud[0] / quiet[0] > 8
    assert loud[1] / quiet[1] < loud[0] / quiet[0] / 2


@pytest.mark.xfail(strict=True, raises=AssertionError, reason="トーンの生成部品から Qt が 1 度も読み取らない")
def test_silence_tone_keeps_playing(launch, configure):
    """AUD-5"""
    configure({"audio": {"silence_tone_enabled": True}})
    app = launch(None, loads=False)
    samples = record(app, "silence_tone", lambda: None)
    level = float(np.abs(samples).max())
    assert 0 < level < 0.001, f"トーンの大きさ {level}"
    assert dominant_frequency(samples) == pytest.approx(1000, abs=5)
