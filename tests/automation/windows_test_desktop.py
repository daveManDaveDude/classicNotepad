"""Keep the Win32 automation suite on a desktop separate from user input."""

import ctypes
from ctypes import wintypes
from contextlib import contextmanager
import os
import uuid
from unittest.mock import patch


@contextmanager
def isolated_desktop():
    # The driver and the editor need to see the same windows for menu tests.
    # Only assign the test thread and its editors. Never change the input desktop.
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    user32.CreateDesktopW.argtypes = (
        wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.LPVOID, wintypes.DWORD,
        wintypes.DWORD, wintypes.LPVOID,
    )
    user32.CreateDesktopW.restype = wintypes.HDESK
    user32.GetThreadDesktop.argtypes = (wintypes.DWORD,)
    user32.GetThreadDesktop.restype = wintypes.HDESK
    user32.SetThreadDesktop.argtypes = (wintypes.HDESK,)
    user32.CloseDesktop.argtypes = (wintypes.HDESK,)

    original = user32.GetThreadDesktop(ctypes.windll.kernel32.GetCurrentThreadId())
    if not original:
        raise ctypes.WinError(ctypes.get_last_error())
    name = "ClassicNotepadTests-" + uuid.uuid4().hex
    # READOBJECTS, CREATEWINDOW, CREATEMENU, ENUMERATE and WRITEOBJECTS.
    access = 0x0001 | 0x0002 | 0x0004 | 0x0040 | 0x0080
    desktop = user32.CreateDesktopW(name, None, None, 0, access, None)
    if not desktop:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        if not user32.SetThreadDesktop(desktop):
            raise ctypes.WinError(ctypes.get_last_error())
        with patch.dict(os.environ, CLASSIC_NOTEPAD_TEST_DESKTOP=name):
            yield
    finally:
        if not user32.SetThreadDesktop(original):
            raise ctypes.WinError(ctypes.get_last_error())
        if not user32.CloseDesktop(desktop):
            raise ctypes.WinError(ctypes.get_last_error())
