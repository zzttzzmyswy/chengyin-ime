#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Type into Windows Edit and RichEdit using the installed TIP on a clean GitHub-hosted VM."""
import argparse
from contextlib import contextmanager
import ctypes
import hashlib
import os
from pathlib import Path
import subprocess
import time


def type_with_installed_profile(host: Path, dll: Path) -> None:
    # The stock Windows Server image has en-US only. Registering the COM TIP
    # does not itself add Chinese to the signed-in runner's enabled languages.
    # Scope the language and input-method preference to this disposable test.
    configure = r"""
$ErrorActionPreference = 'Stop'
$original = Get-WinUserLanguageList
$requested = Get-WinUserLanguageList
$override = Get-WinDefaultInputMethodOverride
$tip = '0804:{65C32A54-219A-4F0A-B44C-B963D7BA532F}{E4F616AA-8696-4378-9B9E-7498786A2940}'
$chinese = $requested | Where-Object { $_.LanguageTag -in 'zh-CN','zh-Hans-CN' } | Select-Object -First 1
if (-not $chinese) {
    $chinese = (New-WinUserLanguageList 'zh-CN')[0]
    $requested.Add($chinese)
}
if ($chinese.InputMethodTips -notcontains $tip) { $chinese.InputMethodTips.Add($tip) }
try {
    Set-WinUserLanguageList $requested -Force
    Set-WinDefaultInputMethodOverride -InputTip $tip
    foreach ($item in (Get-WinUserLanguageList)) { Write-Host ($item.LanguageTag + ' ' + ($item.InputMethodTips -join ', ')) }
    & $env:CHENGYIN_TEST_HOST $env:CHENGYIN_TEST_DLL
    $result = $LASTEXITCODE
} finally {
    Set-WinUserLanguageList $original -Force
    if ($override -and $override.InputMethodTip) {
        Set-WinDefaultInputMethodOverride -InputTip $override.InputMethodTip
    } else { Set-WinDefaultInputMethodOverride }
}
exit $result
"""
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", configure], check=True, timeout=120,
                   env={**os.environ, "CHENGYIN_TEST_HOST": str(host), "CHENGYIN_TEST_DLL": str(dll)})


def deletion_paths(raw: bytes, report: bool = False) -> list[Path]:
    entries = raw.decode("utf-16-le").split("\0")
    paths = []
    for source, destination in zip(entries[::2], entries[1::2]):
        if report and "cheng" in source.casefold():
            print(f"  {source!r} -> {destination!r}", flush=True)
        if source and not destination:
            # Server 2022 prefixes the NT namespace with "*1". Unknown
            # prefixes stay literal and cannot match an absolute payload path.
            if source.startswith("*1\\??\\"):
                source = source[2:]
            paths.append(Path(source.removeprefix("\\??\\").removeprefix("\\\\?\\")))
    return paths


def pending_deletions(report: bool = False) -> list[Path]:
    """Read source/destination pairs without dropping the empty deletion destinations."""
    import winreg
    from ctypes import wintypes

    query = ctypes.WinDLL("advapi32").RegQueryValueExW
    query.argtypes = (wintypes.HKEY, wintypes.LPCWSTR, ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD),
                      ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD))
    query.restype = wintypes.LONG
    paths = []
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Session Manager") as manager:
        names = [winreg.EnumValue(manager, i)[0] for i in range(winreg.QueryInfoKey(manager)[1])]
        for name in (value for value in names if value.lower().startswith("pendingfilerenameoperations")):
            size = wintypes.DWORD()
            kind = wintypes.DWORD()
            result = query(int(manager), name, None, ctypes.byref(kind), None, ctypes.byref(size))
            if result == 2:  # ERROR_FILE_NOT_FOUND
                continue
            if result or kind.value != winreg.REG_MULTI_SZ:
                raise RuntimeError(f"cannot read queued Windows file operations ({name}, status={result})")
            buffer = ctypes.create_string_buffer(size.value)
            result = query(int(manager), name, None, None, buffer, ctypes.byref(size))
            if result:
                raise ctypes.WinError(result)
            if report:
                print(f"Windows {name}: {size.value} bytes", flush=True)
            paths.extend(deletion_paths(buffer.raw[:size.value], report))
    return paths


def queued_count(paths: list[Path], wanted: Path) -> int:
    count = 0
    for path in paths:
        try:
            if path == wanted or path.samefile(wanted):
                count += 1
        except OSError:
            continue  # Other products can have unavailable or already deleted files.
    return count


@contextmanager
def observe_dll(path: Path):
    """Keep an attribute-only, delete-sharing handle to the original installed file."""
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                   wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.GetFileInformationByHandleEx.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)

    class StandardInfo(ctypes.Structure):
        _fields_ = [("allocation", ctypes.c_int64), ("size", ctypes.c_int64), ("links", wintypes.DWORD),
                    ("delete_pending", ctypes.c_byte), ("directory", ctypes.c_byte)]

    handle = kernel.CreateFileW(str(path), 0x80, 7, None, 3, 0, None)  # FILE_READ_ATTRIBUTES; share R/W/DELETE
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())

    def delete_pending() -> bool:
        info = StandardInfo()
        if not kernel.GetFileInformationByHandleEx(handle, 1, ctypes.byref(info), ctypes.sizeof(info)):
            raise ctypes.WinError(ctypes.get_last_error())
        print(f"Original installed DLL: DeletePending={info.delete_pending}, links={info.links}, bytes={info.size}", flush=True)
        return bool(info.delete_pending)

    try:
        yield delete_pending
    finally:
        kernel.CloseHandle(handle)


