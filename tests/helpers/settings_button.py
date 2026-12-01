"""Drive the installed settings window while the fixture TSF process owns sync."""
import ctypes
from ctypes import wintypes
import hashlib
import msvcrt
import os
import subprocess
import time


def wait_for(probe, message, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = probe()
        if value:
            return value
        time.sleep(0.04)
    raise RuntimeError(message)


def exercise_button(exe, profile, server, account):
    user = ctypes.windll.user32
    user.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
    user.FindWindowW.restype = wintypes.HWND
    user.FindWindowExW.argtypes = [wintypes.HWND, wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR]
    user.FindWindowExW.restype = wintypes.HWND
    user.GetDlgItem.argtypes = [wintypes.HWND, ctypes.c_int]
    user.GetDlgItem.restype = wintypes.HWND
    user.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    record = profile / "learning.profile.sync.round"

    def round_for(directory, outcome):
        scope = hashlib.sha256(f"{server}\n{directory}\n{account}".encode()).hexdigest()[:32]
        try:
            with record.open(encoding="ascii") as stream:
                fields = dict(line.split("=", 1) for line in stream.read().splitlines())
                if fields.get("Scope") == scope and fields.get("Error") == outcome:
                    return os.fstat(stream.fileno()).st_mtime_ns
        except (FileNotFoundError, PermissionError):
            # The owner's atomic replacement can briefly deny a Windows reader.
            # wait_for still requires a matching record before its deadline.
            pass
        return 0

    with subprocess.Popen([exe, "--input-test"]) as window:
        hwnd = None
        try:
            def own_window():
                handle = user.FindWindowW("Chengyin.Settings", None)
                pid = wintypes.DWORD()
                user.GetWindowThreadProcessId(handle, ctypes.byref(pid))
                return handle if pid.value == window.pid else None

            hwnd = wait_for(own_window, "installed settings window did not open", 15)
            send = user.SendMessageW
            send(hwnd, 0x111, 18, 0)  # WM_COMMAND, sync tab
            pane = user.FindWindowExW(hwnd, None, "Chengyin.Settings.Content", None)
            def field(control):
                handle = user.GetDlgItem(pane, control)
                if not handle:
                    raise RuntimeError(f"missing sync control {control}")
                return handle

            directory = "chengyin/v1"
            # This lock belongs to the installed TSF client; the settings window
            # must stay a non-owner. Allow its startup round to settle first.
            with (profile / "learning.profile.sync.owner").open("r+b") as owner_lock:
                try:
                    msvcrt.locking(owner_lock.fileno(), msvcrt.LK_NBLCK, 1)
                except PermissionError:
                    pass
                else:
                    msvcrt.locking(owner_lock.fileno(), msvcrt.LK_UNLCK, 1)
                    raise RuntimeError("missing owner lock")
            wait_for(lambda: round_for(directory, "ok"), "missing initial owner round")
            time.sleep(1.2)
            before = wait_for(lambda: round_for(directory, "ok"), "missing pre-click round")
            send(field(908), 0xF5, 0, 0)  # BM_CLICK
            wait_for(lambda: round_for(directory, "ok") > before, "Now did not wake the owner")
            directory = "chengyin/button-scope"
            value = ctypes.create_unicode_buffer(directory)
            send(field(903), 0x0C, 0, ctypes.addressof(value))  # WM_SETTEXT
            send(field(908), 0xF5, 0, 0)
            # This directory has no credential. Only an owner that adopted the new
            # relationship can publish an Auth record with its digest.
            wait_for(lambda: round_for(directory, "auth"), "owner did not adopt the edited directory")
            marker = profile / "learning.profile.sync.request"
            wait_for(lambda: not marker.exists(), "owner did not consume the changed-scope request")
            send(field(901), 0xF5, 0, 0)
            send(field(908), 0xF5, 0, 0)
            if not user.FindWindowExW(pane, None, "Static", "请先配置账户并开启同步。"):
                raise RuntimeError("missing sync-disabled feedback")
            if marker.exists():
                raise RuntimeError("disabled button left a sync request")
            print("installed button: owner round=1 changed-scope auth=1 disabled request=0", flush=True)
            # Apply commits the draft and clears the unsaved-changes prompt.
            send(hwnd, 0x111, 100, 0)
        finally:
            if hwnd:
                user.PostMessageW(wintypes.HWND(hwnd), 0x10, 0, 0)
            try:
                window.wait(timeout=5)
            except subprocess.TimeoutExpired:
                window.kill()
                window.wait()
                raise
