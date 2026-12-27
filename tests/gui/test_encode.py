# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""トリムと変換の回帰テスト"""

import os
import re
import time
from pathlib import Path

import pytest
from PIL import Image

import media
from avply_app import QT_CLICK_DELAY, wait_until
from conftest import MEDIA_DIR

MOVIE_SECONDS = 14
SEEK_SECONDS = 5

MAKERS = {
    "mp4": lambda path: media.make_movie(path, MOVIE_SECONDS),
    "two_audio.mkv": lambda path: media.make_two_track_movie(path, MOVIE_SECONDS),
    "subtitled.mkv": lambda path: media.make_subtitled_movie(path, MOVIE_SECONDS),
    "mov_text.mkv": lambda path: media.make_subtitled_movie(path, MOVIE_SECONDS, "mov_text", "mp4"),
    "h264.webm": lambda path: media.make_subtitled_movie(path, MOVIE_SECONDS),
    "video.opus": lambda path: media.make_webm(path, MOVIE_SECONDS, "libvpx-vp9", MOVIE_SECONDS),
    "vp8.ogg": lambda path: media.make_webm(path, MOVIE_SECONDS, "libvpx", 1),
    "vp8.opus": lambda path: media.make_webm(path, MOVIE_SECONDS, "libvpx", 1),
    "two_audio.opus": lambda path: media.make_two_track_opus(path, MOVIE_SECONDS),
    "mulaw.mp4": lambda path: media.make_telephone_movie(path, MOVIE_SECONDS, "pcm_mulaw"),
    "alaw.mp4": lambda path: media.make_telephone_movie(path, MOVIE_SECONDS, "pcm_alaw"),
    "mulaw.mov": lambda path: media.make_telephone_movie(path, MOVIE_SECONDS, "pcm_mulaw"),
    "32bit.flac": lambda path: media.make_tone(
        path, MOVIE_SECONDS, "-c:a", "flac", "-sample_fmt", "s32",
        "-bits_per_raw_sample", "32", "-strict", "experimental",
    ),
}


UNWRITABLE_KINDS = {"mov_text.mkv": "subtitle", "video.opus": "video"}
REWRITTEN_AS_PCM = {"mulaw.mp4", "alaw.mp4"}


def streams_of(path: Path) -> list[tuple]:
    """ストリームの種別、コーデック、ビット深度の一覧"""
    return [
        (s["codec_type"], s["codec_name"], s.get("bits_per_raw_sample"))
        for s in media.probe(path)["streams"]
    ]


def trim_five_seconds(app, source: Path) -> float:
    """5 秒進めた位置から 5 秒間のトリムの開始

    指定した開始位置（秒）を返す。
    """
    app.press("space")
    time.sleep(0.3)
    app.press("right")
    time.sleep(0.5)
    app.click_button("【")
    start = app.position_ratio() * media.duration_of(source)
    app.press("right")
    time.sleep(0.5)
    app.click_button("】")
    app.click_button("✂")
    return start


@pytest.mark.parametrize("name", MAKERS)
def test_trim_keeps_writable_streams_and_length(launch, media_dir, shoot, name):
    source = MAKERS[name](media_dir / (f"a.{name}" if "." not in name else name))
    app = launch(source)
    start = trim_five_seconds(app, source)
    output = source.with_name(f"{source.stem}_mod{source.suffix}")
    wait_until(lambda: output.exists() or app.dialogs(), 20, "トリムの完了")
    assert output.exists(), f"ダイアログが開いた：{app.dialogs()}"
    kept = [s for s in streams_of(source) if s[0] != UNWRITABLE_KINDS.get(name)]
    if name in REWRITTEN_AS_PCM:
        assert [codec for _, codec, _ in streams_of(output)] == ["h264", "pcm_s16le"]
    else:
        assert streams_of(output) == kept
    assert media.duration_of(output) == pytest.approx(SEEK_SECONDS, abs=1.1)
    assert media.decoded_seconds(output) == pytest.approx(SEEK_SECONDS, abs=1.1)
    assert media.start_times_of(output) == pytest.approx([0] * len(kept), abs=0.1)
    if media.codecs_of(output, "video"):
        assert start - 1.1 <= media.first_frame(output) / media.FRAME_RATE <= start + 0.1
    app.wait_loaded(output.name)
    shoot(app, "trimmed")


