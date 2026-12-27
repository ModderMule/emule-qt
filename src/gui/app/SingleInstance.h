#pragma once

/// @file SingleInstance.h
/// @brief One GUI per install dir and profile; links always go to the running one.
///
/// A second default start (desktop icon clicked twice, an ed2k link opened on
/// Windows/Linux) used to open a second window on the same core (issue #29).
/// Now it hands its links and .nzb files to the running GUI, which comes to the
/// front, and exits.
///
/// With a remote or "local" core a plain start still opens a window of its own, but
/// one that carries links or files hands them over too: the browser starts us once
/// per link.
///
/// A connect script's window (--core-host) has a lock of its own, so it never stands
/// in the way of a normal start. It gets the links while no normal window is open.
///
/// The default profile has one instance per user, whatever dir it was installed to:
/// there is one default core per user. A --config profile is keyed on the
/// executable's dir plus its config dir, a separate instance on purpose (one core
/// per interface/port). --new-instance skips the guard altogether.

#include <QList>
#include <QLockFile>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <memory>
#include <utility>

class QLocalServer;

namespace eMule {

class SingleInstance : public QObject {
    Q_OBJECT

public:
    enum class Start {
        Run,          ///< go on and open the window
        HandedOver,   ///< the running instance took the args: exit
        NoAnswer      ///< one runs but does not answer
    };

    /// @param appDir dir of the GUI executable
    /// @param configDir the profile's config dir
    /// Both empty: the user's default instance, shared by every install.
    SingleInstance(const QString& appDir, const QString& configDir, QObject* parent = nullptr);
    ~SingleInstance() override;

    /// Decide what this start does with its @p args.
    /// @p ownWindow: a start without args opens another window next to a running one,
    /// and takes over as primary once that one is gone.
    [[nodiscard]] Start start(const QStringList& args, bool ownWindow, int timeoutMs = 3000);

    /// A connect script's window: always opens, takes links while no normal window runs.
    void startScriptWindow();

    /// Try to become the instance for this key. False when another one runs.
    [[nodiscard]] bool tryBecomePrimary();

    /// Hand @p args to the running instance. False when it did not answer.
    /// Also hands over our launcher's Wayland activation token: GNOME lets only its
    /// holder take the focus, and the dock started us, not the running window.
    [[nodiscard]] bool forwardToPrimary(const QStringList& args, int timeoutMs = 3000) const;

    /// Positional args made independent of this process's working dir.
    [[nodiscard]] static QStringList absoluteArgs(const QStringList& args);

    /// Local socket name, also the lock file's base name.
    [[nodiscard]] const QString& serverName() const { return m_serverName; }

signals:
    /// Another start forwarded its positional args (may be empty: just come to front).
    /// @p activationToken: xdg-activation token of that start, empty if none
    void activationRequested(const QStringList& args, const QString& activationToken);

protected:
    void connectNotify(const QMetaMethod& signal) override;

private:
    enum class Sent { Taken, NobodyThere, NoAnswer };

    [[nodiscard]] static bool hasLinks(const QStringList& args);
    [[nodiscard]] bool tryBecomeScriptWindow();
    void listen(const QString& name);
    /// One try to hand @p args to the window listening on @p name.
    [[nodiscard]] static Sent sendTo(const QString& name, const QStringList& args, int timeoutMs);
    void onNewConnection();
    void deliverPending();

    QString m_serverName;
    QString m_scriptName;    ///< the connect script window's socket and lock
    QLockFile m_lock;
    QLockFile m_scriptLock;
    std::unique_ptr<QLocalServer> m_server;
    /// Taken before anyone listens: the splash and connect dialog run the event loop
    QList<std::pair<QStringList, QString>> m_pending;
    QTimer m_takeOver;   ///< a second window waits for the first of its kind to go
    bool m_scriptWindow = false;
};

} // namespace eMule
