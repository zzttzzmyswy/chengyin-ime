#!/usr/bin/env python3
"""Verify the APK ELF machines and the repository dictionary manifest."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import zipfile

repo = Path(__file__).resolve().parents[2]
release = json.loads((repo / 'data/dictionary-release.json').read_text())
apk = Path(sys.argv[1])
with zipfile.ZipFile(apk) as package:
    for name in ('daily.mswydict', 'dictionary-notices.txt'):
        data = package.read(f'assets/{name}')
        digest = hashlib.sha256(data).hexdigest()
        if {'bytes': len(data), 'sha256': digest} != release['files'][name]:
            sys.exit(f'{name}: differs from repository manifest')
        print(name, len(data), digest)
    for abi, machine in [('arm64-v8a', 183), ('x86_64', 62)]:
        for name in ('libchengyin_ime.so', 'libchengyin_jni.so'):
            elf = package.read(f'lib/{abi}/{name}')
            if elf[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', elf, 18)[0] != machine:
                sys.exit(f'{abi}/{name}: unexpected ELF class, byte order or machine')
            print(abi, name, 'ELF64', machine, len(elf))
print(apk.name, apk.stat().st_size, hashlib.sha256(apk.read_bytes()).hexdigest())
