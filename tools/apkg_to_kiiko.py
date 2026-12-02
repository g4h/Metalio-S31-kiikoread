#!/usr/bin/env python3
"""Convert an Anki .apkg deck into a single .kanki file with 16 kHz mono IMA-ADPCM audio."""
from __future__ import annotations

import argparse
import html
import io
import json
import os
import re
import sqlite3
import struct
import sys
import tempfile
import zipfile
from pathlib import Path

import av
import numpy as np

INDEX_TABLE = (-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8)
STEP_TABLE = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493,
    10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767,
)

KANKI_WORD_MAX = 128
KANKI_PHONETIC_MAX = 160
KANKI_MEANING_MAX = 4096
KANKI_EXAMPLE_MAX = 1024

STYLE_SCRIPT_RE = re.compile(r"<\s*(?:style|script)\b[^>]*>.*?<\s*/\s*(?:style|script)\s*>", re.IGNORECASE | re.DOTALL)
TAG_RE = re.compile(r"<[^>]+>")
BR_RE = re.compile(r"<\s*(?:br|/p|/div|/li|/dd|/dt|/tr)\b[^>]*>", re.IGNORECASE)
INLINE_SEP_RE = re.compile(r"</(?:span|a)>\s*(?=<span\b)", re.IGNORECASE)
SOUND_RE = re.compile(r"\[sound:([^\]]+)\]")
MULTI_NL_RE = re.compile(r"\n{3,}")
MULTI_SP_RE = re.compile(r"[ \t\r\f\v]+")


def clean_html(text: str) -> str:
    if not text:
        return ""
    text = STYLE_SCRIPT_RE.sub("", text)
    text = SOUND_RE.sub("", text)
    text = BR_RE.sub("\n", text)
    text = INLINE_SEP_RE.sub(" ", text)
    text = TAG_RE.sub("", text)
    text = html.unescape(text).replace("\xa0", " ")
    lines = [MULTI_SP_RE.sub(" ", ln).strip() for ln in text.splitlines()]
    out = "\n".join(ln for ln in lines if ln)
    return MULTI_NL_RE.sub("\n\n", out).strip()


def trunc_utf8(text: str, max_bytes: int) -> bytes:
    b = text.encode("utf-8", errors="ignore")
    if len(b) <= max_bytes:
        return b
    b = b[:max_bytes]
    while b and (b[-1] & 0xC0) == 0x80:
        b = b[:-1]
    if b and b[-1] >= 0xC0:
        b = b[:-1]
    return b


