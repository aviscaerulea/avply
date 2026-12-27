# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""字幕の生成と表示の回帰テスト"""

import os
import time
from collections.abc import Iterator
from pathlib import Path

import pytest
from PIL import ImageChops

import media
from avply_app import wait_until
from conftest import SUBTITLE_MODEL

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


@pytest.mark.skipif(not SUBTITLE_MODEL.exists(), reason="字幕のモデルがない")
def test_unknown_language_shows_error(new_subtitles, launch, configure, media_dir, expected_warnings):
    expected_warnings += ["whisper_lang_id: unknown language", "未知の言語コードを指定"]
    configure({"subtitle": {"language": "jp"}})
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("s")
    wait_until(lambda: app.status().subtitle == "ERR", 30, "字幕の ERR 表示")
    assert not new_subtitles()
