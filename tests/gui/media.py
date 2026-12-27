# vim: set ft=python ff=unix fenc=utf-8 ts=4 sw=4 sts=4 et :
"""テスト用メディアの合成と、画面に映ったフレーム番号の読み取り

映像の最上段にフレーム番号の各ビットを白黒の帯で描き、
撮影した画面からその帯を読んで、表示中のフレームを 1 コマ単位で特定する。
"""

import json
import subprocess
import wave
from pathlib import Path

import comtypes.client
import numpy as np
from PIL import Image

WIDTH = 640
HEIGHT = 360
ASPECT = WIDTH / HEIGHT
FRAME_RATE = 30
FRAME_BITS = 10
BAND_HEIGHT = 40
BIT_WIDTH = WIDTH // FRAME_BITS

TONE_HZ = 440
SECOND_TONE_HZ = 880
TONE_AMPLITUDE = 0.02

JAPANESE_LANGUAGE_ID = "411"
SAPI_CREATE_FOR_WRITE = 3


def ffmpeg(*arguments: str | Path) -> None:
    """ffmpeg の実行

    失敗したら標準エラー出力を添えて AssertionError を送出する。
    """
    command = ["ffmpeg", "-v", "error", "-nostdin", "-y", *map(str, arguments)]
    result = subprocess.run(command, capture_output=True)
    assert result.returncode == 0, result.stderr.decode("utf-8", "replace")


def probe(path: Path) -> dict:
    """ffprobe が返すコンテナとストリームの情報"""
    output = subprocess.run(
        ["ffprobe", "-v", "error", "-show_format", "-show_streams", "-of", "json", str(path)],
        capture_output=True, check=True,
    ).stdout
    return json.loads(output)


def duration_of(path: Path) -> float:
    """コンテナの尺（秒）"""
    return float(probe(path)["format"]["duration"])


def codecs_of(path: Path, kind: str) -> list[str]:
    """指定した種別（video、audio、subtitle）のコーデック名の一覧"""
    return [s["codec_name"] for s in probe(path)["streams"] if s["codec_type"] == kind]


def start_times_of(path: Path) -> list[float]:
    """各ストリームの開始時刻（秒）の一覧（ffprobe が時刻を返さないストリームは無限大）"""
    return [float(s.get("start_time", "inf")) for s in probe(path)["streams"]]


def decoded_seconds(path: Path) -> float:
    """先頭の音声トラックを復号した長さ（秒）

    ffmpeg は 1 サンプルも復号できないファイルでも正常終了するため、復号した結果の長さを測る。
    """
    decoded = path.with_name("decoded.wav")
    ffmpeg("-i", path, "-map", "0:a:0", decoded)
    with wave.open(str(decoded)) as audio:
        return audio.getnframes() / audio.getframerate()


def first_frame(path: Path) -> int:
    """映像の先頭フレームに描かれたフレーム番号"""
    image_path = path.with_name("first.png")
    ffmpeg("-i", path, "-map", "0:v:0", "-frames:v", "1", "-update", "1", image_path)
    with Image.open(image_path) as image:
        return frame_number(image)


def video_input(seconds: float, rate: str = str(FRAME_RATE)) -> list[str]:
    """フレーム番号の帯が入った映像の入力指定"""
    band = f"drawbox=x=0:y=0:w={WIDTH}:h={BAND_HEIGHT}:c=black:t=fill"
    bits = ",".join(
        f"drawbox=x={bit * BIT_WIDTH}:y=0:w={BIT_WIDTH}:h={BAND_HEIGHT}:c=white:t=fill"
        f":enable='mod(floor(n/{2 ** bit}),2)'"
        for bit in range(FRAME_BITS)
    )
    source = f"testsrc2=s={WIDTH}x{HEIGHT}:r={rate}:d={seconds},{band},{bits},format=yuv420p"
    return ["-f", "lavfi", "-i", source]


