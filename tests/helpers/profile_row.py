"""One row's frequency, decoded from an MSWYUSR2 profile."""
import struct
import sys

data = open(sys.argv[1], "rb").read()
if data[:8] != b"MSWYUSR2":
    raise SystemExit(f"{sys.argv[1]} is not a profile")
rows = struct.unpack("<I", data[8:12])[0]
at = 20
for _ in range(rows):
    key_length, text_length = struct.unpack("<HH", data[at:at + 4])
    frequency = struct.unpack("<I", data[at + 4:at + 8])[0]
    at += 20
    key = data[at:at + key_length]
    text = data[at + key_length:at + key_length + text_length]
    at += key_length + text_length
    if key.decode() == sys.argv[2] and text.decode() == sys.argv[3]:
        print(frequency)
        break
else:
    print(0)
