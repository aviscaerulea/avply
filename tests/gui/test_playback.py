# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""再生、シーク、表示の回帰テスト"""

import re
import time

import pytest

import media
from avply_app import wait_until
from conftest import APP_DIR

SEEK_TOLERANCE_FRAMES = 2


class RestartIgnored(AssertionError):
    """再生操作が効かない既知の不具合"""


def shown_frame(app) -> int:
    """画面に映っているフレームの番号"""
    return media.frame_number(app.capture_video(media.ASPECT))


def settled_frame(app) -> int:
    """映像が切り替わらなくなった後のフレームの番号"""
    time.sleep(0.6)
    return shown_frame(app)


def pause(app) -> None:
    """再生中の一時停止"""
    app.press("space")
    wait_until(lambda: not app.is_playing(), 3, "一時停止")


def test_starts_playing_quickly(launch, media_dir, shoot):
    (APP_DIR / "avply_startup.log").unlink(missing_ok=True)
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    status = app.status()
    assert "640x360" in status.info and "h264" in status.info and "aac" in status.info
    assert (status.speed, status.volume, status.clarity, status.subtitle) == (1.0, 100, "OFF", "OFF")

    first, started = shown_frame(app), time.monotonic()
    time.sleep(2)
    last, elapsed = shown_frame(app), time.monotonic() - started
    assert last - first == pytest.approx(elapsed * media.FRAME_RATE, abs=6)
    shoot(app, "playing")

    trace = (APP_DIR / "avply_startup.log").read_text(encoding="utf-8")
    milestones = {name: float(ms) for ms, name in re.findall(r"^\s*([\d.]+) (\w+)$", trace, re.M)}
    print(milestones)
    assert milestones["first_video_frame"] < 4000


def test_pause_holds_frame_and_resumes(launch, media_dir, shoot):
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    pause(app)
    held = settled_frame(app)
    time.sleep(1)
    assert shown_frame(app) == held
    shoot(app, "paused")
    app.press("space")
    wait_until(lambda: shown_frame(app) > held + 5, 3, "再開後のフレームの更新")


def test_seek_keys_move_by_configured_amount(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 32))
    pause(app)
    start = settled_frame(app)
    for key, modifiers, seconds in [
        ("right", (), 5), ("right", ("shift",), 20), ("left", (), -5), ("left", ("shift",), -20),
    ]:
        app.press(key, *modifiers)
        expected = start + seconds * media.FRAME_RATE
        assert settled_frame(app) == pytest.approx(expected, abs=SEEK_TOLERANCE_FRAMES)
        start = expected


