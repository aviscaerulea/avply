# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""ウィンドウの題名、位置、大きさの回帰テスト

各テストの説明の先頭にある記号は spec.md の要件の番号を指す。
"""

import ctypes
from ctypes import wintypes

import pytest

import media
from avply_app import SW_MAXIMIZE, SW_MINIMIZE, SW_RESTORE, user32, wait_until, window_rect

SPI_GETWORKAREA = 0x0030
DWMWA_EXTENDED_FRAME_BOUNDS = 9
WMSZ_RIGHT = 2
WMSZ_BOTTOM = 6
PLACE = (120, 90)


def work_area() -> tuple[int, int, int, int]:
    """主モニタの作業領域"""
    rect = wintypes.RECT()
    user32.SystemParametersInfoW(SPI_GETWORKAREA, 0, ctypes.byref(rect), 0)
    return rect.left, rect.top, rect.right, rect.bottom


def visible_rect(window: int) -> tuple[int, int, int, int]:
    """影と見えない枠を除いたウィンドウの画面座標"""
    rect = wintypes.RECT()
    ctypes.windll.dwmapi.DwmGetWindowAttribute(
        wintypes.HWND(window), DWMWA_EXTENDED_FRAME_BOUNDS, ctypes.byref(rect), ctypes.sizeof(rect)
    )
    return rect.left, rect.top, rect.right, rect.bottom


def test_first_file_sets_title_size_and_center(launch, media_dir):
    """WIN-1、WIN-2、WIN-4"""
    app = launch(media.make_movie(media_dir / "a.mp4", 8))
    assert app.title() == "avply - a.mp4"
    assert app.client_size()[0] == pytest.approx(media.WIDTH, abs=1)
    left, top, right, bottom = visible_rect(app.main_window)
    area = work_area()
    assert left + right == pytest.approx(area[0] + area[2], abs=2)
    assert top + bottom == pytest.approx(area[1] + area[3], abs=2)


def test_large_video_is_limited_by_configured_ratio(launch, configure, media_dir):
    """WIN-5"""
    configure({"window": {"initial_screen_ratio": 0.5}})
    app = launch(media.make_wide_movie(media_dir / "a.mp4", 4, 3840, 2160))
    area = work_area()
    limits = [(area[2] - area[0]) / 2, (area[3] - area[1]) / 2]
    size = [side * app.scale() for side in app.client_size()]
    assert size[0] <= limits[0] + 1 and size[1] <= limits[1] + 1
    assert max(size[0] / limits[0], size[1] / limits[1]) == pytest.approx(1, abs=0.01)
    lower_height = app.client_size()[1] - app.client_size()[0] * 9 / 16
    assert 60 < lower_height < 160, f"縦横比が変わった（映像の下の高さ {lower_height}）"


def test_later_file_keeps_top_left_and_resizes(launch, media_dir):
    """WIN-3、WIN-4、WIN-18"""
    app = launch(media.make_movie(media_dir / "1.mp4", 8))
    media.make_wide_movie(media_dir / "2.mp4", 8, 960, 540)
    area = work_area()
    place = (area[2] - 300, area[3] - 200)
    app.move_to(*place)
    app.press("right", "alt")
    app.wait_loaded("2.mp4")
    assert window_rect(app.main_window)[:2] == place
    assert app.client_size()[0] == pytest.approx(960, abs=1)


def open_next_while_maximized(launch, media_dir):
    """PLACE に置いて最大化したウィンドウで、次のファイルを開いた後の avply"""
    app = launch(media.make_movie(media_dir / "1.mp4", 8))
    media.make_movie(media_dir / "2.mp4", 8)
    app.move_to(*PLACE)
    app.show(SW_MAXIMIZE)
    assert user32.IsZoomed(app.main_window)
    app.press("right", "alt")
    app.wait_loaded("2.mp4")
    return app


def test_opening_file_leaves_maximized_state(launch, media_dir):
    """WIN-6（最大化の解除）"""
    app = open_next_while_maximized(launch, media_dir)
    assert not user32.IsZoomed(app.main_window)
    assert app.client_size()[0] == pytest.approx(media.WIDTH, abs=1)


def test_opening_file_returns_to_place_before_maximized(launch, media_dir):
    """WIN-6（位置）"""
    app = open_next_while_maximized(launch, media_dir)
    assert window_rect(app.main_window)[:2] == PLACE


def test_restore_after_maximized_and_minimized_returns_to_place(launch, media_dir):
    """最小化を挟んで最大化を解いたときの位置"""
    app = launch(media.make_movie(media_dir / "a.mp4", 8))
    app.move_to(*PLACE)
    app.show(SW_MAXIMIZE)
    app.show(SW_MINIMIZE)
    app.show(SW_RESTORE)
    wait_until(lambda: user32.IsZoomed(app.main_window), 3, "最小化から最大化への復帰")
    for _ in range(2):
        app.show(SW_RESTORE)
        wait_until(lambda: not user32.IsZoomed(app.main_window), 3, "最大化の解除")
        assert window_rect(app.main_window)[:2] == PLACE
        app.show(SW_MAXIMIZE)


@pytest.mark.parametrize(("edge", "dx", "dy"), [(WMSZ_RIGHT, 320, 0), (WMSZ_BOTTOM, 0, 180)])
def test_dragging_edge_keeps_aspect_ratio(launch, media_dir, edge, dx, dy):
    """WIN-7"""
    app = launch(media.make_movie(media_dir / "a.mp4", 8))
    left, top, right, bottom = window_rect(app.main_window)
    width, height = app.resized_by_edge(edge, dx, dy)
    grown_width, grown_height = width - (right - left), height - (bottom - top)
    assert grown_width > 100 and grown_height > 50
    assert grown_width / grown_height == pytest.approx(media.ASPECT, rel=0.03)