def verify_cleanup(installed: Path, owned: dict[Path, bytes], dll_delete_pending: bool, baseline: dict[Path, int]) -> None:
    # Real keyboard activation may also map the installed DLL into the runner
    # shell. NSIS explicitly promises deletion after reboot for a mapped file.
    deadline = time.monotonic() + 5
    while installed.is_dir():
        remaining = set(installed.iterdir())
        if not remaining:
            installed.rmdir()
            break
        unexpected = remaining - owned.keys()
        if unexpected:
            raise RuntimeError(f"uninstall left unexpected files: {unexpected}")
        uninstaller = installed / "Uninstall.exe"
        if uninstaller in remaining:
            if hashlib.sha256(uninstaller.read_bytes()).digest() != owned[uninstaller]:
                raise RuntimeError("uninstall left a changed uninstaller")
            try:
                uninstaller.unlink()  # the synchronous _?= uninstaller has exited
                continue
            except PermissionError:
                pass
        if time.monotonic() < deadline:
            time.sleep(0.2)
            continue
        queued = pending_deletions(report=True)
        for path in remaining:
            if path.name == "chengyin_tsf.dll" and dll_delete_pending:
                # The held handle belonged to the payload we verified. Windows
                # removes that object when the final mapped handle is released.
                try:
                    if hashlib.sha256(path.read_bytes()).digest() != owned[path]:
                        raise RuntimeError("a different DLL replaced the delete-pending file")
                except PermissionError:
                    pass  # Delete-pending files can reject new opens.
                print("Verified original installed DLL is delete-pending", flush=True)
                continue
            if hashlib.sha256(path.read_bytes()).digest() != owned[path]:
                raise RuntimeError(f"uninstall left a changed file: {path}")
            after = queued_count(queued, path)
            if after <= baseline[path]:
                subprocess.run(["tasklist", "/m", "chengyin_tsf.dll", "/fo", "csv"], timeout=20)
                print(f"Checked {len(queued)} queued deletions, previous={baseline[path]}, now={after}, stat={path.stat()}", flush=True)
                raise RuntimeError(f"installed file is still present without a new verified reboot deletion: {path}")
            print(f"Verified NSIS scheduled the original {path.name} for deletion at reboot ({baseline[path]} -> {after})", flush=True)
        return
    if installed.parent.is_dir():
        installed.parent.rmdir()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    if os.name != "nt" or os.getenv("GITHUB_ACTIONS") != "true" or os.getenv("RUNNER_ENVIRONMENT") != "github-hosted":
        parser.error("installation and keyboard input require a disposable GitHub-hosted Windows runner")

    import winreg
    arp = r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\ChengyinIME"

    def registered(key: str, name: str) -> str | None:
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key, 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as handle:
                return winreg.QueryValueEx(handle, name)[0]
        except FileNotFoundError:
            return None

    def run(*command: Path | str, timeout: int = 90) -> None:
        subprocess.run([str(arg) for arg in command], check=True, timeout=timeout)

    build = args.build_dir.resolve(strict=True)
    package = args.package.resolve(strict=True)
    run("cmake", "--build", build, "--config", "Release", "--target", "windows_installed_host_test", timeout=240)
    product = Path(os.environ["ProgramFiles"]) / "ChengyinIME"
    local = Path(os.environ["LOCALAPPDATA"])
    profile = local / "ChengyinIME"
    legacy = local / "MyswyIME"
    clsid = r"SOFTWARE\Classes\CLSID\{65C32A54-219A-4F0A-B44C-B963D7BA532F}\InprocServer32"
    if (registered(arp, "InstallLocation") or registered(clsid, "") or product.exists()
            or profile.exists() or legacy.exists()):
        raise RuntimeError("installed-host test needs an unused product and personal-data directory on the runner")

    profile.mkdir()
    preferences = profile / "preferences.ini"
    prefs = "Version=1\nLearning=0\nAutoUpdate=0\nDictionaryUpdates=0\n".encode("utf-16")
    try:
        with preferences.open("xb") as owned:
            owned.write(prefs)
        run(package, "/S")
        location = registered(arp, "InstallLocation")
        if not location:
            raise RuntimeError("release installer did not publish its location")
        installed = Path(location).resolve(strict=True)
        if installed.parent != product:
            raise RuntimeError(f"unexpected registered install path {installed}")
        owned = {path: hashlib.sha256(path.read_bytes()).digest()
                 for path in (installed / "Uninstall.exe", installed / "chengyin_tsf.dll")}
        probe = build / "Release/chengyin_probe.exe"
        try:
            run(probe, "--verify-files", installed, installed / "SHA256SUMS.txt")
            type_with_installed_profile(build / "Release/windows_installed_host_test.exe", installed / "chengyin_tsf.dll")
            if set(profile.iterdir()) != {preferences} or preferences.read_bytes() != prefs:
                raise RuntimeError("typing mutated isolated user data despite disabled learning")
        finally:
            previous = pending_deletions()
            baseline = {path: queued_count(previous, path) for path in owned}
            with observe_dll(installed / "chengyin_tsf.dll") as deletion_state:
                run(probe, "--uninstall-exe", installed / "Uninstall.exe")
                dll_delete_pending = deletion_state()
            if registered(arp, "InstallLocation") or registered(clsid, ""):
                raise RuntimeError("test package still registered after uninstall")
            verify_cleanup(installed, owned, dll_delete_pending, baseline)
    finally:
        if preferences.is_file() and preferences.read_bytes() == prefs:
            preferences.unlink()
        if not any(profile.iterdir()):
            profile.rmdir()


if __name__ == "__main__":
    main()
