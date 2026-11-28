#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Type into Windows Edit and RichEdit using the installed TIP on a clean GitHub-hosted VM."""
import argparse
import os
from pathlib import Path
import subprocess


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
    Get-WinUserLanguageList | Select-Object LanguageTag,InputMethodTips | Format-List | Out-Host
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
        probe = build / "Release/chengyin_probe.exe"
        try:
            run(probe, "--verify-files", installed, installed / "SHA256SUMS.txt")
            type_with_installed_profile(build / "Release/windows_installed_host_test.exe", installed / "chengyin_tsf.dll")
            if set(profile.iterdir()) != {preferences} or preferences.read_bytes() != prefs:
                raise RuntimeError("typing mutated isolated user data despite disabled learning")
        finally:
            run(probe, "--uninstall-exe", installed / "Uninstall.exe")
            if registered(arp, "InstallLocation") or registered(clsid, ""):
                raise RuntimeError("test package still registered after uninstall")
            # The deterministic _?= uninstall may leave its own running image
            # until process exit. Restore the clean runner before lifecycle tests.
            if installed.is_dir():
                uninstaller = installed / "Uninstall.exe"
                if set(installed.iterdir()) == {uninstaller}:
                    uninstaller.unlink()
                installed.rmdir()
            if product.is_dir():
                product.rmdir()
    finally:
        if preferences.is_file() and preferences.read_bytes() == prefs:
            preferences.unlink()
        if not any(profile.iterdir()):
            profile.rmdir()


if __name__ == "__main__":
    main()
