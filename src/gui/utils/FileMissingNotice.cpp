#include "pch.h"
/// @file FileMissingNotice.cpp
/// @brief Small "file can't be found" notice — see FileMissingNotice.h.

#include "utils/FileMissingNotice.h"

#include "utils/Log.h"
#include "IpcMessage.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QLabel>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#if QT_CONFIG(ssl)
#include <QSslError>
#endif
#include <QStyle>
#include <QTimer>
#include <QUrl>

namespace eMule {

namespace {

constexpr int kNoticeMs = 5000;
/// a stream answers a present file at once; one still downloading may hold
constexpr int kProbeMs = 3000;
constexpr auto kNoticeName = "fileMissingNotice";

/// tooltip-coloured box at the bottom of the window, gone on a click or by itself
class MissingNotice final : public QFrame
{
public:
    MissingNotice(QWidget* host, const QString& text)
        : QFrame(host)
    {
        setObjectName(QLatin1String(kNoticeName));
        setAttribute(Qt::WA_DeleteOnClose);
        setFrameShape(QFrame::Box);
        setAutoFillBackground(true);
        QPalette pal = palette();
        pal.setColor(QPalette::Window, pal.color(QPalette::ToolTipBase));
        pal.setColor(QPalette::WindowText, pal.color(QPalette::ToolTipText));
        setPalette(pal);

        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(10, 8, 12, 8);
        layout->setSpacing(8);
        auto* icon = new QLabel(this);
        const int side = style()->pixelMetric(QStyle::PM_SmallIconSize);
        icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(side, side));
        layout->addWidget(icon, 0, Qt::AlignTop);
        auto* label = new QLabel(text, this);
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setMaximumWidth(qMax(200, host->width() / 2));
        layout->addWidget(label, 1);

        adjustSize();
        move((host->width() - width()) / 2, qMax(0, host->height() - height() - 48));
        raise();
        show();
        QTimer::singleShot(kNoticeMs, this, &QWidget::close);
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        event->accept();
        close();
    }
};

QNetworkAccessManager& probeNam()
{
    static auto* nam = [] {
        auto* m = new QNetworkAccessManager(qApp);
        m->setProxy(QNetworkProxy::NoProxy);   // the daemon direct, as the player reaches it
        return m;
    }();
    return *nam;
}

bool isLoopbackHost(const QString& host)
{
    return host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0
           || QHostAddress(host).isLoopback();
}

} // namespace

void showFileMissing(const QWidget* anchor, const QString& name)
{
    const QString text = name.isEmpty()
        ? QCoreApplication::translate("FileMissingNotice", "The file can't be found. It was moved or deleted.")
        : QCoreApplication::translate("FileMissingNotice", "\"%1\" can't be found. It was moved or deleted.").arg(name);
    logWarning(text);
    QWidget* host = anchor ? anchor->window() : nullptr;
    if (!host)
        return;
    // one at a time
    if (auto* old = host->findChild<QFrame*>(QLatin1String(kNoticeName), Qt::FindDirectChildrenOnly))
        old->close();
    new MissingNotice(host, text);
}

bool requireLocalFile(const QWidget* anchor, const QString& path, const QString& name)
{
    if (!path.isEmpty() && QFileInfo::exists(path))
        return true;
    showFileMissing(anchor, name.isEmpty() ? QFileInfo(path).fileName() : name);
    return false;
}

bool showIfFileMissing(const QWidget* anchor, const Ipc::IpcMessage& resp, const QString& name)
{
    if (resp.type() != Ipc::IpcMsgType::Error || (resp.fieldInt(0) != 404 && resp.fieldInt(0) != 410))
        return false;
    showFileMissing(anchor, name);
    return true;
}

void whenStreamFound(const QWidget* anchor, const QString& url, const QString& name,
                     std::function<void()> launch)
{
    const QUrl target(url);
    if (!target.isValid() || !target.scheme().startsWith(QLatin1String("http"))) {
        launch();
        return;
    }
    QNetworkRequest req(target);
    req.setRawHeader("Range", "bytes=0-0");
    req.setTransferTimeout(kProbeMs);
    QNetworkReply* reply = probeNam().get(req);
    // the daemon's own certificate on this machine; elsewhere an unverified one ends the
    // probe before the token is sent, and the player decides
#if QT_CONFIG(ssl)
    if (isLoopbackHost(target.host()))
        QObject::connect(reply, &QNetworkReply::sslErrors, reply,
                         [reply](const QList<QSslError>& errors) { reply->ignoreSslErrors(errors); });
#endif

    struct State {
        bool done = false;
    };
    auto state = std::make_shared<State>();
    auto finish = [state, reply, anchor = QPointer<const QWidget>(anchor), name, launch = std::move(launch)] {
        if (state->done)
            return;
        state->done = true;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->abort();
        reply->deleteLater();
        if (status == 404) {
            if (anchor)
                showFileMissing(anchor, name);
            return;
        }
        launch();
    };
    // headers are enough: no body
    QObject::connect(reply, &QNetworkReply::metaDataChanged, reply, finish);
    QObject::connect(reply, &QNetworkReply::finished, reply, finish);
}

} // namespace eMule