def tone_input(seconds: float, frequency: int = TONE_HZ, layout: str = "stereo") -> list[str]:
    """小音量の正弦波の入力指定"""
    wave = f"{TONE_AMPLITUDE}*sin(2*PI*{frequency}*t)"
    expression = f"{wave}|{wave}" if layout == "stereo" else wave
    source = f"aevalsrc={expression}:c={layout}:s=48000:d={seconds}"
    return ["-f", "lavfi", "-i", source]


H264 = ["-c:v", "libx264", "-preset", "veryfast", "-g", str(FRAME_RATE), "-bf", "0"]


def make_movie(path: Path, seconds: float, audio_seconds: float | None = None) -> Path:
    """H.264 と AAC の動画の作成"""
    ffmpeg(*video_input(seconds), *tone_input(audio_seconds or seconds), *H264, "-c:a", "aac", path)
    return path


def make_wide_movie(path: Path, seconds: float, width: int, height: int) -> Path:
    """幅と高さを指定した動画の作成"""
    ffmpeg("-f", "lavfi", "-i", f"testsrc2=s={width}x{height}:r={FRAME_RATE}:d={seconds}",
           *tone_input(seconds), *H264, "-pix_fmt", "yuv420p", "-c:a", "aac", path)
    return path


def make_silent_movie(path: Path, seconds: float, rate: str) -> Path:
    """音声トラックのない動画の作成"""
    ffmpeg(*video_input(seconds, rate), *H264, path)
    return path


def make_two_track_movie(path: Path, seconds: float) -> Path:
    """2 本目の音声だけに default フラグが付いた動画の作成"""
    ffmpeg(
        *video_input(seconds), *tone_input(seconds, TONE_HZ, "mono"),
        *tone_input(seconds, SECOND_TONE_HZ),
        "-map", "0:v", "-map", "1:a", "-map", "2:a", *H264, "-c:a:0", "aac", "-c:a:1", "flac",
        "-disposition:a:0", "0", "-disposition:a:1", "default", path,
    )
    return path


def make_subtitled_movie(path: Path, seconds: float, codec: str = "srt", container: str = "matroska") -> Path:
    """全編にわたる 1 本の長い字幕が付いた動画の作成"""
    script = path.with_suffix(".srt")
    script.write_text(f"1\n00:00:00,000 --> 00:00:{int(seconds):02d},000\ntest\n", encoding="utf-8")
    ffmpeg(
        *video_input(seconds), *tone_input(seconds), "-i", script,
        "-map", "0", "-map", "1", "-map", "2", *H264, "-c:a", "aac", "-c:s", codec, "-f", container, path,
    )
    return path


def make_webm(path: Path, seconds: float, video_encoder: str, keyframe_seconds: int) -> Path:
    """拡張子によらず中身が WebM（音声は Opus）であるファイルの作成"""
    ffmpeg(
        *video_input(seconds), *tone_input(seconds), "-c:v", video_encoder, "-deadline", "realtime",
        "-cpu-used", "8", "-g", str(keyframe_seconds * FRAME_RATE), "-c:a", "libopus", "-f", "webm", path,
    )
    return path


def make_telephone_movie(path: Path, seconds: float, audio_encoder: str, container: str = "mov") -> Path:
    """8kHz モノラルの音声が入った動画の作成

    mp4 の muxer は G.711 を書けないため、既定では拡張子によらず mov として書く。
    """
    ffmpeg(
        *video_input(seconds), *tone_input(seconds, layout="mono"), *H264,
        "-c:a", audio_encoder, "-ar", "8000", "-f", container, path,
    )
    return path


def make_tone(path: Path, seconds: float, *encoder: str) -> Path:
    """正弦波だけの音声ファイルの作成"""
    ffmpeg(*tone_input(seconds), *encoder, path)
    return path


