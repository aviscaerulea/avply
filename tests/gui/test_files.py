# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""avply が残すログと一時ファイルの回帰テスト

各テストの説明の先頭にある記号は spec.md の要件の番号を指す。
"""

import os
import time

import media
from avply_app import wait_until
from conftest import APP_DIR, WORK_DIR, test_slug

DAY_SECONDS = 86400


def test_first_warning_replaces_old_log(launch, configure, media_dir, expected_warnings):
    """LOG-1、LOG-2"""
    expected_warnings += ["指定された字幕モデルが見つからない"]
    configure({"subtitle": {"model": (media_dir / "missing.bin").as_posix()}})
    log = APP_DIR / "avply.log"
    log.write_text("前回の警告\n", encoding="utf-8")
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    assert log.read_text(encoding="utf-8") == "前回の警告\n", "警告がないのに前回のログが消えた"
    app.press("s")
    wait_until(lambda: "前回の警告" not in log.read_text(encoding="utf-8"), 5, "前回のログの消去")
    assert "字幕モデルが見つからない" in log.read_text(encoding="utf-8")


def test_unused_waveform_cache_is_removed(launch, media_dir, request):
    """LOG-5"""
    work_dir = WORK_DIR / test_slug(request)
    old, recent = work_dir / "avply_wave_old.png", work_dir / "avply_wave_recent.png"
    for path, days in ((old, 61), (recent, 59)):
        path.touch()
        used = time.time() - days * DAY_SECONDS
        os.utime(path, (used, used))
    launch(media.make_tone(media_dir / "a.wav", 12))
    wait_until(lambda: not old.exists(), 5, "古いキャッシュの削除")
    assert recent.exists()
    wait_until(lambda: len(list(work_dir.glob("avply_wave_*.png"))) == 2, 5, "新しいキャッシュの作成")
