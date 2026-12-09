#include "pch.h"
/// @file UPnPBackend.cpp
/// @brief UPnP IGD backend — main-thread signal source over a UPnPWorker.

#include "portmap/UPnPBackend.h"
#include "portmap/UPnPWorker.h"
#include "utils/Log.h"

namespace eMule {

namespace {

/// How long to wait for the worker to notice the abort flag before giving up on
/// it. A SOAP call to an unresponsive router can sit in connect() for a while.
constexpr int kShutdownWaitMs = 7000;

} // namespace

UPnPBackend::UPnPBackend(QObject* parent)
    : PortMapBackend(parent)
{
}

UPnPBackend::~UPnPBackend()
{
    shutdown();
}

bool UPnPBackend::supports(PortMapFamily family) const
{
    if (family == PortMapFamily::IPv4)
        return true;
    // Only after a probe has confirmed the device both advertises
    // WANIPv6FirewallControl and reports InboundPinholeAllowed.
    return m_pinholesAvailable;
}

void UPnPBackend::probe(int timeoutMs)
{
    // The SSDP collection window is fixed inside the worker — M-SEARCH carries MX,
    // so shortening it below the advertised 2 s just loses devices. @p timeoutMs is
    // the caller's whole budget, which the description fetches and SOAP calls after
    // SSDP have to fit into; it is logged so a report that ends in "no port-mapping
    // protocol available" shows whether discovery was still running.
    logDebug([&]() -> QString { return QStringLiteral("UPnP: starting device discovery (budget %1 ms)").arg(timeoutMs); });

    ensureThread();
    m_probing = true;
    m_worker->clearAbort();
    // Functor form rather than Q_ARG: the string-name overload matches on the
    // spelling of the type, so Q_ARG(uint32, ...) would fail to resolve against
    // a slot declared with the underlying unsigned int.
    UPnPWorker* worker = m_worker;
    const QString bindAddress = m_bindAddress;
    QMetaObject::invokeMethod(worker, [worker, bindAddress] { worker->discover(bindAddress); },
                              Qt::QueuedConnection);
}

void UPnPBackend::requestMapping(const PortMapRequest& request, uint32 lifetimeSecs)
{
    if (!m_ready || m_worker == nullptr) {
        PortMapping mapping;
        mapping.request = request;
        mapping.method = PortMapMethod::UPnP;
        emit mappingResult(mapping, false, QStringLiteral("UPnP not ready"));
        return;
    }
    UPnPWorker* worker = m_worker;
    QMetaObject::invokeMethod(
        worker, [worker, request, lifetimeSecs] { worker->addMapping(request, lifetimeSecs); },
        Qt::QueuedConnection);
}

void UPnPBackend::releaseMapping(const PortMapping& mapping)
{
    if (!m_ready || m_worker == nullptr)
        return;
    UPnPWorker* worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, mapping] { worker->deleteMapping(mapping); },
                              Qt::QueuedConnection);
}

void UPnPBackend::shutdown()
{
    ++m_gen;

    if (m_worker != nullptr) {
        m_worker->requestAbort();
        m_worker->disconnect(this);
    }

    if (m_thread != nullptr) {
        QThread* thread = m_thread;
        m_thread = nullptr;
        if (thread->isRunning()) {
            thread->quit();
            if (!thread->wait(kShutdownWaitMs)) {
                // Detach the hung thread rather than terminating or destroying
                // a running QThread (which aborts via qFatal). deleteLater() was
                // already wired to finished() before start(), so when the blocked
                // SOAP call eventually unblocks, finished() cleans up both the
                // worker and the thread; a subsequent probe() gets a fresh thread.
                logWarning(QStringLiteral("UPnP: worker did not finish in %1 ms; "
                                          "detaching thread rather than terminating")
                               .arg(kShutdownWaitMs));
            } else {
                delete thread;
            }
        } else {
            delete thread;
        }
    }
    m_worker = nullptr;
    m_ready = false;
    m_probing = false;
    m_pinholesAvailable = false;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void UPnPBackend::ensureThread()
{
    if (m_worker != nullptr && m_thread != nullptr)
        return;

    ++m_gen;
    const uint64_t gen = m_gen;

    m_thread = new QThread;
    m_worker = new UPnPWorker;
    m_worker->moveToThread(m_thread);
    // The worker belongs to the thread, so it must be destroyed there.
    // Wire m_thread's own deleteLater before start() so detaching a hung thread
    // on shutdown timeout has no TOCTOU race with finished().
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);

    connect(m_worker, &UPnPWorker::discovered, this,
            [this, gen](bool ok, const QString& detail, const Address& externalAddress,
                        bool pinholesAvailable) {
                if (gen != m_gen)
                    return;
                m_ready = ok;
                m_pinholesAvailable = ok && pinholesAvailable;
                if (ok && !externalAddress.isNull())
                    emit externalAddressLearned(externalAddress);
                if (m_probing) {
                    m_probing = false;
                    emit probeFinished(ok, detail);
                }
            });

    connect(m_worker, &UPnPWorker::mapped, this,
            [this, gen](const PortMapping& mapping, bool ok, const QString& error) {
                if (gen != m_gen)
                    return;
                emit mappingResult(mapping, ok, error);
            });

    m_thread->setObjectName(QStringLiteral("UPnP-Worker"));
    m_thread->start();
}

} // namespace eMule
