#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
toolchain="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
export CARGO_TARGET_DIR="$PWD/build/cargo"
for abi in arm64-v8a x86_64; do
    case "$abi" in
        arm64-v8a) target=aarch64-linux-android ;;
        x86_64) target=x86_64-linux-android ;;
    esac
    compiler="$toolchain/${target}26-clang"
    linker_var="CARGO_TARGET_${target^^}_LINKER"
    export "${linker_var//-/_}=$compiler"
    cargo build --locked --release -p chengyin-ffi --target "$target"
    out="build/generated/native/$abi"
    mkdir -p "$out"
    cp "$CARGO_TARGET_DIR/$target/release/libchengyin_ime.so" "$out/"
    "$compiler" -O2 -Wall -Wextra -Werror -shared -fPIC -Wl,-z,max-page-size=16384 \
        -I../../include bridge.c -L"$out" -lchengyin_ime -landroid -o "$out/libchengyin_jni.so"
done