def test_whole_file_cannot_be_trimmed(launch, media_dir):
    """TRM-2"""
    app = launch(media.make_tone(media_dir / "a.wav", MOVIE_SECONDS))
    assert not app.button_enabled("✂")
    app.press("space")
    app.press("right")
    time.sleep(0.5)
    app.click_button("【")
    assert app.button_enabled("✂")
    app.press("r")
    wait_until(lambda: not app.button_enabled("✂"), 3, "✂ ボタンの無効化")


def test_trim_drops_cover_and_attachment(launch, media_dir):
    """TRM-8、TRM-9"""
    movie = media.make_movie(media_dir / "plain.mp4", MOVIE_SECONDS)
    cover, note = media_dir / "cover.jpg", media_dir / "note.txt"
    media.ffmpeg("-f", "lavfi", "-i", "color=red:s=320x320", "-frames:v", "1", cover)
    note.write_text("note", encoding="utf-8")
    source = media_dir / "a.mkv"
    media.ffmpeg("-i", movie, "-c", "copy", "-attach", cover, "-metadata:s:t:0", "mimetype=image/jpeg",
                 "-attach", note, "-metadata:s:t:1", "mimetype=text/plain", source)
    assert len(media.probe(source)["streams"]) == 4
    app = launch(source)
    trim_five_seconds(app, source)
    app.wait_loaded("a_mod.mkv")
    assert [s[1] for s in streams_of(media_dir / "a_mod.mkv")] == ["h264", "aac"]


def test_out_point_at_end_keeps_tail(launch, media_dir):
    source = media.make_movie(media_dir / "a.mp4", MOVIE_SECONDS)
    app = launch(source)
    app.press("space")
    app.press("right")
    time.sleep(0.5)
    app.click_button("【")
    app.press("right", "shift")
    wait_until(lambda: app.position_ratio() >= 0.97, 3, "末尾への移動")
    app.click_button("】")
    app.click_button("✂")
    app.wait_loaded("a_mod.mp4")
    tail = media_dir / "tail.png"
    media.ffmpeg("-sseof", "-0.5", "-i", media_dir / "a_mod.mp4", "-update", "1", tail)
    with Image.open(tail) as image:
        assert media.frame_number(image) == MOVIE_SECONDS * media.FRAME_RATE - 1


@pytest.fixture
def av1_encoder() -> None:
    """動画の変換に要る GPU の確認"""
    try:
        media.ffmpeg("-f", "lavfi", "-i", "color=s=256x256:d=0.1", "-c:v", "av1_nvenc", "-f", "null", "-")
    except AssertionError:
        pytest.skip("av1_nvenc を使える GPU がない")


def test_convert_makes_mp4(av1_encoder, launch, media_dir, shoot):
    source = media.make_movie(media_dir / "a.mp4", 6)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.mp4", 60)
    shoot(app, "converted")
    output = media_dir / "a_mod.mp4"
    assert media.codecs_of(output, "video") == ["av1"]
    assert media.duration_of(output) == pytest.approx(6, abs=0.2)


def test_convert_keeps_all_audio_and_drops_subtitles(av1_encoder, launch, media_dir):
    movie = media.make_two_track_movie(media_dir / "tracks.mkv", 4)
    script = media_dir / "a.srt"
    script.write_text("1\n00:00:00,000 --> 00:00:03,000\ntest\n", encoding="utf-8")
    source = media_dir / "a.mkv"
    media.ffmpeg("-i", movie, "-i", script, "-map", "0", "-map", "1", "-c", "copy", "-c:s", "srt", source)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.mp4", 60)
    assert [s[:2] for s in streams_of(media_dir / "a_mod.mp4")] == [
        ("video", "av1"), ("audio", "opus"), ("audio", "opus"),
    ]


def test_convert_shrinks_wide_video(av1_encoder, launch, media_dir):
    app = launch(media.make_wide_movie(media_dir / "a.mp4", 4, 2560, 1440))
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.mp4", 60)
    video = media.probe(media_dir / "a_mod.mp4")["streams"][0]
    assert (video["width"], video["height"]) == (2048, 1152)


