// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.List;
import java.util.Map;

import jd.controlling.linkchecker.LinkCheckerThread;
import jd.plugins.DownloadLink;
import jd.plugins.DownloadLink.AvailableStatus;
import jd.plugins.PluginForHost;
import jd.plugins.download.HashInfo;

/** check: is the file there, its name, size and a checksum the hoster tells. */
final class CheckTask extends Task {
    private final String url;
    private final Account account;

    CheckTask(final long id, final String url, final Account account) {
        super(id);
        this.url = url;
        this.account = account;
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

    @Override
    void run() throws Throwable {
        AddressGuard.takeBlocked(Thread.currentThread());
        try {
            check();
        } finally {
            AddressGuard.takeBlocked(Thread.currentThread());
        }
    }

    private void check() throws Throwable {
        final List<DownloadLink> links = Jd.crawl(url);
        if (cancelled.get()) {
            Out.send(id, "cancelled");
            return;
        }
        if (links.isEmpty()) {
            Out.send(id, "gone");
            return;
        }
        if (links.size() > 1) {
            // a folder: the daemon asks expand
            final Map<String, Object> m = Out.event(id, "folder");
            m.put("count", links.size());
            Out.send(m);
            return;
        }
        final DownloadLink link = links.get(0);
        final PluginForHost plugin = Jd.newPlugin(link);
        try {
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
                Out.send(id, "gone");
                return;
            }
            final Map<String, Object> m = found(id, link);
            final Boolean resumable = Jd.resumable(plugin, link, typed(account, link.getHost()));
            if (resumable != null) {
                m.put("resumable", resumable);
            }
            Out.send(m);
        } finally {
            plugin.clean();
        }
    }

    /** A request was refused (AddressGuard): sends error "private". */
    private boolean blocked() {
        final String host = AddressGuard.takeBlocked(Thread.currentThread());
        if (host == null) {
            return false;
        }
        Out.error(id, "private", host);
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
