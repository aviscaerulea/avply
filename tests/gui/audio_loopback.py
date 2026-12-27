# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""特定プロセスの出力音声の録音と、波形の乱れの検出

録音には WASAPI の process loopback（Windows 10 2004 以降）を使う。
ほかのアプリの音は混ざらず、PC のスピーカーをミュートしていても録れる。
"""

import ctypes
import threading
from ctypes import POINTER, byref, c_int64, c_long, c_uint32, c_uint64, c_ushort, c_void_p, wintypes

import comtypes
import numpy as np
from comtypes import COMMETHOD, GUID, HRESULT, COMObject, IUnknown

SAMPLE_RATE = 48000
CHANNELS = 2
FRAME_BYTES = CHANNELS * 4

WAVE_FORMAT_IEEE_FLOAT = 3
VT_BLOB = 65
ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
STREAMFLAGS_LOOPBACK = 0x00020000
STREAMFLAGS_EVENTCALLBACK = 0x00040000
BUFFERFLAGS_SILENT = 2
BUFFER_DURATION_100NS = 2_000_000


class IAgileObject(IUnknown):
    """スレッドを選ばずに呼べることを示す目印"""

    _iid_ = GUID("{94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90}")
    _methods_ = []


class IActivateAudioInterfaceAsyncOperation(IUnknown):
    """非同期の有効化の結果"""

    _iid_ = GUID("{72A22D78-CDE4-431D-B8CC-843A71199B6D}")
    _methods_ = [
        COMMETHOD([], HRESULT, "GetActivateResult",
                  (["out"], POINTER(c_long)), (["out"], POINTER(POINTER(IUnknown)))),
    ]


class IActivateAudioInterfaceCompletionHandler(IUnknown):
    """有効化の完了通知の受け口"""

    _iid_ = GUID("{41D949AB-9862-444A-80F6-C261334DA5EB}")
    _methods_ = [
        COMMETHOD([], HRESULT, "ActivateCompleted",
                  (["in"], POINTER(IActivateAudioInterfaceAsyncOperation), "operation")),
    ]


class IAudioClient(IUnknown):
    """音声ストリームの設定と開始、停止"""

    _iid_ = GUID("{1CB9AD4C-DBFA-4C32-B178-C2F568A703B2}")
    _methods_ = [
        COMMETHOD([], HRESULT, "Initialize",
                  (["in"], c_uint32), (["in"], c_uint32), (["in"], c_int64),
                  (["in"], c_int64), (["in"], c_void_p), (["in"], c_void_p)),
        COMMETHOD([], HRESULT, "GetBufferSize", (["out"], POINTER(c_uint32))),
        COMMETHOD([], HRESULT, "GetStreamLatency", (["out"], POINTER(c_int64))),
        COMMETHOD([], HRESULT, "GetCurrentPadding", (["out"], POINTER(c_uint32))),
        COMMETHOD([], HRESULT, "IsFormatSupported",
                  (["in"], c_uint32), (["in"], c_void_p), (["in"], c_void_p)),
        COMMETHOD([], HRESULT, "GetMixFormat", (["in"], c_void_p)),
        COMMETHOD([], HRESULT, "GetDevicePeriod", (["in"], c_void_p), (["in"], c_void_p)),
        COMMETHOD([], HRESULT, "Start"),
        COMMETHOD([], HRESULT, "Stop"),
        COMMETHOD([], HRESULT, "Reset"),
        COMMETHOD([], HRESULT, "SetEventHandle", (["in"], wintypes.HANDLE)),
        COMMETHOD([], HRESULT, "GetService", (["in"], POINTER(GUID)), (["out"], POINTER(c_void_p))),
    ]


class IAudioCaptureClient(IUnknown):
    """録音データの取り出し口"""

    _iid_ = GUID("{C8ADBD64-E71E-48A0-A4DE-185C395CD317}")
    _methods_ = [
        COMMETHOD([], HRESULT, "GetBuffer",
                  (["out"], POINTER(c_void_p)), (["out"], POINTER(c_uint32)),
                  (["out"], POINTER(c_uint32)), (["out"], POINTER(c_uint64)),
                  (["out"], POINTER(c_uint64))),
        COMMETHOD([], HRESULT, "ReleaseBuffer", (["in"], c_uint32)),
        COMMETHOD([], HRESULT, "GetNextPacketSize", (["out"], POINTER(c_uint32))),
    ]


class ActivationParams(ctypes.Structure):
    """録音対象のプロセスの指定"""

    _fields_ = [("type", c_uint32), ("process_id", c_uint32), ("mode", c_uint32)]


class BlobPropVariant(ctypes.Structure):
    """バイト列を持つ PROPVARIANT"""

    _fields_ = [
        ("vt", c_ushort), ("reserved", c_ushort * 3), ("size", c_uint32), ("data", c_void_p),
    ]


class WaveFormat(ctypes.Structure):
    """録音の形式（WAVEFORMATEX）"""

    _pack_ = 1
    _fields_ = [
        ("tag", c_ushort), ("channels", c_ushort), ("rate", c_uint32), ("byte_rate", c_uint32),
        ("block", c_ushort), ("bits", c_ushort), ("extra", c_ushort),
    ]


class CompletionHandler(COMObject):
    """有効化の完了を知らせるイベント"""

    _com_interfaces_ = [IActivateAudioInterfaceCompletionHandler, IAgileObject]

    def __init__(self):
        super().__init__()
        self.completed = threading.Event()

    def ActivateCompleted(self, this, operation):
        self.completed.set()
        return 0


class LoopbackRecorder:
    """プロセス 1 つの出力音声の録音

    with 文の間だけ録音し、終わった後に samples へ左チャンネルの波形（48kHz、float32）を置く。
    """

    def __init__(self, process_id: int):
        self._process_id = process_id
        self._stop = threading.Event()
        self._started = threading.Event()
        self._error: BaseException | None = None
        self._thread = threading.Thread(target=self._run)
        self.samples = np.empty(0, np.float32)

    def __enter__(self) -> "LoopbackRecorder":
        self._thread.start()
        self._started.wait(10)
        self._raise_error()
        return self

    def __exit__(self, *_) -> None:
        self._stop.set()
        self._thread.join(10)
        self._raise_error()

    def _raise_error(self) -> None:
        """録音スレッドの例外の再送出"""
        if self._error:
            raise self._error

    def _run(self) -> None:
        """録音スレッドの本体"""
        comtypes.CoInitializeEx(comtypes.COINIT_MULTITHREADED)
        try:
            self._record()
        except BaseException as error:
            self._error = error
        finally:
            self._started.set()
            comtypes.CoUninitialize()

    def _record(self) -> None:
        """停止の指示までの録音"""
        client = activate_loopback(self._process_id)
        wave = WaveFormat(
            WAVE_FORMAT_IEEE_FLOAT, CHANNELS, SAMPLE_RATE, SAMPLE_RATE * FRAME_BYTES, FRAME_BYTES, 32, 0
        )
        client.Initialize(
            0, STREAMFLAGS_LOOPBACK | STREAMFLAGS_EVENTCALLBACK,
            BUFFER_DURATION_100NS, 0, ctypes.addressof(wave), None,
        )
        kernel32 = ctypes.WinDLL("kernel32")
        kernel32.CreateEventW.restype = wintypes.HANDLE
        ready = wintypes.HANDLE(kernel32.CreateEventW(None, False, False, None))
        client.SetEventHandle(ready)
        capture = ctypes.cast(
            client.GetService(byref(IAudioCaptureClient._iid_)), POINTER(IAudioCaptureClient)
        )
        blocks: list[np.ndarray] = []
        client.Start()
        self._started.set()
        while not self._stop.is_set():
            kernel32.WaitForSingleObject(ready, 100)
            while capture.GetNextPacketSize():
                data, frames, flags, _, _ = capture.GetBuffer()
                if flags & BUFFERFLAGS_SILENT:
                    blocks.append(np.zeros(frames, np.float32))
                else:
                    raw = ctypes.string_at(data, frames * FRAME_BYTES)
                    blocks.append(np.frombuffer(raw, np.float32)[::CHANNELS].copy())
                capture.ReleaseBuffer(frames)
        client.Stop()
        kernel32.CloseHandle(ready)
        if blocks:
            self.samples = np.concatenate(blocks)


def activate_loopback(process_id: int) -> IAudioClient:
    """プロセスの出力音声を読む IAudioClient の取得"""
    params = ActivationParams(ACTIVATION_TYPE_PROCESS_LOOPBACK, process_id, 0)
    variant = BlobPropVariant(
        VT_BLOB, (0, 0, 0), ctypes.sizeof(params), ctypes.addressof(params)
    )
    handler = CompletionHandler()
    operation = POINTER(IActivateAudioInterfaceAsyncOperation)()
    activate = ctypes.WinDLL("Mmdevapi").ActivateAudioInterfaceAsync
    activate.restype = HRESULT
    activate(
        ctypes.c_wchar_p("VAD\\Process_Loopback"), byref(IAudioClient._iid_), byref(variant),
        handler.QueryInterface(IActivateAudioInterfaceCompletionHandler), byref(operation),
    )
    assert handler.completed.wait(10), "録音の準備が 10 秒以内に終わらない"
    result, unknown = operation.GetActivateResult()
    if result < 0:
        raise ctypes.WinError(result)
    return unknown.QueryInterface(IAudioClient)


def click_levels(samples: np.ndarray, frequency: float, amplitude: float) -> np.ndarray:
    """正弦波からの外れ具合

    直前の 2 サンプルから次のサンプルを予測し、実際の値との差を振幅で割って返す。
    途切れない正弦波では 0 に近く、波形の段差では段差の大きさに近い値になる。
    """
    factor = 2 * np.cos(2 * np.pi * frequency / SAMPLE_RATE)
    x = samples.astype(np.float64)
    return np.abs(x[2:] - factor * x[1:-1] + x[:-2]) / amplitude


def longest_silence_ms(samples: np.ndarray) -> float:
    """音が始まってから終わるまでの間にある、最も長い無音の長さ（ミリ秒）"""
    sounding = np.flatnonzero(np.abs(samples) > 1e-7)
    if sounding.size < 2:
        return float("inf")
    return float((np.diff(sounding).max() - 1) / SAMPLE_RATE * 1000)


def silence_count(samples: np.ndarray, at_least_ms: float) -> int:
    """音と音の間にある、指定した長さ以上の無音の数"""
    sounding = np.flatnonzero(np.abs(samples) > 1e-7)
    return int(np.count_nonzero(np.diff(sounding) > at_least_ms / 1000 * SAMPLE_RATE))


def onset_offsets(samples: np.ndarray, amplitude: float) -> list[float]:
    """0.1 秒を超える無音が明けるたびの、最初の 20ms の平均値の大きさ（振幅との比）"""
    sounding = np.flatnonzero(np.abs(samples) > 1e-7)
    starts = sounding[1:][np.diff(sounding) > SAMPLE_RATE // 10]
    return [abs(float(samples[s:s + SAMPLE_RATE // 50].mean())) / amplitude for s in starts]


def dominant_frequency(samples: np.ndarray) -> float:
    """最も強い周波数（Hz）"""
    spectrum = np.abs(np.fft.rfft(samples * np.hanning(samples.size)))
    return float(np.argmax(spectrum) * SAMPLE_RATE / samples.size)
