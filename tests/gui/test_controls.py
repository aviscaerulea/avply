# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""マウス操作、区間の指定、シークバーの表示、設定ファイルの回帰テスト"""

import time

import pytest
from PIL import ImageChops

import media
from avply_app import QT_CLICK_DELAY, wait_until
from test_playback import SEEK_TOLERANCE_FRAMES, pause, settled_frame

PLAYABLE = {
    "mp4": media.make_movie, "mkv": media.make_movie, "mov": media.make_movie, "avi": media.make_movie,
    "webm": lambda path, seconds: media.make_webm(path, seconds, "libvpx-vp9", 1),
    "mp3": media.make_tone, "wav": media.make_tone, "flac": media.make_tone, "ogg": media.make_tone,
    "opus": lambda path, seconds: media.make_tone(path, seconds, "-c:a", "libopus"),
}


@pytest.mark.parametrize("extension", PLAYABLE)
def test_plays_supported_format(launch, media_dir, extension, expected_warnings):
    if extension == "avi":
        expected_warnings.append("received AVPacket with pts == AV_NOPTS_VALUE")
    app = launch(PLAYABLE[extension](media_dir / f"a.{extension}", 8))
    assert app.is_playing()


@pytest.mark.parametrize("area", ["RangeSlider", "VideoView"])
def test_wheel_seeks_and_changes_volume_and_speed(launch, media_dir, area):
    app = launch(media.make_movie(media_dir / "a.mp4", 32))
    pause(app)
    start = settled_frame(app)
    app.wheel(area, True)
    assert settled_frame(app) == pytest.approx(start + 5 * media.FRAME_RATE, abs=SEEK_TOLERANCE_FRAMES)
    app.wheel(area, False)
    assert settled_frame(app) == pytest.approx(start, abs=SEEK_TOLERANCE_FRAMES)
    app.wheel(area, False, "shift")
    app.wheel(area, True, "ctrl")
    wait_until(lambda: (app.status().volume, app.status().speed) == (95, 1.05), 3, "音量と速度の変化")


def test_click_on_video_toggles_playback(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    app.click_video()
    wait_until(lambda: not app.is_playing(), 3, "クリックで一時停止")
    app.click_video()
    wait_until(app.is_playing, 3, "クリックで再開")


def test_volume_stays_within_limits(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    app.press("up")
    assert app.status().volume == 100
    for _ in range(22):
        app.press("down")
    assert app.status().volume == 0


def test_speed_is_kept_and_neighbor_stops_at_both_ends(launch, media_dir):
    app = launch(media.make_movie(media_dir / "1.mp4", 20))
    media.make_movie(media_dir / "2.mp4", 20)
    app.press("up", "ctrl")
    app.press("left", "alt")
    time.sleep(1)
    assert "1.mp4" in app.title()
    app.press("right", "alt")
    app.wait_loaded("2.mp4")
    assert app.status().speed == 1.05
    app.press("right", "alt")
    time.sleep(1)
    assert "2.mp4" in app.title()


def test_frame_step_does_nothing_on_audio(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 12))
    app.press("right", "ctrl")
    assert app.is_playing()


def test_range_is_marked_and_cleared(launch, media_dir, shoot):
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    pause(app)
    assert media.red_width(app.capture_slider()) == 0
    app.press("[")
    time.sleep(QT_CLICK_DELAY)
    app.press("right")
    time.sleep(0.5)
    app.press("]")
    time.sleep(0.3)
    slider = app.capture_slider()
    shoot(app, "range")
    assert media.red_width(slider) == pytest.approx(slider.width * 5 / 20, rel=0.1)
    position = app.position_ratio()
    app.press("r")
    time.sleep(0.3)
    assert media.red_width(app.capture_slider()) == 0
    assert app.position_ratio() == position


def test_drag_on_seekbar_shows_thumbnail(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    pause(app)
    app.drag_slider([0.4, 0.5, 0.51], release=False)
    preview = wait_until(
        lambda: next((w for w in app.windows() if w.handle != app.main_window and w.height > 80), None),
        5, "サムネイルの表示",
    )
    assert preview.width > 100
    app.drag_slider([0.5, 0.5])


def test_waveform_is_drawn_on_seekbar(launch, configure, media_dir, shoot):
    configure({"audio": {"volume": 0.1}})
    silent = media_dir / "silent.wav"
    media.ffmpeg("-f", "lavfi", "-i", "anullsrc=r=48000:d=20", silent)
    loud = media_dir / "loud.wav"
    media.ffmpeg("-f", "lavfi", "-i", "sine=f=440:r=48000:d=20", "-af", "volume=0.5", loud)
    app = launch(loud)
    pause(app)
    app.click_button(1)
    time.sleep(2)
    with_waveform = app.capture_slider()
    shoot(app, "waveform")
    app.press("right", "alt")
    app.wait_loaded("silent.wav")
    app.click_button(1)
    time.sleep(2)
    assert ImageChops.difference(with_waveform, app.capture_slider()).getbbox(), "波形の有無で表示が変わらない"


def test_configured_values_are_used(launch, configure, media_dir):
    configure({
        "audio": {"volume": 0.5}, "playback": {"speed": 1.5},
        "seek": {"left_ms": 0, "right_ms": 2000, "wheel_forward_ms": 3000},
    })
    app = launch(media.make_movie(media_dir / "a.mp4", 32))
    assert (app.status().volume, app.status().speed) == (50, 1.5)
    pause(app)
    start = settled_frame(app)
    app.press("left")
    assert settled_frame(app) == start, "0 を指定したシークが動く"
    app.press("right")
    app.wheel("RangeSlider", True)
    assert settled_frame(app) == pytest.approx(start + 5 * media.FRAME_RATE, abs=SEEK_TOLERANCE_FRAMES)
    app.press("g")
    wait_until(lambda: (app.status().volume, app.status().speed) == (100, 1.0), 3, "1 回目で中立の値")
    app.press("g")
    wait_until(lambda: (app.status().volume, app.status().speed) == (50, 1.5), 3, "2 回目で起動時の値")


@pytest.mark.parametrize(("volume", "shown"), [(5.0, 100), (-1.0, 0)])
def test_out_of_range_volume_is_clamped(launch, configure, media_dir, volume, shown):
    configure({"audio": {"volume": volume}})
    assert launch(media.make_movie(media_dir / "a.mp4", 8)).status().volume == shown
