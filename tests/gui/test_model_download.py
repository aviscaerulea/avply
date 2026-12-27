# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""字幕モデルのダウンロードの回帰テスト

外部とは通信せず、テストの中で立てた HTTP サーバーから偽のモデルを配る。
各テストの説明の先頭にある記号は spec.md の要件の番号を指す。
"""

import random
import re
import shutil
import threading
import time
from collections.abc import Iterator
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pytest

import media
from avply_app import wait_until
from conftest import APP_DIR

DIALOG = "字幕モデルのダウンロード"
MODEL_NAME = "test.bin"
MODEL_DIR = APP_DIR / "model"
LAST_PIECE = 1000
PROGRESS_INTERVAL = 0.3
CONTENT = random.Random(0).randbytes(1_000_000)


class ModelServer(ThreadingHTTPServer):
    """偽のモデルを配るサーバー

    hold_at バイト目まで送ると、release を立てるまで残りを送らない。
    ranges には、届いた要求ごとの Range ヘッダー（ないときは None）が入る。
    """

    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), ModelHandler)
        self.status = 200
        self.hold_at = len(CONTENT)
        self.release = threading.Event()
        self.ranges: list[str | None] = []


class ModelHandler(BaseHTTPRequestHandler):
    """要求 1 件への応答"""

    server: ModelServer

    def do_GET(self) -> None:
        """モデルの中身か、失敗の応答"""
        requested = self.headers["Range"]
        self.server.ranges.append(requested)
        if self.server.status != 200:
            self.send_error(self.server.status)
            return
        start = int(re.fullmatch(r"bytes=(\d+)-", requested).group(1)) if requested else 0
        self.send_response(206 if requested else 200)
        self.send_header("Content-Length", str(len(CONTENT) - start))
        if requested:
            self.send_header("Content-Range", f"bytes {start}-{len(CONTENT) - 1}/{len(CONTENT)}")
        self.end_headers()
        hold_at = max(start, self.server.hold_at)
        try:
            self.wfile.write(CONTENT[start:hold_at - LAST_PIECE])
            time.sleep(PROGRESS_INTERVAL)
            self.wfile.write(CONTENT[hold_at - LAST_PIECE:hold_at])
            self.server.release.wait(30)
            self.wfile.write(CONTENT[hold_at:])
        except ConnectionError:
            pass

    def log_message(self, *_) -> None:
        """標準エラーへの記録の抑止"""
        pass


@pytest.fixture
def server(configure) -> Iterator[ModelServer]:
    """モデルの配布元をテスト用のサーバーに替え、モデルがない状態にしたサーバー"""
    with ModelServer() as running:
        threading.Thread(target=running.serve_forever, daemon=True).start()
        configure({"subtitle": {
            "model": MODEL_NAME, "model_url": f"http://127.0.0.1:{running.server_port}/",
        }})
        yield running
        running.release.set()
        running.shutdown()
    if MODEL_DIR.exists():
        shutil.rmtree(MODEL_DIR)


def wait_subtitle(app, state: str, timeout: float = 10) -> None:
    """字幕の状態の表示が state になるまでの待機"""
    wait_until(lambda: app.status().subtitle == state, timeout, f"字幕の {state} 表示")


def test_declined_download_turns_subtitle_off(launch, server, media_dir):
    """SUB-11、SUB-12"""
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("s")
    app.answer_dialog(DIALOG, "No")
    wait_subtitle(app, "OFF")
    assert server.ranges == []


def test_interrupted_download_resumes(launch, server, media_dir, expected_warnings, shoot):
    """SUB-11、SUB-13、SUB-14、SUB-17"""
    expected_warnings += ["whisper", "モデルのロードに失敗", "壊れた字幕モデルを削除"]
    model, part = MODEL_DIR / MODEL_NAME, MODEL_DIR / f"{MODEL_NAME}.part"
    app = launch(media.make_movie(media_dir / "a.mp4", 60))

    server.hold_at = len(CONTENT) // 2
    app.press("s")
    app.answer_dialog(DIALOG, "Yes")
    wait_subtitle(app, "DL 50%")
    shoot(app, "downloading")
    app.press("s")
    wait_subtitle(app, "OFF")
    assert not model.exists()
    assert part.read_bytes() == CONTENT[:server.hold_at]

    resumed_from = server.hold_at
    server.hold_at = len(CONTENT) * 3 // 4
    app.press("s")
    app.answer_dialog(DIALOG, "Yes")
    wait_subtitle(app, "DL 75%")
    assert server.ranges == [None, f"bytes={resumed_from}-"]
    assert CONTENT.startswith(part.read_bytes()) and part.stat().st_size > resumed_from

    server.release.set()
    wait_subtitle(app, "ERR", 30)
    wait_until(lambda: not model.exists() and not part.exists(), 5, "壊れたモデルの削除")
    app.press("s")
    wait_subtitle(app, "OFF")
    app.press("s")
    app.answer_dialog(DIALOG, "No")


def test_failed_download_shows_error(launch, server, media_dir, expected_warnings):
    """SUB-15"""
    expected_warnings += ["ダウンロードに失敗", "字幕モデルの取得に失敗"]
    server.status = 404
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("s")
    app.answer_dialog(DIALOG, "Yes")
    wait_subtitle(app, "ERR")
    assert not (MODEL_DIR / MODEL_NAME).exists()


def test_missing_absolute_model_shows_error(launch, configure, media_dir, expected_warnings):
    """SUB-16"""
    expected_warnings += ["指定された字幕モデルが見つからない"]
    configure({"subtitle": {"model": (media_dir / "missing.bin").as_posix()}})
    app = launch(media.make_movie(media_dir / "a.mp4", 12))
    app.press("s")
    wait_subtitle(app, "ERR")
    assert app.dialogs() == []
