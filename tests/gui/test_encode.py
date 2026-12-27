# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""トリムと変換の回帰テスト"""

import time
from pathlib import Path

import pytest
from PIL import Image

import media
from avply_app import wait_until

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
    "32bit.flac": lambda path: media.make_tone(
        path, MOVIE_SECONDS, "-c:a", "flac", "-sample_fmt", "s32",
        "-bits_per_raw_sample", "32", "-strict", "experimental",
    ),
}


UNWRITABLE_KINDS = {"mov_text.mkv": "subtitle", "video.opus": "video"}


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


def test_convert_makes_mp4(launch, media_dir, shoot):
    try:
        media.ffmpeg("-f", "lavfi", "-i", "color=s=256x256:d=0.1", "-c:v", "av1_nvenc", "-f", "null", "-")
    except AssertionError:
        pytest.skip("av1_nvenc を使える GPU がない")
    source = media.make_movie(media_dir / "a.mp4", 6)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    app.wait_loaded("a_mod.mp4", 60)
    shoot(app, "converted")
    output = media_dir / "a_mod.mp4"
    assert media.codecs_of(output, "video") == ["av1"]
    assert media.duration_of(output) == pytest.approx(6, abs=0.2)
