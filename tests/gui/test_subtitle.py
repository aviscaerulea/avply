# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""字幕の生成と表示の回帰テスト"""

import os
import shutil
import time
from collections.abc import Iterator
from pathlib import Path

import numpy as np
import pytest
from PIL import ImageChops

import media
from avply_app import wait_until
from conftest import APP_DIR, SUBTITLE_MODEL
from test_playback import pause

SAVED_SUBTITLE = "1\n00:00:00,000 --> 00:00:10,000\n保存した字幕\n"
TEXT_COLOR = (250, 240, 30)
BACKGROUND_COLOR = (20, 60, 120)

CACHE_DIR = Path(os.environ["LOCALAPPDATA"]) / "avply" / "avply" / "subtitles"


@pytest.fixture
def new_subtitles() -> Iterator:
    """テスト中に増えた字幕キャッシュを返す関数

    利用者のキャッシュに混ざらないよう、増えた分だけをテストの後に消す。
    """
    existing = set(CACHE_DIR.glob("*.srt"))

    def added() -> list[Path]:
        return sorted(set(CACHE_DIR.glob("*.srt")) - existing)

    yield added
    for path in added():
        path.unlink()


@pytest.mark.skipif(not SUBTITLE_MODEL.exists(), reason="字幕のモデルがない")
@pytest.mark.skipif(not media.has_japanese_voice(), reason="日本語の合成音声がない")
def test_subtitles_follow_default_audio_track(new_subtitles, launch, media_dir, shoot):
    movie = media.make_two_speech_movie(
        media_dir / "a.mkv", 10,
        first="りんごとみかんを、市場で買いました。",
        default="明日の天気は、晴れのち曇りでしょう。",
    )
    app = launch(movie)
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ON" and new_subtitles(), 60, "字幕の生成完了")
    text = new_subtitles()[0].read_text(encoding="utf-8")
    assert "天気" in text and "市場" not in text, text

    app.press("space")
    app.press("left", "shift")
    app.press("right", "ctrl")
    time.sleep(0.6)
    with_subtitle = app.capture_video(media.ASPECT)
    shoot(app, "subtitle")
    app.press("s")
    wait_until(lambda: app.status().subtitle == "OFF", 3, "字幕の OFF 表示")
    time.sleep(0.3)
    changed = ImageChops.difference(with_subtitle, app.capture_video(media.ASPECT)).getbbox()
    assert changed, "字幕の有無で画面が変わらない"
    assert changed[1] > with_subtitle.height * 0.6, f"字幕が映像の下部にない：{changed}"


@pytest.mark.parametrize("name", ["audio.wav", "no_audio.mkv"])
def test_subtitle_is_not_available_without_speech_source(launch, media_dir, name):
    if name == "audio.wav":
        source = media.make_tone(media_dir / name, 12)
    else:
        source = media.make_silent_movie(media_dir / name, 12, "30")
    app = launch(source)
    app.press("s")
    wait_until(lambda: app.status().subtitle == "N/A", 5, "字幕の N/A 表示")


def test_subtitle_state_is_kept_on_next_file(launch, media_dir):
    """SUB-5"""
    for name in ("a.mkv", "b.mkv"):
        media.make_silent_movie(media_dir / name, 12, "30")
    app = launch(media_dir / "a.mkv")
    for shown, key, name in (("N/A", "right", "b.mkv"), ("OFF", "left", "a.mkv")):
        app.press("s")
        wait_until(lambda: app.status().subtitle == shown, 3, f"字幕の {shown} 表示")
        app.press(key, "alt")
        app.wait_loaded(name)
        assert app.status().subtitle == shown


@pytest.mark.skipif(not SUBTITLE_MODEL.exists(), reason="字幕のモデルがない")
def test_unknown_language_shows_error(new_subtitles, launch, configure, media_dir, expected_warnings):
    expected_warnings += ["whisper_lang_id: unknown language", "未知の言語コードを指定"]
    configure({"subtitle": {"language": "jp"}})
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ERR", 30, "字幕の ERR 表示")
    assert not new_subtitles()


def subtitle_box(image: np.ndarray) -> np.ndarray:
    """映像の画像のうち、字幕の背景色で塗られた範囲"""
    rows, columns = np.nonzero(np.abs(image - np.array(BACKGROUND_COLOR)).max(axis=-1) <= 3)
    if rows.size < 200:
        return np.empty((0, 0, 3), int)
    return image[rows.min():rows.max() + 1, columns.min():columns.max() + 1]


@pytest.mark.skipif(not SUBTITLE_MODEL.exists(), reason="字幕のモデルがない")
@pytest.mark.skipif(not media.has_japanese_voice(), reason="日本語の合成音声がない")
def test_saved_subtitles_are_reused(new_subtitles, launch, configure, media_dir, shoot):
    """SUB-8、SUB-9、SUB-19、SUB-20"""
    speech = "明日の天気は、晴れのち曇りでしょう。"
    movie = media.make_two_speech_movie(media_dir / "a.mkv", 10, first=speech, default=speech)
    app = launch(movie)
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ON" and new_subtitles(), 60, "字幕の生成完了")
    app.close()
    [saved] = new_subtitles()
    saved.write_text(SAVED_SUBTITLE, encoding="utf-8")

    colors = {
        "text_color": "#%02x%02x%02x" % TEXT_COLOR,
        "background_color": "#%02x%02x%02x" % BACKGROUND_COLOR,
        "background_opacity": 1.0,
    }
    configure({"subtitle": colors})
    (media_dir / "copied").mkdir()
    copied = shutil.copy(movie, media_dir / "copied" / "b.mkv")
    app = launch(copied)
    pause(app)
    without = np.asarray(app.capture_video(media.ASPECT).convert("RGB")).astype(int)
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ON", 3, "保存した字幕の表示")
    time.sleep(0.5)
    shoot(app, "saved")
    shown = np.asarray(app.capture_video(media.ASPECT).convert("RGB")).astype(int)
    assert not (APP_DIR / "avply.log").exists(), "保存した字幕があるのに認識を始めた"
    assert subtitle_box(without).size == 0 and subtitle_box(shown).size > 0, "指定した背景色の字幕が出ない"
    text = subtitle_box(shown).reshape(-1, 3)
    red, green, blue = text[text.sum(axis=1).argmax()]
    assert red > 180 and green > 180 and blue < 130, f"字幕の文字が指定した色でない：{(red, green, blue)}"
    app.close()

    configure({"subtitle": {"prompt": "天気予報です。"}})
    app = launch(copied)
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ON" and len(new_subtitles()) == 2, 60, "字幕の再認識")
    assert saved.read_text(encoding="utf-8") == SAVED_SUBTITLE


@pytest.mark.skipif(not SUBTITLE_MODEL.exists(), reason="字幕のモデルがない")
def test_empty_result_is_not_saved(new_subtitles, launch, media_dir, expected_warnings):
    """SUB-21"""
    too_short = "input is too short"
    expected_warnings += [too_short]
    app = launch(media.make_movie(media_dir / "a.mkv", 12, audio_seconds=0.05))
    app.press("s")
    log = APP_DIR / "avply.log"
    wait_until(lambda: log.exists() and too_short in log.read_text(encoding="utf-8"), 30, "認識の完了")
    wait_until(lambda: app.status().subtitle == "ON", 5, "字幕の ON 表示")
    assert new_subtitles() == []
