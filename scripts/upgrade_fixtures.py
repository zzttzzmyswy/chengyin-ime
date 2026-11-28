# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic private data used by installer and dictionary upgrade checks."""
import struct
import zlib


PRIVATE_TSV = "lan'jing'ben\t蓝鲸本\t10000\n".encode()


def legacy_learning_profile() -> bytes:
    # preview38 can read this v1 selection: nihao -> 你好, seven hits.
    row = struct.pack("<HHII", 5, 6, 7, 1) + b"nihao" + "你好".encode()
    return b"MSWYUSR1" + struct.pack("<III", 1, 1, zlib.crc32(row)) + row
