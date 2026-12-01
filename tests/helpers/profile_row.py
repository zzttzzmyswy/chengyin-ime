"""One row's frequency, decoded from an MSWYUSR2 profile."""
from pathlib import Path
import struct
import sys

def frequency(path, spelling, candidate):
    data = Path(path).read_bytes()
    if data[:8] != b"MSWYUSR2":
        raise ValueError(f"{path} is not a profile")
    rows = struct.unpack("<I", data[8:12])[0]
    at = 20
    for _ in range(rows):
        key_length, text_length = struct.unpack("<HH", data[at:at + 4])
        frequency = struct.unpack("<I", data[at + 4:at + 8])[0]
        at += 20
        key = data[at:at + key_length]
        text = data[at + key_length:at + key_length + text_length]
        at += key_length + text_length
        if key.decode() == spelling and text.decode() == candidate:
            return frequency
    return 0


if __name__ == "__main__":
    print(frequency(*sys.argv[1:]))
