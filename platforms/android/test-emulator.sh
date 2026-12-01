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
# Starting instrumentation force-stops its target. Bind the IME after the
# fixture is foreground, so Android cannot disconnect it at test startup.
ime=org.chengyin.ime/.ChengyinIme
fallback=$("${device[@]}" shell ime list -s | tr -d '\r' | awk -v ime="$ime" '$0 != ime && !found {print; found=1}')
[[ -n "$fallback" ]]
"${device[@]}" shell ime set "$fallback"
"${device[@]}" shell ime enable "$ime"
"${device[@]}" shell settings put secure show_ime_with_hard_keyboard 1
mkdir -p build/evidence
report=build/evidence/instrumentation.txt
"${device[@]}" shell am instrument -w org.chengyin.ime.test/android.test.InstrumentationTestRunner > "$report" &
test_pid=$!
for attempt in {1..100}; do
    if "${device[@]}" shell dumpsys window windows | grep 'mCurrentFocus=' | grep -q 'org[.]chengyin[.]ime/.*EditorFixture'; then
        "${device[@]}" shell ime set "$ime"
        break
    fi
    kill -0 "$test_pid" 2>/dev/null || break
    sleep 0.2
done
wait "$test_pid"
cat "$report"
if ! grep -Eq '^OK \(7 tests\)' "$report"; then
    exit 1
fi
for name in candidate editors selection page2 english mixed external composing-action idle-action uppercase ascii; do
    "${device[@]}" exec-out run-as org.chengyin.ime cat "files/$name.png" > "build/evidence/$name.png"
    test -s "build/evidence/$name.png"
done
"${device[@]}" exec-out run-as org.chengyin.ime cat files/example.txt > build/evidence/example.txt
