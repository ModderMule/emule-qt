/// @file tst_TrayIconWin.cpp
/// @brief Windows tray icon check + repair against the real shell.

#include "utils/TrayIconWin.h"

#include <QApplication>
#include <QPixmap>
#include <QSystemTrayIcon>
#include <QTest>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <shellapi.h>
#endif

using namespace eMule;

class tst_TrayIconWin : public QObject {
    Q_OBJECT

private slots:
    void lostIconComesBack();
};

void tst_TrayIconWin::lostIconComesBack()
{
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() != QLatin1String("windows") || !::FindWindowW(L"Shell_TrayWnd", nullptr))
        QSKIP("needs the Windows shell");

    QVERIFY(!trayIconRegistered());
    QVERIFY(!readdTrayIcon());   // no tray window yet

    QPixmap pixmap(16, 16);
    pixmap.fill(Qt::red);
    QSystemTrayIcon icon{QIcon(pixmap)};
    icon.show();
    // New icons start in the overflow area: must count as present
    QTRY_VERIFY(trayIconRegistered());

    // Drop it behind Qt's back, as a shell that never took the icon
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    while ((data.hWnd = ::FindWindowExW(nullptr, data.hWnd, nullptr, L"QTrayIconMessageWindow"))) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(data.hWnd, &pid);
        if (pid == ::GetCurrentProcessId())
            break;
    }
    QVERIFY(data.hWnd);
    QVERIFY(::Shell_NotifyIconW(NIM_DELETE, &data));
    QVERIFY(!trayIconRegistered());

    QVERIFY(readdTrayIcon());
    QVERIFY(trayIconRegistered());
    QVERIFY(readdTrayIcon());   // harmless on a healthy icon
    QVERIFY(trayIconRegistered());

    icon.hide();
    QVERIFY(!trayIconRegistered());
#else
    QSKIP("Windows only");
#endif
}

QTEST_MAIN(tst_TrayIconWin)
#include "tst_TrayIconWin.moc"
