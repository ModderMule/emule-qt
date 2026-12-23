// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;

import jd.controlling.linkchecker.LinkCheckerThread;
import jd.http.Browser;
import jd.http.URLConnectionAdapter;
import jd.plugins.DownloadLink;
import jd.plugins.DownloadLink.AvailableStatus;
import jd.plugins.PluginForHost;
import jd.plugins.download.HashInfo;

/**
 * check: is the file there, its name, size and a checksum the hoster tells. Waiting checks of a
 * plugin that checks many links at once go in one call (JD's LinkChecker), see CheckGate.
 */
final class CheckTask extends Task {
    private final String url;
    private final Account account;
    /** The user waits for it: ahead of the others at the gate. */
    final boolean first;
    /** Taken into another check's mass check (CheckGate.claim; under the gate's lock). */
    volatile boolean claimed;
    /** Checks alone: a mass check left it unchecked. */
    volatile boolean single;
    private final AtomicBoolean answered = new AtomicBoolean(false);
    private volatile CountDownLatch released = new CountDownLatch(1);
    /** The plugin at work: cancel() cuts its connection (a socket read ignores interrupts). */
    private volatile PluginForHost working;

    CheckTask(final long id, final String url, final Account account, final boolean first) {
        super(id);
        this.url = url;
        this.account = account;
        this.first = first;
    }

    @Override
    Thread newThread(final Runnable body) {
        return new LinkCheckerThread() {
            @Override
            public void run() {
                body.run();
            }
        };
    }

    /**
     * A slow page (a body trickling in, JD's per-host request spacing) kept a cancelled check, and
     * its gate turn, for minutes while the daemon sent more: the connection goes, the read fails.
     */
    @Override
    void onCancel() {
        final PluginForHost p = working;
        final Browser br = p == null ? null : p.getBrowser();
        final URLConnectionAdapter con = br == null ? null : br.getHttpConnection();
        if (con != null) {
            try {
                con.disconnect();
            } catch (final Throwable ignore) {
                // gone already
            }
        }
    }

    @Override
    void run() throws Throwable {
        AddressGuard.takeBlocked(Thread.currentThread());
        try {
            final CheckGate gate = CheckGate.of(url);
            if (gate == null) {
                check(null);
                return;
            }
            while (true) {
                released = new CountDownLatch(1);
                claimed = false;
                final boolean turn;
                try {
                    turn = gate.enter(this);
                } catch (final InterruptedException e) {
                    answer(Out.event(id, "cancelled"));
                    return;
                }
                if (!turn) {
                    // in another check's mass check: its answer, else given back to check alone
                    try {
                        released.await();
                    } catch (final InterruptedException e) {
                        answer(Out.event(id, "cancelled"));
                        return;
                    }
                    if (answered.get()) {
                        return;
                    }
                    continue;
                }
                try {
                    check(gate);
                } finally {
                    gate.leave();
                }
                return;
            }
        } finally {
            AddressGuard.takeBlocked(Thread.currentThread());
        }
    }

    /** Sends @p m unless this check was answered (by its own thread or a mass check). */
    private void answer(final Map<String, Object> m) {
        if (answered.compareAndSet(false, true)) {
            Out.send(m);
        }
    }

    /** After a mass check: answered, else this check goes alone. */
    private void giveBack() {
        single = true;
        released.countDown();
    }

    private void check(final CheckGate gate) throws Throwable {
        if (cancelled.get()) {
            answer(Out.event(id, "cancelled"));
            return;
        }
        DownloadLink link = crawlOne();
        if (link == null) {
            return;
        }
        if (gate != null && !single) {
            if (account != null) {
                account.registered(link.getHost());
            }
            final PluginForHost plugin = Jd.newPlugin(link);
            working = plugin;
            try {
                // JD's LinkChecker: one checkLinks for the waiting links of a plugin that takes many
                if (plugin.internal_supportsMassLinkcheck()) {
                    final List<CheckTask> more = gate.claim(CheckGate.BATCH - 1);
                    if (!more.isEmpty() && massCheck(plugin, link, more)) {
                        return;
                    }
                }
            } finally {
                working = null;
                plugin.clean();
            }
            single = true;
            link = crawlOne();   // fresh: a mass check may have set its state
            if (link == null) {
                return;
            }
        }
        checkAlone(link);
    }

    /** This check's one link; null: answered (cancelled, gone, a folder). */
    private DownloadLink crawlOne() throws InterruptedException {
        final List<DownloadLink> links = Jd.crawl(url);
        if (cancelled.get()) {
            answer(Out.event(id, "cancelled"));
            return null;
        }
        if (links.isEmpty()) {
            answer(Out.event(id, "gone"));
            return null;
        }
        if (links.size() > 1) {
            // a folder: the daemon asks expand
            final Map<String, Object> m = Out.event(id, "folder");
            m.put("count", links.size());
            answer(m);
            return null;
        }
        return links.get(0);
    }

