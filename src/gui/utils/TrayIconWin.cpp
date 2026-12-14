#include "pch.h"
/// @file TrayIconWin.cpp
/// @brief Windows tray icon check + repair, on the window Qt's tray backend owns.

#include "utils/TrayIconWin.h"

#ifdef Q_OS_WIN

#include <qt_windows.h>
#include <shellapi.h>

namespace eMule {

namespace {

/// Qt's tray window (qwindowssystemtrayicon.cpp). The class name varies by Qt build, the title doesn't.
HWND qtTrayWindow()
{
    HWND hwnd = nullptr;
    while ((hwnd = ::FindWindowExW(nullptr, hwnd, nullptr, L"QTrayIconMessageWindow"))) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        if (pid == ::GetCurrentProcessId())
            return hwnd;
    }
    return nullptr;
}

NOTIFYICONDATAW iconData(HWND hwnd)
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd;
    data.uID = 0;   // q_uNOTIFYICONID
    data.uVersion = NOTIFYICON_VERSION_4;
    return data;
}

} // namespace

bool trayIconRegistered()
{
    const HWND hwnd = qtTrayWindow();
    if (!hwnd)
        return false;
    // No flags = changes nothing, fails if the shell doesn't know the icon
    NOTIFYICONDATAW data = iconData(hwnd);
    return ::Shell_NotifyIconW(NIM_MODIFY, &data) != FALSE;
}

bool readdTrayIcon()
{
    const HWND hwnd = qtTrayWindow();
    if (!hwnd)
        return false;
    // What Explorer broadcasts after a restart: Qt answers with a full NIM_ADD
    ::SendMessageW(hwnd, ::RegisterWindowMessageW(L"TaskbarCreated"), 0, 0);
    if (!trayIconRegistered())
        return false;
    // Qt skips this when NIM_ADD timed out but still went through; clicks need it
    NOTIFYICONDATAW data = iconData(hwnd);
    ::Shell_NotifyIconW(NIM_SETVERSION, &data);
    return true;
}

} // namespace eMule

#endif