def test_frame_step_moves_one_frame(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("right", "ctrl")
    frame = settled_frame(app)
    for key, step in [("right", 1), ("right", 1), ("left", -1), ("left", -1), ("left", -1)]:
        app.press(key, "ctrl")
        frame += step
        assert settled_frame(app) == frame


def test_seekbar_drag_follows_pointer(launch, media_dir, shoot):
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    app.drag_slider([0.1, 0.3, 0.5, 0.7, 0.8])
    wait_until(lambda: app.position_ratio() >= 0.78, 3, "ドラッグ先への移動")
    shoot(app, "dragged")
    assert app.position_ratio() < 0.9
    assert app.is_playing()
    assert shown_frame(app) >= 0.77 * 20 * media.FRAME_RATE


@pytest.mark.parametrize("name", ["mp4", "audio_longer", "no_audio_mkv"])
def test_stops_at_end_and_restarts_from_top(launch, media_dir, shoot, name):
    if name == "mp4":
        movie = media.make_movie(media_dir / "a.mp4", 3)
    elif name == "audio_longer":
        movie = media.make_movie(media_dir / "a.mp4", 3, audio_seconds=3.1)
    else:
        movie = media.make_silent_movie(media_dir / "a.mkv", 3, "24000/1001")
    app = launch(movie)
    wait_until(lambda: app.position_ratio() >= 0.97, 8, "末尾への到達")
    time.sleep(0.5)
    ratios = {app.position_ratio() for _ in range(20)}
    assert len(ratios) == 1 and ratios.pop() >= 0.97, "末尾で止まらず位置が動く"
    shoot(app, "end")
    assert not media.is_black(app.capture_video(media.ASPECT)), "末尾で映像が消えた"

    app.press("space")
    wait_until(lambda: 0 < app.position_ratio() < 0.6, 3, "先頭からの再生")
    assert app.is_playing()


@pytest.mark.parametrize("audio_seconds", [10, 10.1], ids=["same_length", "audio_longer"])
def test_paused_seek_to_end_then_space_restarts(launch, media_dir, audio_seconds):
    video_seconds = 10
    app = launch(media.make_movie(media_dir / "a.mp4", video_seconds, audio_seconds))
    pause(app)
    app.press("right", "shift")
    wait_until(lambda: app.position_ratio() >= 0.97, 3, "末尾への移動")
    time.sleep(0.6)
    if audio_seconds > video_seconds:
        assert media.is_black(app.capture_video(media.ASPECT)), "シーク前の映像が残った"
    else:
        last_frame = video_seconds * media.FRAME_RATE - 1
        assert shown_frame(app) == pytest.approx(last_frame, abs=SEEK_TOLERANCE_FRAMES)
    app.press("space")
    wait_until(lambda: 0 < app.position_ratio() < 0.5, 3, "1 回の再生操作で先頭から再生")
    assert app.is_playing()


@pytest.mark.parametrize("gap_ms", [
    pytest.param(0, marks=pytest.mark.xfail(
        raises=RestartIgnored, reason="末尾シーク直後の一時停止で次の再生操作が効かない既知の不具合",
    )),
    50,
])
def test_pause_right_after_seek_to_end_then_space_restarts(launch, media_dir, gap_ms):
    app = launch(media.make_movie(media_dir / "a.mp4", 5))
    app.press("right", hold=gap_ms / 2000)
    app.press("space", hold=0)
    time.sleep(1)
    if not app.is_playing():
        assert app.position_ratio() >= 0.97
        app.press("space")
    try:
        wait_until(lambda: 0 < app.position_ratio() < 0.8, 1, "1 回の再生操作で先頭から再生")
    except AssertionError as error:
        raise RestartIgnored(str(error)) from error
    assert app.is_playing()


@pytest.mark.parametrize("audio", ["with_audio", "no_audio"])
def test_drag_to_end_stays_at_end(launch, media_dir, audio):
    if audio == "with_audio":
        movie = media.make_movie(media_dir / "a.mp4", 10)
    else:
        movie = media.make_silent_movie(media_dir / "a.mkv", 20, "24000/1001")
    app = launch(movie)
    app.drag_slider([0.3, 0.7] + [1.05] * 50)
    time.sleep(1)
    assert app.position_ratio() >= 0.97 and not app.is_playing()


def test_volume_speed_clarity_and_reset(launch, media_dir, shoot):
    app = launch(media.make_movie(media_dir / "a.mp4", 32))
    app.press("down")
    app.press("down")
    app.press("up", "ctrl")
    app.press("c")
    status = wait_until(
        lambda: (s := app.status()) and s.clarity == "ON" and s, 3, "音声強調の ON 表示"
    )
    assert (status.volume, status.speed) == (90, 1.05)
    shoot(app, "changed")
    app.press("g")
    wait_until(lambda: app.status().clarity == "OFF", 3, "リセット")
    assert (app.status().volume, app.status().speed) == (100, 1.0)


def test_double_speed_doubles_frame_rate(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 32))
    for _ in range(20):
        app.press("up", "ctrl")
    assert app.status().speed == 2.0
    first, started = shown_frame(app), time.monotonic()
    time.sleep(2)
    advanced, elapsed = shown_frame(app) - first, time.monotonic() - started
    assert advanced == pytest.approx(elapsed * media.FRAME_RATE * 2, rel=0.1)


def test_neighbor_file_and_stop_button(launch, media_dir):
    app = launch(media.make_movie(media_dir / "1.mp4", 12))
    media.make_movie(media_dir / "2.mp4", 12)
    app.press("right", "alt")
    app.wait_loaded("2.mp4")
    app.press("left", "alt")
    app.wait_loaded("1.mp4")
    app.click_button(1)
    wait_until(lambda: app.position_ratio() == 0, 3, "停止ボタンで先頭へ戻る")
    assert not app.is_playing()


def test_audio_only_uses_compact_window(launch, media_dir, shoot):
    app = launch(media.make_tone(media_dir / "a.flac", 12))
    shoot(app, "audio")
    assert app.logical_height() < 200
    assert "flac" in app.status().info and "x" not in app.status().info


def test_audio_only_shows_whole_clock(launch, media_dir, shoot):
    app = launch(media.make_tone(media_dir / "a.flac", 12))
    pause(app)
    shoot(app, "narrow")
    narrow = app.clock_width()
    app.double_width()
    assert narrow >= app.clock_width() - 1, "再生位置の表示が切れている"


