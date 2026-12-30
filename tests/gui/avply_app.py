# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""avply.exe の外部操作

起動、キー入力、マウス操作、画面の撮影、UI Automation による状態の読み取りを提供する。
"""

import ctypes
import os
import re
import subprocess
import threading
import time
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from ctypes import wintypes
from dataclasses import dataclass
from pathlib import Path

import comtypes.client
from PIL import Image

comtypes.client.GetModule("UIAutomationCore.dll")
from comtypes.gen import UIAutomationClient as uiac  # noqa: E402

user32 = ctypes.WinDLL("user32", use_last_error=True)
gdi32 = ctypes.WinDLL("gdi32")
kernel32 = ctypes.WinDLL("kernel32")

STANDARD_DPI = 96
PER_MONITOR_AWARE_V2 = ctypes.c_void_p(-4)
user32.SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2)

user32.GetDC.restype = wintypes.HDC
user32.ReleaseDC.argtypes = [wintypes.HWND, wintypes.HDC]
user32.PrintWindow.argtypes = [wintypes.HWND, wintypes.HDC, wintypes.UINT]
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.SendMessageTimeoutW.argtypes = [
    wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
    wintypes.UINT, wintypes.UINT, ctypes.c_void_p,
]
user32.SendMessageTimeoutW.restype = ctypes.c_ssize_t
user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.SetWindowPos.argtypes = [
    wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.UINT,
]
user32.ScreenToClient.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
user32.ChildWindowFromPointEx.argtypes = [wintypes.HWND, wintypes.POINT, wintypes.UINT]
user32.ChildWindowFromPointEx.restype = wintypes.HWND
user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.GetDlgItem.argtypes = [wintypes.HWND, ctypes.c_int]
user32.GetDlgItem.restype = wintypes.HWND
user32.ShowWindowAsync.argtypes = [wintypes.HWND, ctypes.c_int]
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
gdi32.CreateCompatibleDC.argtypes = [wintypes.HDC]
gdi32.CreateCompatibleDC.restype = wintypes.HDC
gdi32.CreateCompatibleBitmap.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int]
gdi32.CreateCompatibleBitmap.restype = wintypes.HBITMAP
gdi32.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
gdi32.SelectObject.restype = wintypes.HGDIOBJ
gdi32.DeleteObject.argtypes = [wintypes.HGDIOBJ]
gdi32.DeleteDC.argtypes = [wintypes.HDC]
gdi32.GetDIBits.argtypes = [
    wintypes.HDC, wintypes.HBITMAP, wintypes.UINT, wintypes.UINT,
    ctypes.c_void_p, ctypes.c_void_p, wintypes.UINT,
]

WM_NULL = 0x0000
WM_SETTEXT = 0x000C
WM_CLOSE = 0x0010
WM_SIZING = 0x0214
WM_KEYDOWN = 0x0100
WM_KEYUP = 0x0101
WM_SYSKEYDOWN = 0x0104
WM_SYSKEYUP = 0x0105
WM_COMMAND = 0x0111
WM_MOUSEMOVE = 0x0200
WM_LBUTTONDOWN = 0x0201
WM_LBUTTONUP = 0x0202
WM_RBUTTONDOWN = 0x0204
WM_RBUTTONUP = 0x0205
WM_MOUSEWHEEL = 0x020A
MK_LBUTTON = 0x0001
MK_RBUTTON = 0x0002
WHEEL_DELTA = 120
FILE_NAME_BOX = 0x047C
IDOK = 1
CWP_SKIPINVISIBLE = 0x0001
QT_CLICK_DELAY = 0.2
PW_RENDERFULLCONTENT = 2
SWP_NOSIZE = 0x0001
SWP_NOMOVE = 0x0002
SWP_NOZORDER = 0x0004
SWP_NOACTIVATE = 0x0010

SW_MAXIMIZE = 3
SW_MINIMIZE = 6
SW_RESTORE = 9

VIRTUAL_KEYS = {
    "space": 0x20, "left": 0x25, "up": 0x26, "right": 0x27, "down": 0x28,
    "c": 0x43, "g": 0x47, "r": 0x52, "s": 0x53, "?": 0xBF, "[": 0xDB, "]": 0xDD, "esc": 0x1B,
}
EXTENDED_KEYS = {"left", "up", "right", "down"}
MODIFIERS = {"shift": (0x10, 0xA0), "ctrl": (0x11, 0xA2), "alt": (0x12, 0xA4)}

SLIDER_MAX = 10000
RUN_LIMIT_SECONDS = 180


class BitmapInfoHeader(ctypes.Structure):
    """GetDIBits へ渡す BITMAPINFOHEADER"""

    _fields_ = [
        ("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
        ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
        ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD),
        ("biClrImportant", wintypes.DWORD),
    ]


@dataclass(frozen=True)
class Status:
    """ステータスバーの表示内容"""

    info: str
    output: str
    clock: str
    speed: float
    volume: int
    clarity: str
    subtitle: str


@dataclass(frozen=True)
class Window:
    """avply が表示している最上位ウィンドウ"""

    handle: int
    title: str
    width: int
    height: int


def running_avply_ids() -> list[int]:
    """起動中の avply.exe のプロセス ID の一覧"""
    listing = subprocess.run(
        ["tasklist", "/FI", "IMAGENAME eq avply.exe", "/FO", "CSV", "/NH"],
        capture_output=True, check=True,
    ).stdout.decode("cp932", "replace")
    return [int(pid) for pid in re.findall(r'"avply\.exe","(\d+)"', listing)]


def wait_until(condition: Callable[[], object], timeout: float, description: str) -> object:
    """条件が真になるまでの待機

    真になった値を返す。timeout 秒を過ぎたら description を添えて AssertionError を送出する。
    """
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = condition()
        if value:
            return value
        time.sleep(0.05)
    raise AssertionError(f"{timeout} 秒以内に成立しない：{description}")


class AvplyApp:
    """起動した avply.exe 1 つの操作窓口

    exe を media 付きで起動し、メインウィンドウが現れるまで待つ。
    variables は、起動するプロセスにだけ足す環境変数を表す。
    """

    def __init__(self, exe: Path, media: Path | None, work_dir: Path, variables: dict[str, str] | None = None):
        self.exe = exe
        self.closed = False
        self.work_dir = work_dir
        self._automation = comtypes.client.CreateObject(
            uiac.CUIAutomation, interface=uiac.IUIAutomation
        )
        environment = os.environ | {
            "TEMP": str(work_dir), "TMP": str(work_dir), "AVPLY_STARTUP_TRACE": "1",
        } | (variables or {})
        arguments = [str(exe)] + ([str(media)] if media else [])
        self.process = subprocess.Popen(arguments, cwd=work_dir, env=environment)
        self._watchdog = threading.Timer(RUN_LIMIT_SECONDS, self._kill_overdue)
        self._watchdog.daemon = True
        self._watchdog.start()
        try:
            self.main_window = wait_until(self._find_main_window, 15, "メインウィンドウの表示").handle
        except BaseException:
            self.kill()
            raise

    def windows(self) -> list[Window]:
        """表示中の最上位ウィンドウの一覧"""
        found: list[Window] = []

        @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        def collect(handle, _):
            owner = wintypes.DWORD()
            user32.GetWindowThreadProcessId(handle, ctypes.byref(owner))
            if owner.value == self.process.pid and user32.IsWindowVisible(handle):
                title = ctypes.create_unicode_buffer(256)
                user32.GetWindowTextW(handle, title, 256)
                left, top, right, bottom = window_rect(handle)
                if right > left and bottom > top:
                    found.append(Window(handle, title.value, right - left, bottom - top))
            return True

        user32.EnumWindows(collect, 0)
        return found

    def _find_main_window(self) -> Window | None:
        """題名が avply で始まるウィンドウの検索"""
        if self.process.poll() is not None:
            raise AssertionError(f"avply.exe が起動直後に終了した（終了コード {self.process.returncode}）")
        return next((w for w in self.windows() if w.title.startswith("avply")), None)

    def title(self) -> str:
        """メインウィンドウの題名"""
        return next((w.title for w in self.windows() if w.handle == self.main_window), "")

    def wait_loaded(self, name: str, timeout: float = 20) -> None:
        """name のファイルを読み込んで再生が始まるまでの待機

        待つ間にダイアログが開いたら、その題名を添えて AssertionError を送出する。
        """
        def loaded() -> bool:
            assert not self.dialogs(), f"ダイアログが開いた：{self.dialogs()}"
            return name in self.title() and self.position_ratio() > 0

        wait_until(loaded, timeout, f"{name} の再生開始")

    def elements(self, class_name: str, root: int | None = None) -> list:
        """指定したクラス名を持つ部品の一覧（左から順）"""
        condition = self._automation.CreatePropertyCondition(
            uiac.UIA_ClassNamePropertyId, class_name
        )
        element = self._automation.ElementFromHandle(root or self.main_window)
        matched = element.FindAll(uiac.TreeScope_Descendants, condition)
        items = [matched.GetElement(i) for i in range(matched.Length)]
        return sorted(items, key=lambda item: item.CurrentBoundingRectangle.left)

    def status(self) -> Status:
        """ステータスバーの読み取り"""
        texts = [label.CurrentName.strip() for label in self.elements("QLabel")]
        info, output, clock, speed, volume, clarity, subtitle = texts
        return Status(
            info=info,
            output=output,
            clock=clock,
            speed=float(re.search(r"x([\d.]+)", speed).group(1)),
            volume=int(re.search(r"(\d+)%", volume).group(1)),
            clarity=clarity.removeprefix("Clarity:"),
            subtitle=subtitle.removeprefix("Subtitle:"),
        )

    def clock_width(self) -> int:
        """ステータスバーの再生位置の欄の幅"""
        rect = self.elements("QLabel")[2].CurrentBoundingRectangle
        return rect.right - rect.left

    def logical_height(self) -> float:
        """表示倍率 100% に換算したメインウィンドウの高さ"""
        _, top, _, bottom = window_rect(self.main_window)
        return (bottom - top) * STANDARD_DPI / user32.GetDpiForWindow(self.main_window)

    def scale(self) -> float:
        """表示倍率（100% を 1 とする）"""
        return user32.GetDpiForWindow(self.main_window) / STANDARD_DPI

    def client_size(self) -> tuple[float, float]:
        """表示倍率 100% に換算した、枠を除くウィンドウの幅と高さ"""
        rect = wintypes.RECT()
        user32.GetClientRect(self.main_window, ctypes.byref(rect))
        return rect.right / self.scale(), rect.bottom / self.scale()

    def move_to(self, x: int, y: int) -> None:
        """メインウィンドウの左上の移動"""
        user32.SetWindowPos(self.main_window, None, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)
        time.sleep(0.3)

    def show(self, command: int) -> None:
        """メインウィンドウの最大化、最小化、元に戻す操作（SW_MAXIMIZE、SW_MINIMIZE、SW_RESTORE）"""
        user32.ShowWindowAsync(self.main_window, command)
        time.sleep(0.5)

    def resized_by_edge(self, edge: int, dx: int, dy: int) -> tuple[int, int]:
        """端を dx、dy だけドラッグしている間に、avply が決める幅と高さ"""
        left, top, right, bottom = window_rect(self.main_window)
        rect = wintypes.RECT(left, top, right + dx, bottom + dy)
        user32.SendMessageW(self.main_window, WM_SIZING, edge, ctypes.addressof(rect))
        return rect.right - rect.left, rect.bottom - rect.top

    def double_width(self) -> None:
        """メインウィンドウの幅を 2 倍に広げる操作"""
        left, top, right, bottom = window_rect(self.main_window)
        user32.SetWindowPos(
            self.main_window, None, 0, 0, (right - left) * 2, bottom - top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE,
        )
        time.sleep(0.5)

    def position_ratio(self) -> float:
        """全長に対する再生位置の割合（0.0〜1.0）"""
        slider = self.elements("RangeSlider")[0]
        pattern = slider.GetCurrentPattern(uiac.UIA_RangeValuePatternId)
        value = pattern.QueryInterface(uiac.IUIAutomationRangeValuePattern).CurrentValue
        return value / SLIDER_MAX

    def is_playing(self) -> bool:
        """0.4 秒の間に再生位置が動いたか"""
        before = self.position_ratio()
        time.sleep(0.4)
        return self.position_ratio() != before

    def press(self, key: str, *modifiers: str, hold: float = 0.05, repeats: int = 0) -> None:
        """キーを 1 回押して離す操作

        hold は押した後と離した後に置く待ち時間（秒）、repeats は押し続けによる自動の繰り返しの回数。
        """
        virtual_key = VIRTUAL_KEYS[key]
        scan = user32.MapVirtualKeyW(virtual_key, 0) << 16
        flags = scan | (0x01000000 if key in EXTENDED_KEYS else 0)
        with_alt = "alt" in modifiers
        down, up = (WM_SYSKEYDOWN, WM_SYSKEYUP) if with_alt else (WM_KEYDOWN, WM_KEYUP)
        flags |= 0x20000000 if with_alt else 0
        with self._holding(modifiers):
            user32.PostMessageW(self.main_window, down, virtual_key, flags | 1)
            for _ in range(repeats):
                user32.PostMessageW(self.main_window, down, virtual_key, flags | 0x40000001)
            time.sleep(hold)
            user32.PostMessageW(self.main_window, up, virtual_key, ctypes.c_int32(flags | 0xC0000001).value)
            if modifiers:
                self._wait_responsive()
            time.sleep(hold)

    @contextmanager
    def _holding(self, modifiers: tuple[str, ...]) -> Iterator[None]:
        """修飾キーを押したままにする区間"""
        codes = [code for name in modifiers for code in MODIFIERS[name]]
        me = kernel32.GetCurrentThreadId()
        thread = user32.GetWindowThreadProcessId(self.main_window, None)
        user32.AttachThreadInput(me, thread, True)
        set_key_state(codes)
        try:
            yield
        finally:
            set_key_state([])
            user32.AttachThreadInput(me, thread, False)

    def wheel(self, class_name: str, forward: bool, *modifiers: str) -> None:
        """指定したクラス名の部品の中央でホイールを 1 目盛り回す操作"""
        x, y = self._center(class_name)
        amount = WHEEL_DELTA if forward else -WHEEL_DELTA
        with self._holding(modifiers):
            user32.PostMessageW(
                self._window_at(x, y), WM_MOUSEWHEEL, (amount & 0xFFFF) << 16, (y & 0xFFFF) << 16 | (x & 0xFFFF)
            )
            self._wait_responsive()
            time.sleep(0.05)

    def click_video(self) -> None:
        """映像の中央を左クリックする操作"""
        x, y = self._center("VideoView")
        target = self._window_at(x, y)
        point = self._client_point(x, y, target)
        for message, buttons in [(WM_MOUSEMOVE, 0), (WM_LBUTTONDOWN, MK_LBUTTON), (WM_LBUTTONUP, 0)]:
            user32.PostMessageW(target, message, buttons, point)

    def _center(self, class_name: str) -> tuple[int, int]:
        """部品の中央の画面座標"""
        rect = self.elements(class_name)[0].CurrentBoundingRectangle
        return (rect.left + rect.right) // 2, (rect.top + rect.bottom) // 2

    def _window_at(self, x: int, y: int) -> int:
        """画面座標にある最も内側の子ウィンドウ"""
        window = self.main_window
        while True:
            point = wintypes.POINT(x, y)
            user32.ScreenToClient(window, ctypes.byref(point))
            child = user32.ChildWindowFromPointEx(window, point, CWP_SKIPINVISIBLE)
            if not child or child == window:
                return window
            window = child

    def _wait_responsive(self) -> None:
        """メインウィンドウがメッセージの処理を再開するまでの待機"""
        done = user32.SendMessageTimeoutW(self.main_window, WM_NULL, 0, 0, 0, 5000, None)
        assert done, "メインウィンドウが 5 秒間応答しない"

    def click_button(self, index_or_name: int | str) -> None:
        """メインウィンドウのボタンを押す操作

        番号は左からの順で、0 が再生、1 が停止を指す。
        Qt は押下を約 0.1 秒後に反映するため、反映されるまで待ってから戻る。
        """
        buttons = self.elements("QPushButton")
        if isinstance(index_or_name, str):
            button = next(b for b in buttons if b.CurrentName == index_or_name)
        else:
            button = buttons[index_or_name]
        invoke(button)
        time.sleep(QT_CLICK_DELAY)

    def button_enabled(self, name: str) -> bool:
        """メインウィンドウのボタンを押せるか"""
        return bool(next(b for b in self.elements("QPushButton") if b.CurrentName == name).CurrentIsEnabled)

    def drag_slider(self, ratios: list[float], release: bool = True) -> None:
        """シークバーを ratios の順にたどるドラッグ（0 が左端、1 が右端で、範囲の外も指せる）

        release が偽なら、ボタンを押したまま終える。
        """
        rect = self.elements("RangeSlider")[0].CurrentBoundingRectangle
        y = (rect.top + rect.bottom) // 2 - 4
        points = [
            self._client_point(int(rect.left + (rect.right - rect.left - 1) * ratio), y)
            for ratio in ratios
        ]
        self._post_mouse(WM_MOUSEMOVE, 0, points[0])
        self._post_mouse(WM_LBUTTONDOWN, MK_LBUTTON, points[0])
        for point in points[1:]:
            time.sleep(0.03)
            self._post_mouse(WM_MOUSEMOVE, MK_LBUTTON, point)
        if release:
            self._post_mouse(WM_LBUTTONUP, 0, points[-1])

    def choose_menu(self, name: str) -> None:
        """右クリックメニューの項目の選択

        UI Automation の実行は、選んだ先でダイアログが開くと閉じるまで戻らないため、クリックで選ぶ。
        """
        with self._opened_menu() as (popup, find):
            rect = find(name).CurrentBoundingRectangle
            self._click(popup, rect)
            time.sleep(QT_CLICK_DELAY)

    def toggle_setting(self, name: str) -> None:
        """右クリックメニューの「設定」にある項目を切り替える操作"""
        with self._opened_menu() as (popup, find):
            self._click(popup, find("設定").CurrentBoundingRectangle)
            submenu = wait_until(
                lambda: next((w for w in self.windows()
                              if w.handle not in (self.main_window, popup) and w.title), None),
                3, "設定のメニューの表示",
            )
            self._click(submenu.handle, self._find_item(submenu.handle, name).CurrentBoundingRectangle)
            time.sleep(QT_CLICK_DELAY)

    def _click(self, window: int, rect) -> None:
        """ウィンドウ内にある部品の中央を左クリックする操作"""
        point = self._client_point((rect.left + rect.right) // 2, (rect.top + rect.bottom) // 2, window)
        for message, buttons in [(WM_MOUSEMOVE, 0), (WM_LBUTTONDOWN, MK_LBUTTON), (WM_LBUTTONUP, 0)]:
            user32.PostMessageW(window, message, buttons, point)

    def _find_item(self, menu: int, name: str):
        """開いているメニューの中の項目"""
        condition = self._automation.CreatePropertyCondition(uiac.UIA_NamePropertyId, name)
        item = self._automation.ElementFromHandle(menu).FindFirst(uiac.TreeScope_Descendants, condition)
        assert item, f"メニューに {name} がない"
        return item

    def menu_item_enabled(self, name: str) -> bool:
        """右クリックメニューの項目を選べるか"""
        with self._opened_menu() as (_, find):
            return bool(find(name).CurrentIsEnabled)

    @contextmanager
    def _opened_menu(self) -> Iterator[tuple[int, Callable]]:
        """右クリックメニューを開いた区間（ウィンドウのハンドルと、項目を名前で探す関数を渡す）"""
        rect = self.elements("QStatusBar")[0].CurrentBoundingRectangle
        point = self._client_point(rect.left + 4, rect.top + 4)
        self._post_mouse(WM_MOUSEMOVE, 0, point)
        self._post_mouse(WM_RBUTTONDOWN, MK_RBUTTON, point)
        self._post_mouse(WM_RBUTTONUP, 0, point)
        popup = wait_until(
            lambda: next((w for w in self.windows() if w.handle != self.main_window and w.title), None),
            3, "右クリックメニューの表示",
        )
        yield popup.handle, lambda name: self._find_item(popup.handle, name)
        user32.PostMessageW(popup.handle, WM_CLOSE, 0, 0)
        wait_until(lambda: popup.handle not in [w.handle for w in self.windows()], 3, "メニューの終了")

    def _client_point(self, x: int, y: int, window: int | None = None) -> int:
        """画面座標からメッセージ用のクライアント座標への変換"""
        point = wintypes.POINT(x, y)
        user32.ScreenToClient(window or self.main_window, ctypes.byref(point))
        return (point.y & 0xFFFF) << 16 | (point.x & 0xFFFF)

    def _post_mouse(self, message: int, buttons: int, position: int) -> None:
        """マウスメッセージの送信"""
        user32.PostMessageW(self.main_window, message, buttons, position)

    def capture(self) -> Image.Image:
        """メインウィンドウの画像"""
        return capture_window(self.main_window)

    def capture_video(self, aspect: float) -> Image.Image:
        """映像の表示部分の画像

        aspect は映像の幅を高さで割った値で、余白を除くために使う。
        """
        left, top, _, _ = window_rect(self.main_window)
        area = self.elements("VideoView")[0].CurrentBoundingRectangle
        width, height = area.right - area.left, area.bottom - area.top
        shown_width = min(width, height * aspect)
        shown_height = shown_width / aspect
        x = area.left - left + (width - shown_width) / 2
        y = area.top - top + (height - shown_height) / 2
        box = tuple(round(v) for v in (x, y, x + shown_width, y + shown_height))
        return self.capture().crop(box)

    def capture_slider(self) -> Image.Image:
        """シークバーの画像"""
        left, top, _, _ = window_rect(self.main_window)
        rect = self.elements("RangeSlider")[0].CurrentBoundingRectangle
        return self.capture().crop((rect.left - left, rect.top - top, rect.right - left, rect.bottom - top))

    def dialogs(self) -> list[str]:
        """メインウィンドウ以外に開いているウィンドウの題名"""
        return [w.title for w in self.windows() if w.handle != self.main_window and w.title]

    def wait_dialog(self, title: str, timeout: float = 10) -> int:
        """題名が title のダイアログが開くまでの待機（ウィンドウのハンドルを返す）"""
        return wait_until(
            lambda: next((w for w in self.windows() if w.title == title and w.handle != self.main_window), None),
            timeout, f"{title} のダイアログの表示",
        ).handle

    def answer_dialog(self, title: str, button: str) -> None:
        """ダイアログのボタンを名前の一部で選んで押す操作"""
        dialog = self.wait_dialog(title)
        names = {b.CurrentName: b for b in self.elements("QPushButton", dialog)}
        chosen = next((b for name, b in names.items() if button in name), None)
        assert chosen, f"{title} に {button} のボタンがない：{list(names)}"
        invoke(chosen)
        wait_until(lambda: dialog not in [w.handle for w in self.windows()], 3, f"{title} の終了")

    def enter_file_name(self, title: str, path: Path) -> None:
        """Windows のファイルを選ぶダイアログで path を選ぶ操作"""
        dialog = self.wait_dialog(title)
        name_box = wait_until(lambda: user32.GetDlgItem(dialog, FILE_NAME_BOX), 5, "ファイル名の欄の表示")
        text = ctypes.create_unicode_buffer(str(path))
        user32.SendMessageW(name_box, WM_SETTEXT, 0, ctypes.addressof(text))
        user32.PostMessageW(dialog, WM_COMMAND, IDOK, 0)
        wait_until(lambda: not self.dialogs(), 5, f"{title} の終了")

    def dismiss_errors(self, title: str, reason: str, timeout: float = 10) -> None:
        """題名が title で文面に reason を含むダイアログを、続けて開くものも含めて閉じる操作"""
        dialog = self.wait_dialog(title, timeout)
        message = "".join(label.CurrentName for label in self.elements("QLabel", dialog))
        assert reason in message, f"{title} の文面に {reason} がない：{message}"
        quiet_since = time.monotonic()
        while time.monotonic() - quiet_since < 1.5:
            if titles := self.dialogs():
                assert set(titles) == {title}, f"別のダイアログが開いた：{titles}"
                for window in self.windows():
                    if window.title == title and window.handle != self.main_window:
                        user32.PostMessageW(window.handle, WM_CLOSE, 0, 0)
                quiet_since = time.monotonic()
            time.sleep(0.05)

    def close_dialogs(self) -> None:
        """メインウィンドウ以外のウィンドウを閉じる操作"""
        for window in self.windows():
            if window.handle != self.main_window:
                user32.PostMessageW(window.handle, WM_CLOSE, 0, 0)
        wait_until(lambda: not self.dialogs(), 3, "ダイアログの終了")

    def close(self) -> None:
        """ウィンドウを閉じて終了を待つ操作

        ダイアログが残っているか、10 秒以内に終わらないか、終了コードが 0 でなければ AssertionError を送出する。
        10 秒以内に終わらないときは強制終了する。
        """
        dialogs = self.dialogs()
        assert not dialogs, f"閉じていないダイアログがある：{dialogs}"
        self.closed = True
        if self.process.poll() is None:
            user32.PostMessageW(self.main_window, WM_CLOSE, 0, 0)
        try:
            exit_code = self.process.wait(10)
        except subprocess.TimeoutExpired:
            self.kill()
            raise AssertionError("閉じる操作から 10 秒以内に avply.exe が終了しない") from None
        assert exit_code == 0, f"終了コードが 0 でない：{exit_code}"

    def kill(self) -> None:
        """このテストが起動したプロセスの強制終了"""
        self._watchdog.cancel()
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(10)

    def _kill_overdue(self) -> None:
        """制限時間を過ぎた avply.exe の強制終了"""
        if self.process.poll() is None:
            print(f"avply.exe が {RUN_LIMIT_SECONDS} 秒以内に終わらないため強制終了した")
            self.process.kill()


def invoke(element) -> None:
    """部品の実行（ボタンやメニュー項目の押下）"""
    pattern = element.GetCurrentPattern(uiac.UIA_InvokePatternId)
    pattern.QueryInterface(uiac.IUIAutomationInvokePattern).Invoke()


def set_key_state(pressed: list[int]) -> None:
    """接続中の入力キューを、pressed のキーだけを押した状態にする操作

    ユーザーが実際に押しているキーは引き継がない。
    """
    state = (ctypes.c_ubyte * 256)()
    for code in pressed:
        state[code] = 0x80
    user32.SetKeyboardState(state)


def window_rect(handle: int) -> tuple[int, int, int, int]:
    """ウィンドウの画面座標"""
    rect = wintypes.RECT()
    user32.GetWindowRect(handle, ctypes.byref(rect))
    return rect.left, rect.top, rect.right, rect.bottom


def capture_window(handle: int) -> Image.Image:
    """ほかのウィンドウに隠れていても撮れるウィンドウの撮影"""
    left, top, right, bottom = window_rect(handle)
    width, height = right - left, bottom - top
    screen = user32.GetDC(None)
    memory = gdi32.CreateCompatibleDC(screen)
    bitmap = gdi32.CreateCompatibleBitmap(screen, width, height)
    previous = gdi32.SelectObject(memory, bitmap)
    pixels = ctypes.create_string_buffer(width * height * 4)
    header = BitmapInfoHeader(
        biSize=ctypes.sizeof(BitmapInfoHeader), biWidth=width, biHeight=-height,
        biPlanes=1, biBitCount=32,
    )
    try:
        assert user32.PrintWindow(handle, memory, PW_RENDERFULLCONTENT), "PrintWindow が失敗した"
        gdi32.GetDIBits(memory, bitmap, 0, height, pixels, ctypes.byref(header), 0)
    finally:
        gdi32.SelectObject(memory, previous)
        gdi32.DeleteObject(bitmap)
        gdi32.DeleteDC(memory)
        user32.ReleaseDC(None, screen)
    return Image.frombuffer("RGBX", (width, height), pixels, "raw", "BGRX", 0, 1).convert("RGB")
