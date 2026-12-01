#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Type into Windows Edit and RichEdit using the installed TIP on a clean GitHub-hosted VM."""
import argparse
from contextlib import contextmanager
import ctypes
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from upgrade_fixtures import PRIVATE_TSV, legacy_learning_profile

def type_with_installed_profile(host: Path, dll: Path, revision: int, check_compounds: bool, env=None) -> None:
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
    $options = @()
    if ($env:CHENGYIN_TEST_UPDATED -eq '1') { $options += '--updated-dictionary' }
    if ($env:CHENGYIN_TEST_COMPOUNDS -eq '1') { $options += '--compounds' }
    if ($env:CHENGYIN_TEST_LIBRARY_TERMS -eq '1') { $options += '--library-terms' }
    if ($env:CHENGYIN_TEST_CONTEXT -eq '1') { $options += '--context' }
    & $env:CHENGYIN_TEST_HOST $env:CHENGYIN_TEST_DLL @options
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
                   env={**(env or os.environ), "CHENGYIN_TEST_HOST": str(host), "CHENGYIN_TEST_DLL": str(dll),
                        "CHENGYIN_TEST_CONTEXT": "1" if check_compounds else "0",
                        "CHENGYIN_TEST_LIBRARY_TERMS": "1" if check_compounds or revision >= 5 else "0",
                        "CHENGYIN_TEST_UPDATED": "1" if revision else "0",
                        "CHENGYIN_TEST_COMPOUNDS": "1" if check_compounds or revision >= 4 else "0"})


def update_released_client(installed: Path, profile: Path, manifest_path: Path, protected: dict[Path, str]) -> int:
    manifest = json.loads(manifest_path.read_bytes())
    revision = manifest["revision"]
    if revision <= 2:
        raise ValueError("preview38 already contains dictionary r2")
    # The installed client merges an enabled managed dictionary with its official base.
    # Compile the fixture with the product's TSV compiler instead of duplicating its trie format.
    with tempfile.TemporaryDirectory() as temporary:
        source = Path(temporary) / "fixture.tsv"
        binary = Path(temporary) / "fixture.mswydict"
        source.write_bytes(PRIVATE_TSV)
        subprocess.run(["cargo", "run", "--locked", "--release", "-p", "chengyin-cli", "--",
                        "--compile", source, binary], cwd=Path(__file__).resolve().parents[1], check=True, timeout=240)
        dictionary = binary.read_bytes()
    label = b"fixture.tsv"
    library = b"CYLIB\x01\0\0" + struct.pack("<IIII", 1, 1, len(label), len(dictionary)) + label + dictionary
    for name, content in (("dictionary.custom", library), ("learning.profile", legacy_learning_profile())):
        path = profile / name
        with path.open("xb") as owned_file:
            owned_file.write(content)
        protected[path] = hashlib.sha256(content).hexdigest()
    subprocess.run([str(installed / "chengyin_settings.exe"), "--update-dictionary"], check=True, timeout=180)
    index = profile / "official-index"
    expected = f"{revision}\n0\n{revision}\n".encode("ascii")
    if index.read_bytes() != expected:
        raise RuntimeError("released updater did not activate the expected data generation")
    protected[index] = hashlib.sha256(expected).hexdigest()
    for name, extension in (("daily.mswydict", "mswydict"), ("dictionary-notices.txt", "txt")):
        file = profile / f"official-index.{revision}.{extension}"
        metadata = manifest["files"][name]
        if file.stat().st_size != metadata["bytes"] or hashlib.sha256(file.read_bytes()).hexdigest() != metadata["sha256"]:
            raise RuntimeError(f"released client cached different bytes for {name}")
        protected[file] = metadata["sha256"]
    print(f"Released preview38 WinHTTP updater activated and verified official data r{revision}", flush=True)
    return revision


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


