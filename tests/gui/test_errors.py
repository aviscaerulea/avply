# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""エラー時の動作の回帰テスト

各テストの説明の先頭にある記号は spec.md の要件の番号を指す。
"""

import ctypes
import msvcrt
import shutil
import subprocess
import time
from collections.abc import Iterator
from contextlib import contextmanager
from ctypes import wintypes
from pathlib import Path

import pytest

import media
from avply_app import wait_until
from conftest import APP_DIR, RESULT_DIR
from test_playback import pause

LOCKED_BYTES = 200_000
NO_DECODER = ["No SW decoder found"]
FFMPEG_WITHOUT_NVENC = "@echo libsvtav1\n@exit /b 0\n"


def installed_program(name: str) -> Path:
    """PATH にある実行ファイルの実体（Scoop の shim は指す先をたどる）"""
    found = Path(shutil.which(name))
    shim = found.with_suffix(".shim")
    if not shim.exists():
        return found
    return Path(shim.read_text(encoding="utf-8").split('"')[1])


@pytest.fixture(scope="session")
def tools() -> Path:
    """本物の ffprobe.exe だけを置いたフォルダー"""
    directory = RESULT_DIR / "tools"
    directory.mkdir()
    shutil.copy(installed_program("ffprobe"), directory / "ffprobe.exe")
    return directory


def leftovers(app, source: Path) -> list[str]:
    """入力と同じフォルダーにできたファイルと、残った一時ファイルの名前"""
    created = [p.name for p in source.parent.iterdir() if "_mod" in p.name and p != source]
    return created + [p.name for p in app.work_dir.glob("avply_????????-*")]


def select_middle(app) -> None:
    """一時停止して 5 秒間の区間を指定する操作"""
    pause(app)
    app.click_button("【")
    app.press("right")
    time.sleep(0.5)
    app.click_button("】")


@contextmanager
def locked_middle(path: Path) -> Iterator[None]:
    """ファイルの中ほどを、ほかのプロセスが読めない状態にする区間"""
    with path.open("r+b") as file:
        file.seek(path.stat().st_size // 2)
        msvcrt.locking(file.fileno(), msvcrt.LK_NBLCK, LOCKED_BYTES)
        try:
            yield
        finally:
            file.seek(path.stat().st_size // 2)
            msvcrt.locking(file.fileno(), msvcrt.LK_UNLCK, LOCKED_BYTES)


def crash(process: subprocess.Popen) -> None:
    """無効な番地を実行するスレッドを足して、プロセスを異常終了させる操作"""
    create_thread = ctypes.WinDLL("kernel32", use_last_error=True).CreateRemoteThread
    create_thread.restype = wintypes.HANDLE
    create_thread.argtypes = [
        wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_void_p,
        wintypes.DWORD, ctypes.c_void_p,
    ]
    assert create_thread(int(process._handle), None, 0, 1, None, 0, None), ctypes.get_last_error()


def test_broken_file_shows_error(launch, media_dir, expected_warnings):
    """OPN-11"""
    expected_warnings += ["Could not open media", "Could not open file"]
    source = media_dir / "broken.mp4"
    source.write_bytes(b"\x00" * 10_000)
    app = launch(source, loads=False)
    app.dismiss_errors("エラー", "")
    good = media.make_movie(media_dir / "good.mp4", 8)
    app.press("right", "alt")
    app.wait_loaded(good.name)


def close_playback_error(app) -> None:
    """再生できないことを伝えるダイアログを 1 つだけ閉じる操作"""
    dialog = app.wait_dialog("エラー")
    message = "".join(label.CurrentName for label in app.elements("QLabel", dialog))
    assert "再生できませんでした" in message, message
    app.answer_dialog("エラー", "OK")


def test_undecodable_video_shows_error_once(launch, media_dir, expected_warnings):
    """OPN-12（映像）"""
    expected_warnings += NO_DECODER
    source = media_dir / "a.mp4"
    media.ffmpeg(*media.video_input(4), "-pix_fmt", "yuv422p10le", "-c:v", "liboapv", source)
    app = launch(source, loads=False)
    close_playback_error(app)
    wait_until(lambda: app.position_ratio() >= 0.97 and not app.is_playing(), 8, "末尾への到達")
    time.sleep(1)
    assert not app.dialogs(), "末尾で同じエラーをもう一度出した"


def test_undecodable_audio_shows_error_and_keeps_video(launch, media_dir, expected_warnings):
    """OPN-12（音声）"""
    expected_warnings += NO_DECODER
    source = media_dir / "a.mkv"
    media.ffmpeg(*media.video_input(12), *media.tone_input(12), *media.H264, "-c:a", "flac", source)
    content = source.read_bytes()
    assert content.count(b"A_FLAC") == 1
    source.write_bytes(content.replace(b"A_FLAC", b"A_NONE"))
    app = launch(source, loads=False)
    close_playback_error(app)
    app.wait_loaded(source.name)
    before = media.frame_number(app.capture_video(media.ASPECT))
    time.sleep(1)
    assert app.is_playing()
    assert media.frame_number(app.capture_video(media.ASPECT)) > before, "映像が止まった"


def test_missing_ffmpeg_is_reported_and_disables_output(launch, configure, tools, media_dir):
    """OPN-18、CFG-8、ENC-11"""
    configure({"ffmpeg": {"path": (tools / "none.exe").as_posix()}})
    source = media.make_movie(media_dir / "a.mp4", 20)
    app = launch(source, loads=False)
    app.dismiss_errors("設定エラー", "avply.toml")
    app.wait_loaded(source.name)
    select_middle(app)
    assert media.red_width(app.capture_slider()) > 0, "区間を指定できていない"
    trim = next(b for b in app.elements("QPushButton") if b.CurrentName == "✂")
    assert not trim.CurrentIsEnabled, "ffmpeg がないのにトリムを受け付ける"
    assert not app.menu_item_enabled("ファイルを変換する"), "ffmpeg がないのに変換を受け付ける"


def test_missing_ffprobe_shows_error_on_open(launch, configure, media_dir):
    """OPN-19"""
    lonely = media_dir / "ffmpeg.exe"
    lonely.touch()
    configure({"ffmpeg": {"path": lonely.as_posix()}})
    app = launch(media.make_movie(media_dir / "a.mp4", 8), loads=False)
    app.dismiss_errors("エラー", "動画情報を取得できませんでした")


def test_failed_trim_shows_reason_and_leaves_no_file(launch, media_dir):
    """ENC-9（トリム。中身が FLAC の .mp3 は、mp3 として書き出せない）"""
    source = media.make_tone(media_dir / "a.mp3", 20, "-f", "flac")
    app = launch(source)
    select_middle(app)
    app.click_button("✂")
    app.dismiss_errors("トリムエラー", "Invalid audio stream")
    assert leftovers(app, source) == []
    assert app.status().output == "トリム失敗"


def test_convert_without_gpu_shows_reason_and_leaves_no_file(launch, media_dir):
    """ENC-9（変換）、CNV-7"""
    source = media.make_movie(media_dir / "a.mp4", 8)
    app = launch(source, variables={"CUDA_VISIBLE_DEVICES": "-1"})
    app.choose_menu("ファイルを変換する")
    app.dismiss_errors("変換エラー", "no CUDA-capable device")
    assert leftovers(app, source) == []
    assert app.status().output == "変換失敗"


def test_failed_waveform_shows_center_line(launch, configure, tools, media_dir, shoot):
    """BAR-7（生成の失敗）"""
    fake = tools / "failing.cmd"
    fake.write_text("@exit /b 1\n", encoding="ascii")
    configure({"ffmpeg": {"path": fake.as_posix()}})
    app = launch(media.make_tone(media_dir / "a.wav", 20))
    pause(app)
    app.click_button(1)
    wait_until(lambda: media.has_center_line(app.capture_slider()), 5, "中央の線の表示")
    shoot(app, "center-line")


def test_convert_with_ffmpeg_lacking_nvenc_shows_gpu_error(launch, configure, tools, media_dir):
    """CNV-6"""
    fake = tools / "without_nvenc.cmd"
    fake.write_text(FFMPEG_WITHOUT_NVENC, encoding="ascii")
    configure({"ffmpeg": {"path": fake.as_posix()}})
    source = media.make_movie(media_dir / "a.mp4", 8)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    app.dismiss_errors("GPU エラー", "NVIDIA GPU")
    assert leftovers(app, source) == []
    assert app.status().output == ""


def test_trim_with_read_error_fails(launch, media_dir, expected_warnings):
    """ENC-10（読み取りエラー）"""
    source = media.make_tone(media_dir / "a.wav", 20)
    app = launch(source)
    pause(app)
    app.press("right", "shift")
    time.sleep(0.5)
    app.press("left")
    time.sleep(0.5)
    app.click_button("】")
    with locked_middle(source):
        app.click_button("✂")
        app.dismiss_errors("トリムエラー", "読み取り中にエラー")
    assert leftovers(app, source) == []


def test_trim_without_data_fails(launch, media_dir, expected_warnings):
    """ENC-10（出力にデータがない）"""
    whole = media_dir / "whole.mp4"
    media.ffmpeg("-i", media.make_movie(media_dir / "made.mp4", 20), "-c", "copy", "-movflags", "+faststart", whole)
    source = media_dir / "cut.mp4"
    source.write_bytes(whole.read_bytes()[:whole.stat().st_size // 3])
    app = launch(source)
    pause(app)
    app.drag_slider([0.8, 0.8])
    time.sleep(0.5)
    app.click_button("【")
    app.click_button("✂")
    app.dismiss_errors("トリムエラー", "出力にデータが含まれていません")
    assert leftovers(app, source) == []


def test_locked_output_keeps_original(launch, media_dir):
    """OUT-5"""
    source = media.make_tone(media_dir / "a_mod.wav", 20)
    original = source.read_bytes()
    app = launch(source)
    select_middle(app)
    with source.open("rb"):
        app.click_button("✂")
        app.dismiss_errors("トリムエラー", "上書きできませんでした")
    assert source.read_bytes() == original
    assert [p.name for p in media_dir.iterdir()] == ["a_mod.wav"]
    app.wait_loaded("a_mod.wav")


def test_unreadable_config_values_fall_back(launch, configure, media_dir):
    """CFG-3"""
    (APP_DIR / "avply.local.toml").write_text(
        '[audio]\nvolume = "loud"\nsilence_tone_enabled = false\n[playback]\nspeed = 1.5\n[seek\nright_ms =\n',
        encoding="utf-8",
    )
    app = launch(media.make_movie(media_dir / "a.mp4", 8))
    assert (app.status().volume, app.status().speed) == (100, 1.5)


def test_crash_leaves_dump(launch, media_dir):
    """LOG-3"""
    app = launch(media.make_movie(media_dir / "a.mp4", 20))
    app.closed = True
    crash(app.process)
    dump = app.work_dir / "avply_crash.dmp"
    wait_until(lambda: dump.exists() and dump.stat().st_size > 0, 15, "ダンプの作成")
    assert app.process.wait(30) != 0
    dump.unlink()