def test_convert_audio_makes_opus(launch, media_dir):
    app = launch(media.make_tone(media_dir / "a.wav", 6))
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.opus", 30)
    output = media_dir / "a_mod.opus"
    assert media.codecs_of(output, "audio") == ["opus"]
    assert media.duration_of(output) == pytest.approx(6, abs=0.2)


def test_trim_of_processed_file_overwrites_it(launch, media_dir):
    source = media.make_movie(media_dir / "a_mod.mp4", MOVIE_SECONDS)
    app = launch(source)
    size = source.stat().st_size
    trim_five_seconds(app, source)
    wait_until(
        lambda: app.dialogs()
        or [(e.name, e.stat().st_size != size) for e in os.scandir(media_dir)] == [("a_mod.mp4", True)],
        20, "上書きの完了",
    )
    app.wait_loaded("a_mod.mp4")
    assert media.duration_of(source) < 7
    assert sorted(p.name for p in media_dir.glob("*.mp4")) == ["a_mod.mp4"]


def test_trim_with_reversed_range_shows_error(launch, media_dir):
    app = launch(media.make_movie(media_dir / "a.mp4", MOVIE_SECONDS))
    app.press("space")
    app.press("right")
    time.sleep(0.5)
    app.press("[")
    time.sleep(QT_CLICK_DELAY)
    app.press("left")
    time.sleep(0.5)
    app.press("]")
    app.click_button("✂")
    assert wait_until(app.dialogs, 3, "エラーの表示") == ["範囲エラー"]
    app.close_dialogs()
    assert not (media_dir / "a_mod.mp4").exists()


