# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate an MPEG-TS with synthetic Profile A captions using Python 3 and FFmpeg."""
import argparse
import binascii
from pathlib import Path
import subprocess


def caption(text, ticks=0):
    # Relative TIME units are tenths of a second, at most 63 per control.
    body = bytearray(text)
    while ticks:
        step = min(ticks, 63)
        body.extend((0x9D, 0x20, 0x40 + step))
        ticks -= step
    if len(body) > len(text):
        body.append(0x0C)
    unit = bytes.fromhex("1f20") + len(body).to_bytes(3, "big") + body
    data = b"\x3f" + len(unit).to_bytes(3, "big") + unit
    group = bytes.fromhex("840000") + len(data).to_bytes(2, "big") + data
    return bytes.fromhex("80fff0") + group + binascii.crc_hqx(group, 0).to_bytes(2, "big")


def packet(pts, data, counter):
    stamp = (0x2100010001 | ((pts >> 30) << 33) |
             (((pts >> 15) & 0x7FFF) << 17) | ((pts & 0x7FFF) << 1))
    pes = bytes.fromhex("000001bd") + (len(data) + 8).to_bytes(2, "big")
    pes += bytes.fromhex("808005") + stamp.to_bytes(5, "big") + data
    padding = 184 - len(pes)
    return bytes((0x47, 0x41, 0x30, 0x30 | (counter & 15), padding - 1, 0)) + b"\xff" * (padding - 2) + pes


def add_stream(ts):
    # FFmpeg's single-program PMT. No ISO 639 descriptor, only the management group has jpn.
    end = 8 + (int.from_bytes(ts[6:8], "big") & 0xFFF)
    entry = bytes.fromhex("06e130f008520130fd0300083d")
    section = bytearray(ts[5:end - 4] + entry)
    section[2] += len(entry)
    crc = 0xFFFFFFFF
    for value in section:
        crc ^= value << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04C11DB7 if crc >> 31 else 0)) & 0xFFFFFFFF
    return (ts[:5] + section + crc.to_bytes(4, "big")).ljust(188, b"\xff")


def generate(output, deep):
    management = bytes.fromhex("80fff0800000000a3f011a6a706e80000000e46a")
    note = caption(b"ABCD")
    events = [(s * 90000, management) for s in range(3, 2040, 5)]
    events += [
        (107 * 90000, caption(b"EF", 25)),
        (123 * 90000 + 80633, caption(b"ABCDEFGH")),
        (133 * 90000 + 4959, management),
        (133 * 90000 + 15467, caption(b"IJKL")),
        (280 * 90000, note),
        (1526 * 90000 + 35732, caption(b"ABCD", 1363)),
        (1700 * 90000 + 10854, note),
        (1980 * 90000, note),
    ]
    events.sort(reverse=True)
    video = subprocess.check_output([
        "ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=64x64:r=25:d=2040",
        "-c:v", "mpeg2video", "-bf", "0", "-g", "10", "-muxdelay", "0", "-muxpreload", "0",
        "-f", "mpegts", "pipe:1"])
    # Optional high-bitrate interval exercises the 320 MiB search window.
    padding = (bytes.fromhex("471fff10") + b"\xff" * 184) * 440
    frame = counter = 0
    with output.open("xb") as stream:
        for offset in range(0, len(video), 188):
            ts = video[offset:offset + 188]
            pid = ((ts[1] & 31) << 8) | ts[2]
            if pid == 0x1000:
                ts = add_stream(ts)
            elif pid == 0x100 and ts[1] & 64:
                # Video starts at PTS 3600. Store captions one second before presentation.
                while events and events[-1][0] <= frame * 3600 + 90000:
                    pts, data = events.pop()
                    stream.write(packet(pts + 3600, data, counter))
                    counter += 1
                if deep and 1510 * 25 <= frame < 1670 * 25:
                    stream.write(padding)
                frame += 1
            stream.write(ts)
    assert not events and frame == 51000


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--deep", action="store_true", help="add about 316 MiB of TS padding")
    args = parser.parse_args()
    generate(args.output, args.deep)