def test_shortcut_help_opens_while_playing(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("?", "shift")
    wait_until(app.dialogs, 3, "操作一覧の表示")
    assert app.is_playing()
    app.close_dialogs()


def test_survives_rapid_operations(launch, media_dir):
    app = launch(media.make_movie(media_dir / "1.mp4", 32))
    media.make_movie(media_dir / "2.mp4", 32)
    for _ in range(4):
        for key, *modifiers in [
            ("right",), ("space",), ("c",), ("left",), ("up", "ctrl"), ("space",), ("right", "ctrl"),
            ("g",), ("right", "alt"), ("space",), ("right", "shift"), ("left", "alt"), ("c",), ("g",),
        ]:
            app.press(key, *modifiers)
    app.wait_loaded(".mp4")
    if not app.is_playing():
        app.press("space")
    wait_until(app.is_playing, 5, "連続操作の後の再生")


def test_seek_stays_within_file(launch, media_dir):
    """PLY-6、PLY-9（先頭）"""
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    pause(app)
    app.press("left", "shift")
    assert settled_frame(app) == 0 and app.position_ratio() == 0
    app.press("left", "ctrl")
    assert settled_frame(app) == 0
    app.press("space")
    assert app.is_playing()


@pytest.mark.parametrize("modifier", [(), ("ctrl",)], ids=["seek", "frame_step"])
def test_moving_forward_at_end_does_nothing(launch, media_dir, modifier):
    """PLY-12、PLY-9（末尾）"""
    app = launch(media.make_movie(media_dir / "a.mp4", 3))
    wait_until(lambda: app.position_ratio() >= 0.97 and not app.is_playing(), 8, "末尾への到達")
    position = app.position_ratio()
    app.press("right", *modifier)
    time.sleep(0.5)
    assert app.position_ratio() == position and not app.is_playing()
    app.press("space")
    wait_until(lambda: 0 < app.position_ratio() < 0.6, 3, "先頭からの再生")


def test_stop_button_returns_to_top_and_clears_range(launch, media_dir):
    """PLY-13"""
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    app.click_button("【")
    app.press("right")
    time.sleep(0.5)
    app.click_button("】")
    assert media.red_width(app.capture_slider()) > 0
    app.click_button(1)
    wait_until(lambda: app.position_ratio() == 0, 3, "先頭への移動")
    assert not app.is_playing()
    assert media.red_width(app.capture_slider()) == 0


def test_held_key_toggles_once(launch, configure, media_dir):
    """PLY-15"""
    configure({"audio": {"volume": 0.5}})
    app = launch(media.make_silent_movie(media_dir / "a.mkv", 20, "30"))
    app.press("s", repeats=5)
    app.press("c", repeats=5)
    time.sleep(0.3)
    assert (app.status().subtitle, app.status().clarity) == ("N/A", "ON")
    app.press("space", repeats=5)
    time.sleep(0.3)
    assert not app.is_playing()
    app.press("g", repeats=5)
    time.sleep(0.3)
    assert app.status().volume == 100


@pytest.mark.parametrize(("speed", "key", "limit"), [(3.95, "up", 4.0), (0.1, "down", 0.05)])
def test_speed_stays_within_limits(launch, configure, media_dir, speed, key, limit):
    """SPD-2"""
    configure({"playback": {"speed": speed}})
    app = launch(media.make_tone(media_dir / "a.wav", 40))
    for _ in range(3):
        app.press(key, "ctrl")
    assert app.status().speed == limit


def test_volume_and_clarity_are_kept_on_next_file(launch, media_dir):
    """SPD-7（音量）、CLR-5"""
    app = launch(media.make_movie(media_dir / "1.mp4", 20))
    media.make_movie(media_dir / "2.mp4", 20)
    app.press("down")
    app.press("c")
    app.press("right", "alt")
    app.wait_loaded("2.mp4")
    assert (app.status().volume, app.status().clarity) == (95, "ON")


def test_reset_keeps_subtitle_and_starts_over_after_change(launch, configure, media_dir):
    """SPD-10、SPD-11"""
    configure({"audio": {"volume": 0.5}})
    app = launch(media.make_silent_movie(media_dir / "a.mkv", 30, "30"))
    app.press("s")
    app.press("g")
    time.sleep(0.3)
    assert (app.status().volume, app.status().subtitle) == (100, "N/A")
    app.press("up")
    app.press("g")
    time.sleep(0.3)
    assert app.status().volume == 100, "値が変わらない操作の後の G が起動時の値へ戻した"
    app.press("g")
    time.sleep(0.3)
    assert app.status().volume == 50
