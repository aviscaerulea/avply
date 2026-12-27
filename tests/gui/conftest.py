# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""回帰テストの準備と後始末

ビルド済みの avply を out/gui-test/app へ写し、テストごとに起動と終了を検査する。
撮影した画面とその一覧画像は out/gui-test/ に残す。
"""

import json
import re
import shutil
import winreg
from collections.abc import Callable, Iterator
from pathlib import Path

import pytest
from PIL import Image, ImageDraw

from avply_app import AvplyApp, running_avply_ids
from hidden_desktop import is_hidden

REPOSITORY = Path(__file__).resolve().parents[2]
BUILD_DIR = REPOSITORY / "out" / "Release"
RESULT_DIR = REPOSITORY / "out" / "gui-test"
APP_DIR = RESULT_DIR / "app"
MEDIA_DIR = RESULT_DIR / "media"
SHOT_DIR = RESULT_DIR / "shots"
WORK_DIR = RESULT_DIR / "work"
SUBTITLE_MODEL = BUILD_DIR / "model" / "ggml-large-v3-turbo-q5_0.bin"

EXPECTED_WARNING = "WhisperEngine: backends="

PREFERENCES_KEY = r"Software\avply\avply"
PREFERENCE_NAMES = ("topmostWhilePlaying", "singleInstance", "aboveNormalPriority")

SHEET_COLUMNS = 4
SHEET_ROWS = 5
THUMBNAIL = (400, 300)

LOCAL_CONFIG = {
    "audio": {"volume": 1.0, "silence_tone_enabled": False},
    "subtitle": {"model": SUBTITLE_MODEL.as_posix()},
}


def exit_if_avply_is_running() -> None:
    """起動中の avply があるときのテストの中止"""
    if running := running_avply_ids():
        pytest.exit(
            f"avply.exe が起動中のため中止した（プロセス ID：{running}）。"
            "多重起動の抑止が有効だと操作がそのウィンドウへ届くため、閉じてから実行する。",
            returncode=2,
        )


def pytest_sessionstart(session: pytest.Session) -> None:
    """専用のデスクトップと起動中の avply の検査と、検査対象の写しの作成"""
    if not is_hidden():
        pytest.exit("hidden_desktop.py を通さずに起動した。実行の方法は .claude/rules/gui-test.md にある。", returncode=2)
    exit_if_avply_is_running()
    if not (BUILD_DIR / "avply.exe").exists():
        pytest.exit("out/Release/avply.exe がない。先に build.ps1 を実行する。", returncode=2)
    if RESULT_DIR.exists():
        shutil.rmtree(RESULT_DIR)
    for directory in (MEDIA_DIR, SHOT_DIR, WORK_DIR):
        directory.mkdir(parents=True)
    shutil.copytree(
        BUILD_DIR, APP_DIR,
        ignore=shutil.ignore_patterns("model", "vc_redist*", "*.local.toml", "*.log", "*.lib", "*.exp"),
    )
    write_config({})


def write_config(changes: dict[str, dict]) -> None:
    """テスト用の設定に changes を重ねた avply.local.toml の作成"""
    lines = []
    for section in LOCAL_CONFIG | changes:
        lines.append(f"[{section}]")
        values = LOCAL_CONFIG.get(section, {}) | changes.get(section, {})
        lines += [f"{key} = {json.dumps(value)}" for key, value in values.items()]
    (APP_DIR / "avply.local.toml").write_text("\n".join(lines) + "\n", encoding="utf-8")


def pytest_sessionfinish(session: pytest.Session) -> None:
    """撮影した画面の一覧画像の作成"""
    shots = sorted(SHOT_DIR.glob("*.png")) if SHOT_DIR.exists() else []
    per_sheet = SHEET_COLUMNS * SHEET_ROWS
    for number, start in enumerate(range(0, len(shots), per_sheet), 1):
        make_sheet(shots[start:start + per_sheet]).save(RESULT_DIR / f"sheet{number}.png")


def make_sheet(shots: list[Path]) -> Image.Image:
    """縮小した画面を並べた 1 枚の画像"""
    cell_width, cell_height = THUMBNAIL[0] + 8, THUMBNAIL[1] + 24
    rows = -(-len(shots) // SHEET_COLUMNS)
    sheet = Image.new("RGB", (cell_width * SHEET_COLUMNS, cell_height * rows), "white")
    draw = ImageDraw.Draw(sheet)
    for index, path in enumerate(shots):
        x, y = index % SHEET_COLUMNS * cell_width, index // SHEET_COLUMNS * cell_height
        with Image.open(path) as shot:
            shot.thumbnail(THUMBNAIL)
            sheet.paste(shot, (x + 4, y + 18))
        draw.text((x + 4, y + 3), path.stem, fill="black")
    return sheet


@pytest.fixture
def media_dir(request: pytest.FixtureRequest) -> Path:
    """テストごとに分けたメディアの置き場所"""
    directory = MEDIA_DIR / test_slug(request)
    directory.mkdir(parents=True)
    return directory


@pytest.fixture
def configure() -> Iterator[Callable[[dict[str, dict]], None]]:
    """起動前に設定を変える関数（テストの後に元へ戻す）"""
    yield write_config
    write_config({})


@pytest.fixture
def shoot(request: pytest.FixtureRequest) -> Callable[[AvplyApp, str], None]:
    """画面を撮って out/gui-test/shots へ残す関数"""
    count = 0

    def save(app: AvplyApp, label: str) -> None:
        nonlocal count
        count += 1
        app.capture().save(SHOT_DIR / f"{test_slug(request)}-{count}_{label}.png")

    return save


@pytest.fixture
def expected_warnings() -> list[str]:
    """正常時にも出る警告の一部分（テストごとに足せる）"""
    return [EXPECTED_WARNING]


@pytest.fixture
def launch(request: pytest.FixtureRequest, shoot, expected_warnings) -> Iterator[Callable[..., AvplyApp]]:
    """avply を起動して再生開始まで待つ関数

    loads が偽なら再生開始を待たない。variables は avply にだけ渡す環境変数を表す。
    テストの後に、テストの中で閉じていないものを閉じ、警告ログとクラッシュダンプを検査する（終了コードと残ったダイアログは close が検査する）。
    前のものを閉じてから次を起動するときは、起動の前に警告ログを検査して消す。
    """
    apps: list[AvplyApp] = []
    work_dir = WORK_DIR / test_slug(request)
    work_dir.mkdir(parents=True)
    warning_log = APP_DIR / "avply.log"
    warning_log.unlink(missing_ok=True)

    def assert_no_warnings() -> None:
        warnings = unexpected_warnings(warning_log, expected_warnings)
        assert not warnings, "avply.log に警告が残った：\n" + "\n".join(warnings)

    def start(media: Path | None, loads: bool = True, variables: dict[str, str] | None = None) -> AvplyApp:
        if apps and all(a.closed for a in apps):
            assert_no_warnings()
            warning_log.unlink(missing_ok=True)
        exit_if_avply_is_running()
        app = AvplyApp(APP_DIR / "avply.exe", media, work_dir, variables)
        apps.append(app)
        if loads:
            app.wait_loaded(media.name)
        return app

    yield start

    try:
        for app in (a for a in apps if not a.closed):
            crashed = app.process.poll()
            assert crashed is None, f"テスト中に avply.exe が終了した（終了コード {crashed}）"
            shoot(app, "last")
            app.close()
        assert not (work_dir / "avply_crash.dmp").exists(), "クラッシュダンプができた"
        assert_no_warnings()
    finally:
        for app in apps:
            app.kill()


@pytest.fixture
def preferences() -> Iterator[Callable[..., None]]:
    """レジストリの設定 3 項目を変える関数

    3 項目がない状態で始め、テストの後に利用者の値へ戻す。
    """
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, PREFERENCES_KEY) as key:
        saved = {name: value for name in PREFERENCE_NAMES if (value := read_preference(name)) is not None}
        try:
            for name in saved:
                winreg.DeleteValue(key, name)

            def change(**values: bool) -> None:
                for name, value in values.items():
                    winreg.SetValueEx(key, name, 0, winreg.REG_SZ, str(value).lower())

            yield change
        finally:
            for name in PREFERENCE_NAMES:
                if name in saved:
                    winreg.SetValueEx(key, name, 0, winreg.REG_SZ, saved[name])
                elif read_preference(name) is not None:
                    winreg.DeleteValue(key, name)


def read_preference(name: str) -> str | None:
    """レジストリにある設定の値（ないときは None）"""
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, PREFERENCES_KEY) as key:
        try:
            return winreg.QueryValueEx(key, name)[0]
        except FileNotFoundError:
            return None


def unexpected_warnings(log: Path, expected: list[str]) -> list[str]:
    """想定した行を除いた警告"""
    lines = log.read_text(encoding="utf-8").splitlines() if log.exists() else []
    return [line for line in lines if line.strip() and not any(part in line for part in expected)]


def test_slug(request: pytest.FixtureRequest) -> str:
    """ファイル名に使えるテスト名"""
    return re.sub(r"\W+", "_", request.node.name.removeprefix("test_")).strip("_")


test_slug.__test__ = False
