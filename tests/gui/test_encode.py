# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""トリムと変換の回帰テスト"""

import os
import time
from pathlib import Path

import pytest
from PIL import Image

import media
from avply_app import QT_CLICK_DELAY, wait_until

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
