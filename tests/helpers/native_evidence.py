"""Read the synthetic per-device WebDAV exports used in native CI."""
from pathlib import Path
import struct
import zlib


def exported_hits(path: Path, spelling="weixin", candidate="微信") -> int:
    data = path.read_bytes()
    if data[:12] != b"MSWYSYN1\x02\0\0\0" or len(data) < 56:
        raise ValueError(f"invalid envelope in {path}")
    rows, _, covered = struct.unpack_from("<III", data, 36)
    if zlib.crc32(data[56:]) != struct.unpack_from("<I", data, 52)[0]:
        raise ValueError(f"invalid checksum in {path}")
    at = 56
    boundary = None
    for _ in range(covered):
        key_size, text_size, devices = struct.unpack_from("<HHH", data, at)
        at += 8
        key = data[at:at + key_size].decode()
        at += key_size
        word = data[at:at + text_size].decode()
        at += text_size
        if (key, word) == (spelling, candidate):
            boundary = dict(struct.unpack_from("<16sI", data, at + i * 20) for i in range(devices))
        at += devices * 20
    result = 0
    for _ in range(rows):
        klen, tlen, _, _, n = struct.unpack_from("<5H", data, at)
        at += 12
        key = data[at:at+klen].decode()
        at += klen
        word = data[at:at+tlen].decode()
        at += tlen
        contributors = [struct.unpack_from("<16sII", data, at + i * 24) for i in range(n)]
        at += n*24
        if (key, word) == (spelling, candidate):
            base = max(b for _, b, _ in contributors) if boundary is None else 0
            retired = boundary or {}
            result = base + sum(max(0, total - base - retired.get(device, 0))
                                for device, _, total in contributors)
    if at != len(data):
        raise ValueError(f"incomplete envelope in {path}")
    return result
