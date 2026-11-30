# @name 選択項目のフルパスをコピー
# @menu 選択/クリップボード
# @desc 選択しているファイルやフォルダーのフルパス一覧をクリップボードへコピーします。

import os
import subprocess
import sys


def selected_paths():
    tab = args.get("tab")
    if tab is None:
        pane = args.get("pane") or Pane.focused()
        tab = Tab.active(pane) if pane is not None else None
    return FileList.selection(tab) if tab is not None else []


def copy_windows_text(text):
    import ctypes
    import time
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    user32.OpenClipboard.argtypes = [wintypes.HWND]
    user32.OpenClipboard.restype = wintypes.BOOL
    user32.EmptyClipboard.restype = wintypes.BOOL
    user32.SetClipboardData.argtypes = [wintypes.UINT, wintypes.HANDLE]
    user32.SetClipboardData.restype = wintypes.HANDLE
    user32.CloseClipboard.restype = wintypes.BOOL
    kernel32.GlobalAlloc.argtypes = [wintypes.UINT, ctypes.c_size_t]
    kernel32.GlobalAlloc.restype = wintypes.HGLOBAL
    kernel32.GlobalLock.argtypes = [wintypes.HGLOBAL]
    kernel32.GlobalLock.restype = ctypes.c_void_p
    kernel32.GlobalUnlock.argtypes = [wintypes.HGLOBAL]
    kernel32.GlobalFree.argtypes = [wintypes.HGLOBAL]

    for _ in range(20):
        if user32.OpenClipboard(None):
            break
        time.sleep(0.025)
    else:
        raise RuntimeError("クリップボードを開けませんでした。")

    handle = None
    try:
        if not user32.EmptyClipboard():
            raise ctypes.WinError(ctypes.get_last_error())
        payload = (text + "\0").encode("utf-16-le")
        handle = kernel32.GlobalAlloc(0x0002, len(payload))
        if not handle:
            raise ctypes.WinError(ctypes.get_last_error())
        memory = kernel32.GlobalLock(handle)
        if not memory:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            ctypes.memmove(memory, payload, len(payload))
        finally:
            kernel32.GlobalUnlock(handle)
        if not user32.SetClipboardData(13, handle):
            raise ctypes.WinError(ctypes.get_last_error())
        handle = None
    finally:
        if handle:
            kernel32.GlobalFree(handle)
        user32.CloseClipboard()


paths = selected_paths()
if paths:
    if sys.platform == "darwin":
        subprocess.run(
            ["/usr/bin/pbcopy"],
            input="\n".join(paths).encode("utf-8"),
            env={**os.environ, "LC_ALL": "en_US.UTF-8"},
            check=True,
            timeout=5,
        )
    elif os.name == "nt":
        copy_windows_text("\r\n".join(paths))
    else:
        raise RuntimeError("このマクロは Windows と macOS に対応しています。")
    UI.toast(f"フルパスを {len(paths)} 件コピーしました")
else:
    UI.toast("項目が選択されていません")

result = len(paths)