    /**
     * One checkLinks for @p mine and the @p claimed checks of the same plugin: each found or gone;
     * the rest (unchecked, the call failed) gives back, to go alone. True: @p mine answered.
     */
    private boolean massCheck(final PluginForHost plugin, final DownloadLink mine, final List<CheckTask> claimed) {
        final Map<CheckTask, DownloadLink> batch = new LinkedHashMap<CheckTask, DownloadLink>();
        batch.put(this, mine);
        try {
            for (final CheckTask t : claimed) {
                final DownloadLink l;
                try {
                    l = t.crawlOne();
                } catch (final InterruptedException e) {
                    return false;   // this check was cancelled: crawlOne below says so
                }
                if (l == null) {
                    continue;
                }
                if (!mine.getHost().equals(l.getHost())) {
                    continue;
                }
                if (t.account != null) {
                    t.account.registered(l.getHost());
                }
                batch.put(t, l);
            }
            if (batch.size() < 2) {
                return false;
            }
            boolean ok;
            try {
                ok = plugin.checkLinks(batch.values().toArray(new DownloadLink[0]));
            } catch (final Throwable e) {
                Out.log("mass check " + plugin.getHost() + " failed: " + e.getClass().getSimpleName());
                ok = false;
            }
            final String refused = AddressGuard.takeBlocked(Thread.currentThread());
            if (refused != null) {
                for (final CheckTask t : batch.keySet()) {
                    t.answer(Jd.errorEvent(t.id, "private", refused));
                }
                return true;
            }
            if (!ok || cancelled.get()) {
                return false;
            }
            int done = 0;
            for (final Map.Entry<CheckTask, DownloadLink> e : batch.entrySet()) {
                final CheckTask t = e.getKey();
                final DownloadLink l = e.getValue();
                final AvailableStatus st = l.getAvailableStatus();
                if (t.cancelled.get()) {
                    t.answer(Out.event(t.id, "cancelled"));
                } else if (st == AvailableStatus.TRUE) {
                    t.answer(t.foundEvent(plugin, l));
                } else if (st == AvailableStatus.FALSE) {
                    t.answer(Out.event(t.id, "gone"));
                } else {
                    continue;
                }
                ++done;
            }
            Out.log("mass check " + plugin.getHost() + ": " + done + "/" + batch.size() + " links");
            return answered.get();
        } finally {
            for (final CheckTask t : claimed) {
                t.giveBack();
            }
        }
    }

    private void checkAlone(final DownloadLink link) throws Throwable {
        if (account != null) {
            account.registered(link.getHost());
        }
        final PluginForHost plugin = Jd.newPlugin(link);
        working = plugin;
        try {
            if (cancelled.get()) {
                answer(Out.event(id, "cancelled"));
                return;
            }
            final AvailableStatus st;
            try {
                st = plugin.checkLink(link);
            } catch (final Throwable e) {
                if (blocked()) {
                    return;
                }
                throw e;
            }
            if (st != AvailableStatus.TRUE && blocked()) {
                return;
            }
            if (st == AvailableStatus.FALSE) {
                answer(Out.event(id, "gone"));
                return;
            }
            answer(foundEvent(plugin, link));
        } finally {
            working = null;
            plugin.clean();
        }
    }

    /** found, with whether this login resumes @p link. */
    private Map<String, Object> foundEvent(final PluginForHost plugin, final DownloadLink link) {
        final Map<String, Object> m = found(id, link);
        final Boolean resumable = Jd.resumable(plugin, link, typed(account, link.getHost()));
        if (resumable != null) {
            m.put("resumable", resumable);
        }
        return m;
    }

    /** A request was refused (AddressGuard): sends error "private". */
    private boolean blocked() {
        final String host = AddressGuard.takeBlocked(Thread.currentThread());
        if (host == null) {
            return false;
        }
        answer(Jd.errorEvent(id, "private", host));
        return true;
    }

    /** @p account for isResumeable: its type as the daemon knows it when no check of this run set one. */
    private static jd.plugins.Account typed(final Account account, final String host) {
        if (account == null) {
            return null;
        }
        final jd.plugins.Account acc = account.toJd(host);
        if (account.premium && acc.getType() != jd.plugins.Account.AccountType.PREMIUM
                && acc.getType() != jd.plugins.Account.AccountType.LIFETIME) {
            // a copy: the plugin sets the shared one's type at its login
            final jd.plugins.Account copy = new jd.plugins.Account(acc.getUser(), "");
            copy.setHoster(host);
            copy.setType(jd.plugins.Account.AccountType.PREMIUM);
            return copy;
        }
        return acc;
    }

    static Map<String, Object> found(final long id, final DownloadLink link) {
        final Map<String, Object> m = Out.event(id, "found");
        m.put("url", link.getPluginPatternMatcher());
        m.put("host", link.getHost());
        if (link.getName() != null) {
            m.put("name", link.getName());
        }
        final long size = link.getVerifiedFileSize() > 0 ? link.getVerifiedFileSize() : link.getKnownDownloadSize();
        if (size > 0) {
            m.put("size", size);
        }
        putHash(m, link.getHashInfo());
        return m;
    }

    /** A checksum the hoster tells: checked, not verified (alias.md §5 rule 5). */
    static void putHash(final Map<String, Object> m, final HashInfo h) {
        if (h != null && h.getHash() != null && h.isTrustworthy()) {
            m.put("hashType", h.getType().name().toLowerCase(java.util.Locale.ROOT));
            m.put("hash", h.getHash());
        }
    }
}
