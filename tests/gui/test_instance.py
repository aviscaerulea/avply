# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""多重起動の抑止と、右クリックメニューの「設定」の回帰テスト

各テストの説明の先頭にある記号は spec.md の要件の番号を指す。
"""

import ctypes
import os
import subprocess
import time
from collections.abc import Iterator
from contextlib import contextmanager
from ctypes import wintypes
from pathlib import Path

import pytest

import media
from avply_app import SW_MINIMIZE, AvplyApp, running_avply_ids, user32, wait_until
from conftest import APP_DIR, read_preference
from test_playback import pause

GWL_EXSTYLE = -20
WS_EX_TOPMOST = 0x0008
NORMAL_PRIORITY = 0x0020
ABOVE_NORMAL_PRIORITY = 0x8000
LONG_SECONDS = 7200

kernel32 = ctypes.WinDLL("kernel32")
kernel32.GetPriorityClass.argtypes = [wintypes.HANDLE]
ntdll = ctypes.WinDLL("ntdll")
ntdll.NtSuspendProcess.argtypes = [wintypes.HANDLE]
ntdll.NtResumeProcess.argtypes = [wintypes.HANDLE]


def start_again(app: AvplyApp, path: Path) -> int:
    """path を付けた 2 つ目の起動（終了コードを返す）"""
    environment = os.environ | {"TEMP": str(app.work_dir), "TMP": str(app.work_dir)}
    return subprocess.run([app.exe, path], cwd=app.work_dir, env=environment, timeout=20).returncode


@contextmanager
def second_window(app: AvplyApp, path: Path) -> Iterator[AvplyApp]:
    """path を付けて起動し、別のウィンドウとして動いている 2 つ目の avply"""
    second = AvplyApp(app.exe, path, app.work_dir)
    try:
        second.wait_loaded(path.name)
        yield second
        second.close()
    finally:
        second.kill()


def is_topmost(app: AvplyApp) -> bool:
    """ウィンドウが常に最前面の状態か"""
    return bool(user32.GetWindowLongW(app.main_window, GWL_EXSTYLE) & WS_EX_TOPMOST)


def priority_of(app: AvplyApp) -> int:
    """プロセスの優先度クラス"""
    return kernel32.GetPriorityClass(int(app.process._handle))


def test_second_launch_hands_file_to_first_window(preferences, launch, media_dir):
    """OPN-15、OPN-7"""
    preferences(singleInstance=True)
    first = media.make_movie(media_dir / "first.mp4", 20)
    second = media.make_movie(media_dir / "second.mp4", 20)
    app = launch(first)
    app.show(SW_MINIMIZE)
    assert user32.IsIconic(app.main_window)
    assert start_again(app, second) == 0
    app.wait_loaded(second.name)
    assert not user32.IsIconic(app.main_window), "最小化したままで前面に出ない"
    assert running_avply_ids() == [app.process.pid]

    pause(app)
    app.press("right", "shift")
    wait_until(lambda: app.position_ratio() > 0.9, 3, "末尾への移動")
    assert start_again(app, second) == 0
    wait_until(lambda: 0 < app.position_ratio() < 0.5, 5, "同じファイルを先頭から再生")


def test_second_launch_does_not_interrupt_conversion(preferences, launch, media_dir):
    """OPN-16（変換中）、WIN-13、ENC-12"""
    preferences(singleInstance=True)
    other = media.make_movie(media_dir / "other.mp4", 8)
    source = media.make_long_opus(media_dir / "long.opus", LONG_SECONDS)
    app = launch(source)
    app.choose_menu("ファイルを変換する")
    wait_until(lambda: app.status().output.startswith("変換中"), 5, "変換の開始")
    assert start_again(app, other) == 0
    app.press("?", "shift")
    wait_until(app.dialogs, 3, "変換中の操作一覧の表示")
    app.close_dialogs()
    assert app.status().output.startswith("変換中"), "確かめる前に変換が終わった"
    assert source.name in app.title()
    app.close()
    assert not list(media_dir.glob("*_mod*")) and not list(app.work_dir.glob("avply_*.opus"))


def test_second_launch_is_ignored_while_load_error_is_shown(preferences, launch, media_dir, expected_warnings):
    """OPN-16（エラーの表示中）"""
    expected_warnings += ["Could not open media", "Could not open file"]
    preferences(singleInstance=True)
    broken = media_dir / "broken.mp4"
    broken.write_bytes(b"\x00" * 10_000)
    good = media.make_movie(media_dir / "good.mp4", 8)
    app = launch(broken, loads=False)
    app.wait_dialog("エラー")
    assert start_again(app, good) == 0
    time.sleep(1)
    app.dismiss_errors("エラー", "")
    assert good.name not in app.title()
    assert start_again(app, good) == 0
    app.wait_loaded(good.name)


def test_second_window_opens_when_first_does_not_answer(preferences, launch, media_dir):
    """OPN-17"""
    preferences(singleInstance=True)
    app = launch(media.make_movie(media_dir / "first.mp4", 20))
    second = media.make_movie(media_dir / "second.mp4", 20)
    ntdll.NtSuspendProcess(int(app.process._handle))
    try:
        with second_window(app, second):
            pass
    finally:
        ntdll.NtResumeProcess(int(app.process._handle))


def test_settings_are_off_until_changed(preferences, launch, media_dir):
    """CFG-7"""
    app = launch(media.make_movie(media_dir / "first.mp4", 20))
    assert not is_topmost(app) and priority_of(app) == NORMAL_PRIORITY
    with second_window(app, media.make_movie(media_dir / "second.mp4", 20)):
        assert len(running_avply_ids()) == 2


def test_topmost_only_while_playing(preferences, launch, media_dir):
    """WIN-16、CFG-6（最前面）"""
    movie = media.make_movie(media_dir / "a.mp4", 30)
    app = launch(movie)
    app.toggle_setting("再生中は常に最前面に表示する")
    wait_until(lambda: is_topmost(app), 3, "再生中の最前面")
    pause(app)
    assert not is_topmost(app), "一時停止しても最前面のまま"
    app.close()
    assert read_preference("topmostWhilePlaying") == "true"
    app = launch(movie)
    wait_until(lambda: is_topmost(app), 3, "次回の起動でも最前面")


def test_priority_changes_at_once_and_is_kept(preferences, launch, media_dir):
    """WIN-17、CFG-6（優先度）"""
    movie = media.make_movie(media_dir / "a.mp4", 30)
    app = launch(movie)
    app.toggle_setting("プロセス優先度を通常以上にする")
    wait_until(lambda: priority_of(app) == ABOVE_NORMAL_PRIORITY, 3, "優先度の変更")
    app.close()
    assert priority_of(launch(movie)) == ABOVE_NORMAL_PRIORITY


def test_single_player_setting_works_from_next_start(preferences, launch, media_dir):
    """CFG-9、CFG-6（ひとつのプレイヤー）"""
    first = media.make_movie(media_dir / "first.mp4", 30)
    second = media.make_movie(media_dir / "second.mp4", 30)
    app = launch(first)
    app.toggle_setting("常にひとつのプレイヤーで再生する")
    with second_window(app, second):
        pass
    app.close()
    app = launch(first)
    assert start_again(app, second) == 0
    app.wait_loaded(second.name)
