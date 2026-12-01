// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <windows.h>

namespace chengyin {
struct WindowsProfileLock {
    HANDLE handle = CreateMutexW(nullptr, FALSE, L"Local\\ChengyinIME.UserPreferences");
    bool held = false;
    WindowsProfileLock(const WindowsProfileLock &) = delete;
    WindowsProfileLock &operator=(const WindowsProfileLock &) = delete;
    WindowsProfileLock() {
        if (handle) {
            DWORD result = WaitForSingleObject(handle, 5000);
            held = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }
    ~WindowsProfileLock() {
        if (held)
            ReleaseMutex(handle);
        if (handle)
            CloseHandle(handle);
    }
};
}
