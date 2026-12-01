#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
: "${ANDROID_SERIAL:?Set the serial of the dedicated API 26 emulator}"
: "${CHENGYIN_TEST_AVD:?Set the name of the dedicated task AVD}"
[[ "$ANDROID_SERIAL" =~ ^emulator-[0-9]+$ && "$CHENGYIN_TEST_AVD" == chengyin-test-* ]]
device=(adb -s "$ANDROID_SERIAL")
actual=$("${device[@]}" emu avd name | tr -d '\r' | head -1)
[[ "$actual" == "$CHENGYIN_TEST_AVD" ]]
[[ "$("${device[@]}" shell getprop ro.build.version.sdk | tr -d '\r')" == 26 ]]
[[ "$("${device[@]}" shell getprop ro.product.cpu.abi | tr -d '\r')" == x86_64 ]]
"${device[@]}" install -r build/outputs/apk/debug/*-debug.apk
"${device[@]}" install -r build/outputs/apk/androidTest/debug/*-androidTest.apk
"${device[@]}" shell ime enable org.chengyin.ime/.ChengyinIme
"${device[@]}" shell ime set org.chengyin.ime/.ChengyinIme
"${device[@]}" shell settings put secure show_ime_with_hard_keyboard 1
mkdir -p build/evidence
"${device[@]}" shell am instrument -w org.chengyin.ime.test/android.test.InstrumentationTestRunner | tee build/evidence/instrumentation.txt
grep -Eq '^OK \(2 tests\)' build/evidence/instrumentation.txt
for name in candidate editors; do
    "${device[@]}" exec-out run-as org.chengyin.ime cat "files/$name.png" > "build/evidence/$name.png"
    test -s "build/evidence/$name.png"
done