def remove_owned_sync_fixture(profile: Path) -> None:
    # A shell that loaded the installed TIP can retain its empty election file after NSIS exits.
    # Use the same reboot-deletion evidence as the lifecycle test for precisely those two paths.
    election = profile / "learning.profile.sync.owner"
    queued = set()

    def onerror(operation, name, exc_info):
        error = exc_info[1]
        path = Path(name)
        locked = path == election and error.winerror == 32 and path.stat().st_size == 0
        remaining = (path == profile and error.winerror == 145 and election in queued
                     and set(profile.iterdir()) == {election})
        if not (locked or remaining):
            raise error
        before = queued_count(pending_deletions(), path)
        if not ctypes.windll.kernel32.MoveFileExW(str(path), None, 4):
            raise ctypes.WinError()
        if queued_count(pending_deletions(), path) <= before:
            raise RuntimeError("Windows did not record fixture cleanup for " + str(path))
        queued.add(path)
        print(f"Verified reboot cleanup for owned fixture {path.name}", flush=True)

    shutil.rmtree(profile, onerror=onerror)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--published-dictionary", type=Path,
                        help="exercise the pinned public preview38 and an already released data manifest")
    parser.add_argument("--check-compounds", action="store_true",
                        help="check segment selection and contextual ranking with the candidate installer's bundled data")
    parser.add_argument("--sync-peer", type=Path)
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
    if args.published_dictionary:
        if hashlib.sha256(package.read_bytes()).hexdigest() != "fde6feaa2b8bd6a5e055b7e4917798c00a98dab03503a0319eddba424f9aa5b9":
            raise ValueError("expected the original public preview38 installer")
    else:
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
    prefs = f"Version=1\nLearning=0\nAutoUpdate=0\nDictionaryUpdates={int(bool(args.published_dictionary))}\n".encode("utf-16")
    protected = {preferences: hashlib.sha256(prefs).hexdigest()}
    directory_identity = profile.stat()
    owner_marker = profile / "native-sync-fixture.owner"
    owner_token = None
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
            if args.published_dictionary:
                if probe.exists():
                    raise RuntimeError("provide a fresh build directory for the public-client check")
                shutil.copyfile(installed / "chengyin_probe.exe", probe)
            run(probe, "--verify-files", installed, installed / "SHA256SUMS.txt")
            revision = 0
            if args.published_dictionary:
                revision = update_released_client(installed, profile, args.published_dictionary, protected)
            type_with_installed_profile(build / "Release/windows_installed_host_test.exe", installed / "chengyin_tsf.dll",
                                        revision, args.check_compounds and not args.published_dictionary)
            # `preferences.ini` is Learning=0 in this fixture, so a client that writes nothing
            # leaves the directory exactly as it was seeded. Any additional path -- a profile, a
            # sync settings file, an identity, a lock -- is a client that wrote where it was told
            # not to, and the diff is reported rather than only "something is wrong".
            expected = {path: digest for path, digest in protected.items()}
            actual = {path: hashlib.sha256(path.read_bytes()).hexdigest() for path in profile.iterdir() if path.is_file()}
            changed = sorted(str(p.relative_to(profile)) for p, h in expected.items() if actual.get(p) != h)
            extra = sorted(str(p.relative_to(profile)) for p in set(actual) - set(expected))
            missing = sorted(str(p.relative_to(profile)) for p in set(expected) - set(actual))
            if changed or extra or missing or any(not p.is_file() for p in profile.iterdir()):
                raise RuntimeError(
                    "the released client changed a protected fixture or produced an unexpected file: "
                    f"changed={changed} extra={extra} missing={missing}")
            if args.published_dictionary:
                run(probe, "--verify-files", installed, installed / "SHA256SUMS.txt")
            if args.sync_peer:
                sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests"))
                from native_windows_ci import exercise
                with owner_marker.open("xb") as marker:
                    token = os.urandom(32)
                    marker.write(token)
                owner_token = token
                preferences.write_bytes(prefs.decode("utf-16").replace("Learning=0", "Learning=1").encode("utf-16"))
                exercise(profile, build / "Release/windows_installed_host_test.exe",
                         installed / "chengyin_tsf.dll", build / "Release/windows_native_sync.exe",
                         args.sync_peer, Path("cross/windows"), type_with_installed_profile)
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
        if owner_token is not None:
            if not os.path.samestat(directory_identity, profile.stat()) or owner_marker.read_bytes() != owner_token:
                raise RuntimeError("fixture directory ownership changed during installed-host test")
            remove_owned_sync_fixture(profile)
        else:
            for path, digest in protected.items():
                if path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == digest:
                    path.unlink()
            if not any(profile.iterdir()):
                profile.rmdir()


if __name__ == "__main__":
    main()
