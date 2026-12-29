#!/usr/bin/env python3
"""Generate wake-word audio candidates and STT-validate them.

Matrix: qwen3-tts-flash (Aliyun, multiple voices) x edge-tts (multiple
Mandarin voices, optional rate) x text variants. Every clip is written
as 24 kHz and 16 kHz mono s16 WAV, peak-normalized to -1 dBFS (no
clipping), then transcribed with qwen3-omni-flash to record what the
STT actually hears. Clips whose STT transcript does not contain
"小特" are kept but flagged "excluded" in the manifest.

Usage:
    set -a; . /tmp/sidecar-tts/llm.env; set +a
    python3 tools/wake_audio.py --out /tmp/wakeclips

Requires OPENAI_BASE_URL and OPENAI_API_KEY in the environment (the
aliyun gateway key; never logged). edge-tts and ffmpeg must be on PATH.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import io
import json
import logging
import os
import shutil
import subprocess
import tempfile
import wave
from pathlib import Path

import httpx
import numpy as np

_LOG = logging.getLogger("wake_audio")

TTS_URL = (
    "https://llm-nk6xzkdrne6kb5l2.cn-beijing.maas.aliyuncs.com"
    "/api/v1/services/aigc/multimodal-generation/generation"
)
# -1 dBFS peak target: loud enough for a desk toy to pick up from a
# few feet, with enough headroom that no sample is clipped.
TARGET_PEAK = 29200
STT_MODEL = "qwen3-omni-flash"

QWEN_VOICES = ["Cherry", "Serena", "Ethan", "Chelsie", "Dylan", "Jada", "Sunny"]
EDGE_VOICES = [
    "zh-CN-XiaoxiaoNeural",
    "zh-CN-XiaoyiNeural",
    "zh-CN-YunxiaNeural",
    "zh-CN-YunxiNeural",
    "zh-CN-YunjianNeural",
    "zh-CN-liaoning-XiaobeiNeural",
]
TEXTS = ["小特小特", "小特，小特。", "小特小特。小特小特。"]
# Rate variants only for the primary edge voice/text pair.
EDGE_RATES = ["-20%", "-10%", "+10%", "+20%"]
PRIMARY_EDGE_VOICE = "zh-CN-XiaoxiaoNeural"


def _normalize_peak(pcm: bytes, target: int = TARGET_PEAK) -> bytes:
    """Scale PCM so its peak sits at `target` (never amplify below 0 dBFS)."""
    if not pcm:
        return pcm
    samples = np.frombuffer(pcm, dtype=np.int16).astype(np.int32)
    peak = int(np.max(np.abs(samples)))
    if peak == 0:
        return pcm
    if peak <= target:
        # Quiet source: scale up to target but cap so gain doesn't blow
        # the noise floor absurdly (cap gain at 16x).
        gain = min(target / peak, 16.0)
    else:
        gain = target / peak
    scaled = np.round(samples * gain)
    return np.clip(scaled, -32768, 32767).astype(np.int16).tobytes()


def _pcm_to_wav(pcm: bytes, rate: int) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)
    return buf.getvalue()


def _read_wav(path: Path) -> tuple[bytes, int]:
    with wave.open(str(path), "rb") as w:
        assert w.getnchannels() == 1 and w.getsampwidth() == 2
        return w.readframes(w.getnframes()), w.getframerate()


def _resample_wav(wav_bytes: bytes, rate: int) -> bytes:
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "in.wav"
        dst = Path(tmp) / "out.wav"
        src.write_bytes(wav_bytes)
        subprocess.run(
            ["ffmpeg", "-y", "-v", "error", "-i", str(src),
             "-ac", "1", "-ar", str(rate), "-sample_fmt", "s16", str(dst)],
            check=True, capture_output=True,
        )
        return dst.read_bytes()


def _rms(pcm: bytes) -> int:
    if not pcm:
        return 0
    a = np.frombuffer(pcm, dtype=np.int16).astype(np.float64)
    return int(np.sqrt(np.mean(a * a)))


async def qwen_tts(client: httpx.AsyncClient, text: str, voice: str,
                   api_key: str) -> tuple[bytes, float]:
    """Synthesize via qwen3-tts-flash; returns (wav_24k_bytes, duration_s)."""
    resp = await client.post(
        TTS_URL,
        headers={"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"},
        json={"model": "qwen3-tts-flash",
              "input": {"text": text, "voice": voice, "language_type": "Chinese"}},
    )
    resp.raise_for_status()
    payload = resp.json()
    audio = (payload.get("output") or {}).get("audio") or {}
    url = audio.get("url")
    if not url:
        raise RuntimeError(f"qwen TTS no audio url: {payload}")
    dl = await client.get(url)
    dl.raise_for_status()
    wav_bytes = dl.content
    pcm, rate = _parse_wav(wav_bytes)
    return wav_bytes, len(pcm) / (2 * rate)


def _parse_wav(wav_bytes: bytes) -> tuple[bytes, int]:
    with wave.open(io.BytesIO(wav_bytes), "rb") as w:
        return w.readframes(w.getnframes()), w.getframerate()


async def edge_tts(text: str, voice: str, rate: str | None) -> tuple[bytes, float]:
    """Synthesize via edge-tts CLI -> ffmpeg; returns (wav_bytes, duration_s)."""
    edge = shutil.which("edge-tts")
    ffmpeg = shutil.which("ffmpeg")
    if edge is None or ffmpeg is None:
        raise RuntimeError("edge-tts and/or ffmpeg not on PATH")
    with tempfile.TemporaryDirectory() as tmp:
        mp3 = Path(tmp) / "edge.mp3"
        wav = Path(tmp) / "edge.wav"
        argv = [edge, "--no-progress", f"--voice={voice}", f"--text={text}",
                f"--write-media={mp3}"]
        if rate:
            argv.append(f"--rate={rate}")
        subprocess.run(argv, check=True, capture_output=True, timeout=60)
        subprocess.run(
            [ffmpeg, "-y", "-v", "error", "-i", str(mp3), "-f", "wav", str(wav)],
            check=True, capture_output=True, timeout=60,
        )
        wav_bytes = wav.read_bytes()
    pcm, rate_hz = _parse_wav(wav_bytes)
    return wav_bytes, len(pcm) / (2 * rate_hz)


async def stt_transcribe(client: httpx.AsyncClient, wav_bytes: bytes,
                         api_key: str, base_url: str) -> str:
    """Transcribe a WAV via qwen3-omni-flash; returns recognized text."""
    b64 = base64.b64encode(wav_bytes).decode()
    body = {
        "model": STT_MODEL,
        "messages": [{
            "role": "user",
            "content": [
                {"type": "input_audio",
                 "input_audio": {"data": f"data:audio/wav;base64,{b64}"}},
                {"type": "text", "text": "转写音频内容"},
            ],
        }],
    }
    resp = await client.post(
        f"{base_url.rstrip('/')}/chat/completions",
        headers={"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"},
        json=body,
    )
    resp.raise_for_status()
    payload = resp.json()
    choices = payload.get("choices") or []
    if not choices:
        raise RuntimeError(f"STT no choices: {payload}")
    content = (choices[0].get("message") or {}).get("content")
    return str(content or "").strip()


async def _gen_one(client: httpx.AsyncClient, out_dir: Path, clip_id: str,
                   engine: str, voice: str, text: str, rate: str | None,
                   api_key: str, base_url: str,
                   manifest: list[dict]) -> None:
    entry: dict = {
        "id": clip_id, "engine": engine, "voice": voice, "text": text,
        "rate": rate, "excluded": False,
    }
    try:
        if engine == "qwen3-tts-flash":
            wav24, dur = await qwen_tts(client, text, voice, api_key)
        else:
            wav24, dur = await edge_tts(text, voice, rate)
        # Normalize on the PCM, write both rates.
        pcm24, rate24 = _parse_wav(wav24)
        pcm24 = _normalize_peak(pcm24)
        wav24 = _pcm_to_wav(pcm24, rate24)
        wav16 = _resample_wav(wav24, 16000)
        pcm16, rate16 = _parse_wav(wav16)
        pcm16 = _normalize_peak(pcm16)
        wav16 = _pcm_to_wav(pcm16, 16000)
        (out_dir / f"{clip_id}.wav").write_bytes(wav24)
        (out_dir / f"{clip_id}_16k.wav").write_bytes(wav16)

        entry.update({
            "wav24": str(out_dir / f"{clip_id}.wav"),
            "wav16": str(out_dir / f"{clip_id}_16k.wav"),
            "duration_s": round(dur, 3),
            "rms24": _rms(pcm24),
            "rms16": _rms(pcm16),
        })

        # STT validate using the 16 kHz clip. A hard STT failure keeps
        # the audio but records the error (can't confirm recognizability).
        try:
            transcript = await stt_transcribe(client, wav16, api_key, base_url)
            entry["stt"] = transcript
            entry["excluded"] = "小特" not in transcript
            _LOG.info("clip %s: engine=%s voice=%s dur=%.2fs stt=%r passed=%s",
                      clip_id, engine, voice, dur, transcript, not entry["excluded"])
        except Exception as exc:  # noqa: BLE001
            entry["stt_error"] = str(exc)[:300]
            entry["excluded"] = True
            _LOG.warning("clip %s: STT failed: %s", clip_id, exc)
    except Exception as exc:  # noqa: BLE001 - record, keep going
        entry.update({"error": str(exc)[:300], "excluded": True})
        _LOG.warning("clip %s failed: %s", clip_id, exc)
    manifest.append(entry)


async def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=Path("/tmp/wakeclips"))
    ap.add_argument("--qwen-only", action="store_true",
                    help="skip edge-tts matrix (offline-safe subset)")
    args = ap.parse_args()

    logging.basicConfig(level=logging.INFO,
                        format="%(asctime)s %(levelname)s %(name)s %(message)s")

    api_key = os.environ.get("OPENAI_API_KEY", "")
    base_url = os.environ.get("OPENAI_BASE_URL", "")
    if not api_key or not base_url:
        raise SystemExit("OPENAI_API_KEY and OPENAI_BASE_URL required "
                         "(set -a; . /tmp/sidecar-tts/llm.env; set +a)")

    out = args.out
    out.mkdir(parents=True, exist_ok=True)

    manifest: list[dict] = []
    timeout = httpx.Timeout(120.0, connect=30.0)
    async with httpx.AsyncClient(timeout=timeout) as client:
        for voice in QWEN_VOICES:
            for ti, text in enumerate(TEXTS):
                cid = f"qwen_{voice}_{ti + 1}"
                await _gen_one(client, out, cid, "qwen3-tts-flash", voice,
                               text, None, api_key, base_url, manifest)

        if not args.qwen_only:
            for voice in EDGE_VOICES:
                for ti, text in enumerate(TEXTS[:2]):
                    cid = f"edge_{voice}_{ti + 1}"
                    await _gen_one(client, out, cid, "edge-tts", voice,
                                   text, None, api_key, base_url, manifest)
            for ri, rate in enumerate(EDGE_RATES):
                cid = f"edge_{PRIMARY_EDGE_VOICE}_rate{ri + 1}"
                await _gen_one(client, out, cid, "edge-tts", PRIMARY_EDGE_VOICE,
                               TEXTS[0], rate, api_key, base_url, manifest)

    (out / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
    _LOG.info("wrote %d clips -> %s/manifest.json", len(manifest), out)


if __name__ == "__main__":
    asyncio.run(main())
