"""Mount on the existing authenticated /capture/ service."""
import asyncio
import time
import struct
import json
import os
from pathlib import Path
import re
import sys
from fastapi import HTTPException, Request, Response

ROOT = Path(os.environ.get("GLOVE_VOICE_ROOT", "/root/autodl-tmp/sunna_cv3"))
sys.path.append(str(ROOT / "speech312"))
models = {}
lock = asyncio.Lock()


def translate(text):
    import ctranslate2
    import sentencepiece
    direction = "zh_en" if re.search("[一-鿿]", text) else "en_zh"
    if direction not in models:
        folder = ROOT / ("translate-" + direction + "-1_9")
        models[direction] = (
            sentencepiece.SentencePieceProcessor(model_file=str(folder / "sentencepiece.model")),
            ctranslate2.Translator(str(folder / "model"), device="cpu", compute_type="int8", intra_threads=4),
        )
    sp, engine = models[direction]
    tokens = engine.translate_batch([sp.encode(text, out_type=str)], beam_size=4)[0].hypotheses[0]
    return "".join(tokens).replace("▁", " ").strip()


async def synth(text, metrics):
    from websockets.asyncio.client import connect
    import numpy as np
    from scipy.signal import resample_poly
    headers = {"Authorization": "Bearer " + (ROOT / "wss.key").read_text().strip()}
    async with connect("ws://127.0.0.1:17864/tts", additional_headers=headers, proxy=None) as ws:
        start=time.monotonic()
        await ws.send(json.dumps({"text": text}, ensure_ascii=False))
        pcm = bytearray()
        while True:
            msg = await ws.recv()
            if isinstance(msg, str):
                if json.loads(msg).get("event") != "end":
                    raise HTTPException(502)
                break
            if not pcm: metrics["first_ms"]=round((time.monotonic()-start)*1000)
            pcm.extend(msg)
            if len(pcm) > 1440000:
                raise HTTPException(413)
    metrics["cloud_ms"]=round((time.monotonic()-start)*1000)
    if not pcm:
        raise HTTPException(502)
    samples = resample_poly(np.frombuffer(pcm, "<i2").astype(float), 2, 3)
    return np.clip(samples * .45, -20000, 20000).astype("<i2").tobytes()


def install(app):
    @app.post("/capture/speech")
    async def speech(request: Request):
        if not os.environ.get("GLOVE_DEVICE_TOKEN"):
            raise HTTPException(403)
        raw = await request.body()
        if not 2 <= len(raw) <= 1024 or raw[:1] not in (b"S", b"T", b"s", b"t", b"l"):
            raise HTTPException(400)
        try:
            text = raw[1:].decode().strip()
        except UnicodeError:
            raise HTTPException(400)
        async with asyncio.timeout(35), lock:
            metrics={}
            if raw[:1] in (b"T",b"t",b"l"):
                begin=time.monotonic()
                text = await asyncio.to_thread(translate, text)
                metrics["translate_ms"]=round((time.monotonic()-begin)*1000)
            if not 1 <= len(text) <= 160 or "<" in text or not any(c.isalnum() for c in text):
                raise HTTPException(422)
            local = raw[:1]==b"l" and bool(re.search("[一-鿿]",text))
            data = b"" if local else await synth(text, metrics)
            if raw[:1].islower():
                meta=json.dumps(dict(text=text,local=local,**metrics),ensure_ascii=False).encode()
                data=struct.pack("<H",len(meta))+meta+data
            return Response(data, media_type="application/octet-stream", headers={"Cache-Control":"no-store"})