def make_long_opus(path: Path, seconds: int) -> Path:
    """変換に時間がかかる、長い .opus の作成"""
    part = make_tone(path.with_name("part.opus"), 10, "-c:a", "libopus", "-b:a", "16k")
    ffmpeg("-stream_loop", str(seconds // 10 - 1), "-i", part, "-c", "copy", path)
    part.unlink()
    return path


def make_two_track_opus(path: Path, seconds: float) -> Path:
    """音声 2 本の .opus の作成"""
    ffmpeg(
        *tone_input(seconds), *tone_input(seconds, SECOND_TONE_HZ),
        "-map", "0", "-map", "1", "-c:a", "libopus", path,
    )
    return path


def has_japanese_voice() -> bool:
    """日本語の音声合成を使えるか"""
    return find_japanese_voice() is not None


def find_japanese_voice():
    """日本語の合成音声"""
    voices = comtypes.client.CreateObject("SAPI.SpVoice").GetVoices(f"Language={JAPANESE_LANGUAGE_ID}")
    return voices.Item(0) if voices.Count else None


def speak(path: Path, text: str) -> Path:
    """文章を読み上げた WAV の作成"""
    stream = comtypes.client.CreateObject("SAPI.SpFileStream")
    stream.Open(str(path), SAPI_CREATE_FOR_WRITE)
    voice = comtypes.client.CreateObject("SAPI.SpVoice")
    voice.Voice = find_japanese_voice()
    voice.AudioOutputStream = stream
    voice.Speak(text)
    stream.Close()
    return path


def make_speech(path: Path, repeats: int, volume: float, layout: str) -> Path:
    """文章を繰り返し読み上げる WAV の作成（layout は ffmpeg の pan の指定）"""
    speech = speak(path.with_name("speech.wav"), "明日の天気は、晴れのち曇りでしょう。東の風が、やや強く吹くでしょう。")
    ffmpeg("-stream_loop", str(repeats), "-i", speech,
           "-af", f"aresample=48000,volume={volume},pan={layout}", path)
    return path


def make_noise(path: Path, seconds: float) -> Path:
    """小音量の雑音（ホワイトノイズ）の作成"""
    source = f"anoisesrc=a={TONE_AMPLITUDE}:c=white:r=48000:d={seconds}:seed=1"
    ffmpeg("-f", "lavfi", "-i", source, "-ac", "2", path)
    return path


def make_two_speech_movie(path: Path, seconds: float, first: str, default: str) -> Path:
    """2 本の音声で別の文章を読み上げ、2 本目だけに default フラグが付いた動画の作成"""
    first_wav = speak(path.with_name("first.wav"), first)
    default_wav = speak(path.with_name("default.wav"), default)
    ffmpeg(
        *video_input(seconds), "-i", first_wav, "-i", default_wav,
        "-map", "0:v", "-map", "1:a", "-map", "2:a", *H264, "-c:a", "aac", "-af", "volume=0.1,apad",
        "-t", str(seconds), "-disposition:a:0", "0", "-disposition:a:1", "default", path,
    )
    return path


def frame_number(video: Image.Image) -> int:
    """映像の画像に描かれたフレーム番号"""
    gray = video.convert("L")
    width, height = gray.size
    y = round(height * BAND_HEIGHT / HEIGHT / 2)
    number = 0
    for bit in range(FRAME_BITS):
        x = round(width * (bit + 0.5) / FRAME_BITS)
        number |= (gray.getpixel((x, y)) > 128) << bit
    return number


def is_black(video: Image.Image) -> bool:
    """映像の画像がほぼ真っ黒か"""
    return video.convert("L").getextrema()[1] < 40


def has_center_line(slider: Image.Image) -> bool:
    """シークバーの画像で、波形の代わりの線だけが中央にあるか"""
    gray = np.asarray(slider.convert("L")).astype(int)
    rows = np.median(gray[:, gray.shape[1] // 4:gray.shape[1] * 3 // 4], axis=1)
    bright = np.flatnonzero(rows > np.median(rows) + 30)
    return 1 <= len(bright) <= 2 and abs(bright[0] - len(rows) // 2) <= 3


def red_width(slider: Image.Image) -> int:
    """シークバーの画像で、赤い区間の表示が占める幅"""
    pixels = np.asarray(slider.convert("RGB")).astype(int)
    red = (pixels[..., 0] > 150) & (pixels[..., 1:].max(axis=-1) < 110)
    return int(red.sum(axis=1).max())