def encode_ima_adpcm(pcm: np.ndarray) -> bytes:
    if pcm.size == 0:
        return b""
    samples = pcm.astype(np.int32, copy=False)
    if samples.size & 1:
        samples = np.append(samples, samples[-1])
    pred = int(samples[0])
    index = 0
    out = bytearray(4 + (samples.size - 1 + 1) // 2)
    struct.pack_into("<hBB", out, 0, pred, index, 0)
    # Encode samples[1:] (pad to even count)
    body = samples[1:]
    if body.size & 1:
        body = np.append(body, body[-1])
    pos = 4
    n = body.size
    step_table = STEP_TABLE
    idx_table = INDEX_TABLE
    body_list = body.tolist()
    for i in range(0, n, 2):
        # nibble 0
        s0 = body_list[i]
        step = step_table[index]
        diff = s0 - pred
        nibble0 = 0
        if diff < 0:
            nibble0 = 8
            diff = -diff
        vpdiff = step >> 3
        if diff >= step:
            nibble0 |= 4
            diff -= step
            vpdiff += step
        step2 = step >> 1
        if diff >= step2:
            nibble0 |= 2
            diff -= step2
            vpdiff += step2
        step4 = step >> 2
        if diff >= step4:
            nibble0 |= 1
            vpdiff += step4
        pred += -vpdiff if (nibble0 & 8) else vpdiff
        if pred > 32767:
            pred = 32767
        elif pred < -32768:
            pred = -32768
        index += idx_table[nibble0]
        if index < 0:
            index = 0
        elif index > 88:
            index = 88

        # nibble 1
        s1 = body_list[i + 1]
        step = step_table[index]
        diff = s1 - pred
        nibble1 = 0
        if diff < 0:
            nibble1 = 8
            diff = -diff
        vpdiff = step >> 3
        if diff >= step:
            nibble1 |= 4
            diff -= step
            vpdiff += step
        step2 = step >> 1
        if diff >= step2:
            nibble1 |= 2
            diff -= step2
            vpdiff += step2
        step4 = step >> 2
        if diff >= step4:
            nibble1 |= 1
            vpdiff += step4
        pred += -vpdiff if (nibble1 & 8) else vpdiff
        if pred > 32767:
            pred = 32767
        elif pred < -32768:
            pred = -32768
        index += idx_table[nibble1]
        if index < 0:
            index = 0
        elif index > 88:
            index = 88

        out[pos] = nibble0 | (nibble1 << 4)
        pos += 1
    return bytes(out[:pos])


def decode_mp3_to_pcm16(audio_bytes: bytes) -> np.ndarray | None:
    if not audio_bytes:
        return None
    for fmt in ("mp3", None):
        try:
            resampler = av.AudioResampler(format="s16", layout="mono", rate=16000)
            chunks = []
            open_kwargs = {"format": fmt} if fmt else {}
            with av.open(io.BytesIO(audio_bytes), **open_kwargs) as container:
                stream = next((s for s in container.streams if s.type == "audio"), None)
                if stream is None:
                    continue
                for pkt in container.demux(stream):
                    try:
                        for frame in pkt.decode():
                            for rf in resampler.resample(frame):
                                chunks.append(rf.to_ndarray().reshape(-1))
                    except Exception:
                        continue
                try:
                    for rf in resampler.resample(None):
                        chunks.append(rf.to_ndarray().reshape(-1))
                except Exception:
                    pass
            if chunks:
                return np.concatenate(chunks)
        except Exception:
            continue
    return None


def pick_field_indices(field_names: list[str]) -> dict[str, object]:
    lower = [f.lower() for f in field_names]

    def find_one(keys: tuple[str, ...], default: int, exclude: tuple[str, ...] = ()) -> int:
        for k in keys:
            for idx, name in enumerate(lower):
                if k in name and not any(ex in name for ex in exclude):
                    return idx
        return default if 0 <= default < len(field_names) else -1

    word_i = find_one(("单词", "word", "front", "expression", "term", "question"), 0, ("vocabulary", "简明", "扩展"))
    phon_i = find_one(("音标", "phonetic", "ipa", "pron"), -1, ("发音", "audio", "sound"))
    ex_indices: list[int] = [
        idx for idx, name in enumerate(lower)
        if any(k in name for k in ("例句", "example", "sentence"))
    ]

    used = {word_i, *ex_indices}
    if phon_i >= 0:
        used.add(phon_i)
    primary_mean: list[int] = []
    star_indices: list[int] = []
    extra_mean: list[tuple[str, int]] = []

    for idx, name in enumerate(lower):
        if idx in used or any(k in name for k in ("发音", "audio", "sound")):
            continue
        if any(k in name for k in ("星级", "star")):
            star_indices.append(idx)
        elif any(k in name for k in ("中文释义", "释义", "meaning", "definition", "trans", "back", "answer")):
            primary_mean.append(idx)
        elif "中文" in name:
            primary_mean.append(idx)
        elif any(k in name for k in (
            "vocabulary", "简明", "扩展", "柯林斯", "collins",
            "牛津", "朗文", "英英", "详解", "解释", "note", "remark", "备注",
        )):
            extra_mean.append((field_names[idx], idx))

    if not primary_mean:
        for idx in range(len(field_names)):
            if idx not in used and not any(k in lower[idx] for k in ("发音", "audio", "sound")):
                primary_mean = [idx]
                break
    if not ex_indices and len(field_names) >= 5 and 3 not in used and 4 not in used and 3 not in primary_mean and 4 not in primary_mean:
        ex_indices = [3, 4]
    elif not ex_indices and len(field_names) >= 4 and 3 not in used and 3 not in primary_mean:
        ex_indices = [3]

    return {
        "word": word_i,
        "phonetic": phon_i,
        "primary_mean": primary_mean,
        "stars": star_indices,
        "extra_mean": extra_mean,
        "examples": ex_indices,
    }


def build_meaning_text(parts: list[str], spec: dict[str, object]) -> str:
    def get_clean(idx: int) -> str:
        return clean_html(parts[idx]) if 0 <= idx < len(parts) else ""

    head_lines = [get_clean(idx) for idx in spec["primary_mean"]]  # type: ignore[index]
    head_lines = [t for t in head_lines if t]

    stars = [get_clean(idx) for idx in spec["stars"]]  # type: ignore[index]
    stars = [s for s in stars if s and ("★" in s or not set(s) <= {"☆", " "})]
    if stars:
        head_lines.append(f"柯林斯 {' '.join(stars)}")

    ext_blocks: list[str] = []
    for label, idx in spec["extra_mean"]:  # type: ignore[index]
        txt = get_clean(idx)
        if not txt:
            continue
        ext_blocks.append(f"[{label}]\n{txt}")

    head = "\n".join(head_lines)
    if ext_blocks:
        ext = "\n\n".join(ext_blocks)
        return f"{head}\n\n{ext}" if head else ext
    return head


def build_example_text(parts: list[str], ex_indices: list[int]) -> str:
    texts = [clean_html(parts[idx]) for idx in ex_indices if 0 <= idx < len(parts)]
    texts = [t for t in texts if t]
    if len(texts) == 2:
        l0 = [ln for ln in texts[0].splitlines() if ln.strip()]
        l1 = [ln for ln in texts[1].splitlines() if ln.strip()]
        if l0 and len(l0) == len(l1):
            paired: list[str] = []
            for a, b in zip(l0, l1):
                paired.append(a)
                paired.append(b)
            return "\n".join(paired)
    return "\n".join(texts)


def convert_apkg(apkg_path: Path, out_path: Path, deck_title: str | None, limit: int | None) -> None:
    with zipfile.ZipFile(apkg_path, "r") as zf:
        names = set(zf.namelist())
        media_rev: dict[str, str] = {}
        if "media" in names:
            media_map = json.loads(zf.read("media").decode("utf-8"))
            media_rev = {fname: arc_key for arc_key, fname in media_map.items()}

        db_name = "collection.anki21" if "collection.anki21" in names else "collection.anki2"
        if db_name not in names:
            raise RuntimeError("No collection.anki2/anki21 found in .apkg")

        with tempfile.NamedTemporaryFile(delete=False, suffix=".db") as tf:
            tf.write(zf.read(db_name))
            db_path = Path(tf.name)

        try:
            con = sqlite3.connect(str(db_path))
            cur = con.cursor()
            cur.execute("SELECT models, decks FROM col")
            models_raw, decks_raw = cur.fetchone()
            models = json.loads(models_raw)
            decks = json.loads(decks_raw)
            if not deck_title:
                deck_names = [d.get("name", "") for d in decks.values() if d.get("name") and d.get("name") != "Default"]
                deck_title = deck_names[0] if deck_names else apkg_path.stem

            model_map = {
                int(mid): pick_field_indices([f["name"] for f in m.get("flds", [])])
                for mid, m in models.items()
            }

            query = "SELECT id, mid, flds FROM notes ORDER BY id"
            if limit and limit > 0:
                query += f" LIMIT {int(limit)}"
            rows = cur.execute(query).fetchall()
            con.close()
        finally:
            db_path.unlink(missing_ok=True)

        total = len(rows)
        text_blob = bytearray()
        audio_blob = bytearray()
        entries: list[tuple[int, int, int, int, int, int, int, int]] = []
        audio_cache: dict[str, tuple[int, int]] = {}
        audio_ok = 0
        audio_fail = 0

        for i, (note_id, mid, flds_str) in enumerate(rows):
            parts = flds_str.split("\x1f")
            spec = model_map.get(mid, {
                "word": 0, "phonetic": 1, "primary_mean": [2],
                "stars": [], "extra_mean": [], "examples": [3, 4],
            })

            def get_part(idx: int) -> str:
                return parts[idx] if 0 <= idx < len(parts) else ""

            word_b = trunc_utf8(clean_html(get_part(spec["word"])), KANKI_WORD_MAX)  # type: ignore[arg-type]
            if not word_b:
                continue
            phon_b = trunc_utf8(clean_html(get_part(spec["phonetic"])), KANKI_PHONETIC_MAX)  # type: ignore[arg-type]
            mean_b = trunc_utf8(build_meaning_text(parts, spec), KANKI_MEANING_MAX)
            ex_b = trunc_utf8(build_example_text(parts, spec["examples"]), KANKI_EXAMPLE_MAX)  # type: ignore[arg-type]

            sound_file = None
            for p in reversed(parts):
                m = SOUND_RE.search(p)
                if m:
                    sound_file = m.group(1).strip()
                    break

            a_off, a_len = 0, 0
            if sound_file and sound_file in media_rev:
                if sound_file in audio_cache:
                    a_off, a_len = audio_cache[sound_file]
                else:
                    arc_key = media_rev[sound_file]
                    if arc_key in names:
                        pcm = decode_mp3_to_pcm16(zf.read(arc_key))
                        if pcm is not None and pcm.size > 0:
                            adpcm = encode_ima_adpcm(pcm)
                            a_off = len(audio_blob)
                            a_len = len(adpcm)
                            audio_blob.extend(adpcm)
                            audio_cache[sound_file] = (a_off, a_len)
                            audio_ok += 1
                        else:
                            audio_fail += 1
                    else:
                        audio_fail += 1

            t_off = len(text_blob)
            text_blob.extend(word_b)
            text_blob.extend(phon_b)
            text_blob.extend(mean_b)
            text_blob.extend(ex_b)

            entries.append((
                t_off,
                len(word_b),
                len(phon_b),
                len(mean_b),
                len(ex_b),
                a_off,
                a_len,
                int(note_id) & 0xFFFFFFFF,
            ))

            if (i + 1) % 2000 == 0 or (i + 1) == total:
                print(
                    f"[{i + 1}/{total}] cards={len(entries)} audio_ok={audio_ok} audio_fail={audio_fail} "
                    f"text={len(text_blob)//1024}KB audio={len(audio_blob)//(1024*1024)}MB",
                    flush=True,
                )

    card_count = len(entries)
    index_offset = 64
    text_offset = index_offset + card_count * 24
    audio_offset = text_offset + len(text_blob)
    deck_name_bytes = trunc_utf8(deck_title or apkg_path.stem, 31)
    deck_name_padded = deck_name_bytes + b"\x00" * (32 - len(deck_name_bytes))

    header = struct.pack(
        "<8sIIIIII32s",
        b"KANKI01\x00",
        1,
        card_count,
        index_offset,
        text_offset,
        audio_offset,
        1,
        deck_name_padded,
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(header)
        for e in entries:
            f.write(struct.pack("<IHHHHIII", *e))
        f.write(text_blob)
        f.write(audio_blob)

    print(
        f"Done: {out_path} ({os.path.getsize(out_path)/(1024*1024):.2f} MB), "
        f"cards={card_count}, audio_clips={audio_ok}, failed={audio_fail}"
    )


def main() -> None:
    parser = argparse.ArgumentParser(description="Convert .apkg to .kanki for kiikoread")
    parser.add_argument("apkg", type=Path, help="Input .apkg file")
    parser.add_argument("output", type=Path, help="Output .kanki file")
    parser.add_argument("--name", default=None, help="Override deck title (<= 31 UTF-8 bytes)")
    parser.add_argument("--limit", type=int, default=None, help="Convert at most N notes")
    args = parser.parse_args()
    convert_apkg(args.apkg, args.output, args.name, args.limit)


if __name__ == "__main__":
    main()