def select_after(app, seconds: int) -> None:
    """一時停止して、5 秒の位置から seconds 秒間の区間を指定する操作"""
    app.press("space")
    app.press("left")
    app.press("right")
    time.sleep(0.5)
    app.click_button("【")
    for _ in range(seconds // 5):
        app.press("right")
    time.sleep(0.5)
    app.click_button("】")


@pytest.fixture(scope="module")
def long_flac() -> Path:
    """トリムに時間がかかる、長い .flac"""
    path = MEDIA_DIR / "long.flac"
    media.ffmpeg("-f", "lavfi", "-i", "sine=f=440:r=48000:d=5400", "-af", "volume=0.1", path)
    return path


def percent(app) -> int:
    """ステータスバーに出ている進捗（出ていないときは -1）"""
    shown = re.fullmatch(r"(?:変換中|トリム中)：(\d+)%", app.status().output)
    return int(shown.group(1)) if shown else -1


@pytest.mark.parametrize("how", ["button", "menu"])
def test_cancelled_trim_leaves_nothing(launch, long_flac, how):
    """ENC-4、ENC-5、ENC-6"""
    app = launch(long_flac)
    app.press("space")
    app.press("right", "shift")
    time.sleep(0.5)
    app.click_button("【")
    app.click_button("✂")
    assert percent(app) >= 0, "中止する前にトリムが終わった"
    if how == "button":
        app.click_button("■")
    else:
        app.choose_menu("トリムを中止する")
    wait_until(lambda: app.status().output == "", 3, "中止")
    time.sleep(0.5)
    assert app.dialogs() == [] and "long.flac" in app.title()
    assert not list(long_flac.parent.glob("*_mod*")) and not list(app.work_dir.glob("avply_*.flac"))


def test_menu_is_disabled_while_trimming(launch, long_flac):
    """ENC-3"""
    app = launch(long_flac)
    app.press("space")
    app.press("right", "shift")
    time.sleep(0.5)
    app.click_button("【")
    app.click_button("✂")
    assert percent(app) >= 0, "メニューを開く前にトリムが終わった"
    assert not app.menu_item_enabled("ファイルを開く")


def test_operations_are_ignored_while_converting(launch, media_dir):
    """ENC-2、ENC-3、ENC-12"""
    source = media.make_long_opus(media_dir / "long.opus", 10800)
    media.make_tone(media_dir / "next.wav", 8)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    first = wait_until(lambda: max(percent(app), 0), 10, "進捗の表示")
    before, position = app.status(), app.position_ratio()
    for key, *modifiers in [
        ("space",), ("right",), ("up", "ctrl"), ("down",), ("g",), ("c",), ("s",), ("r",), ("right", "alt"),
    ]:
        app.press(key, *modifiers)
    app.wheel("RangeSlider", True)
    app.drag_slider([0.5, 0.5])
    time.sleep(0.5)
    after = app.status()
    assert percent(app) > first, "進捗が進まない"
    assert (after.speed, after.volume, after.clarity, after.subtitle, after.clock) == (
        before.speed, before.volume, before.clarity, before.subtitle, before.clock)
    assert app.position_ratio() == position
    assert media.red_width(app.capture_slider()) > 0, "区間が消えた"
    assert source.name in app.title() and percent(app) >= 0
    app.close()
    assert not list(media_dir.glob("*_mod*")) and not list(app.work_dir.glob("avply_*.opus"))


def test_existing_names_are_skipped(launch, media_dir):
    """OUT-2"""
    source = media.make_tone(media_dir / "a.wav", 20)
    for name in ("a_mod.wav", "a_mod2.wav"):
        (media_dir / name).write_bytes(b"keep")
    app = launch(source)
    select_after(app, 5)
    app.click_button("✂")
    app.wait_loaded("a_mod3.wav")
    assert [(media_dir / name).read_bytes() for name in ("a_mod.wav", "a_mod2.wav")] == [b"keep"] * 2


def test_uuid_is_used_when_numbers_run_out(launch, media_dir):
    """OUT-6"""
    source = media.make_tone(media_dir / "a.wav", 20)
    for number in ["", *range(2, 101)]:
        (media_dir / f"a_mod{number}.wav").touch()
    app = launch(source)
    select_after(app, 5)
    app.click_button("✂")
    app.wait_loaded("a_mod_")
    assert re.fullmatch(r"avply - a_mod_[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}\.wav", app.title())


def test_convert_of_processed_file_overwrites_other_file(launch, media_dir):
    """OUT-7、OUT-4"""
    source = media.make_tone(media_dir / "a_mod.wav", 6)
    original = source.read_bytes()
    (media_dir / "a_mod.opus").write_bytes(b"old")
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.opus")
    assert media.duration_of(media_dir / "a_mod.opus") == pytest.approx(6, abs=0.2)
    assert source.read_bytes() == original
    assert sorted(p.name for p in media_dir.iterdir()) == ["a_mod.opus", "a_mod.wav"]


@pytest.mark.parametrize(("button", "seconds"), [("【", 15), ("】", 5)])
def test_missing_side_of_range_means_end_of_file(launch, media_dir, button, seconds):
    """RNG-5"""
    app = launch(media.make_tone(media_dir / "a.wav", 20))
    app.press("space")
    app.press("left")
    app.press("right")
    time.sleep(0.5)
    app.click_button(button)
    app.click_button("✂")
    app.wait_loaded("a_mod.wav")
    assert media.duration_of(media_dir / "a_mod.wav") == pytest.approx(seconds, abs=0.1)


def test_out_point_after_playing_to_end_is_whole_length(launch, media_dir):
    """RNG-6"""
    app = launch(media.make_movie(media_dir / "a.mkv", 8, audio_seconds=8.2))
    app.press("space")
    app.press("left")
    app.press("right")
    time.sleep(0.5)
    app.click_button("【")
    app.press("space")
    wait_until(lambda: app.position_ratio() >= 0.97 and not app.is_playing(), 8, "末尾への到達")
    app.click_button("】")
    app.click_button("✂")
    app.wait_loaded("a_mod.mkv")
    assert media.duration_of(media_dir / "a_mod.mkv") == pytest.approx(3.2, abs=0.15)


def test_opening_file_clears_range(launch, media_dir):
    """RNG-7"""
    app = launch(media.make_tone(media_dir / "1.wav", 20))
    media.make_tone(media_dir / "2.wav", 20)
    select_after(app, 5)
    assert media.red_width(app.capture_slider()) > 0
    app.press("right", "alt")
    app.wait_loaded("2.wav")
    assert media.red_width(app.capture_slider()) == 0
    assert not app.button_enabled("✂"), "表示だけが消え、区間が残っている"
