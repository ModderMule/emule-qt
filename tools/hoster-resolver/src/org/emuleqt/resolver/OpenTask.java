// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.io.File;
import java.util.List;
import java.util.Map;

import jd.controlling.downloadcontroller.AccountCache.CachedAccount;
import jd.controlling.downloadcontroller.DownloadLinkCandidate;
import jd.controlling.downloadcontroller.DownloadWatchDog;
import jd.controlling.downloadcontroller.SingleDownloadController;
import jd.plugins.AccountInfo;
import jd.plugins.CaptchaException;
import jd.plugins.DownloadLink;
import jd.plugins.LinkStatus;
import jd.plugins.MultiHostHost;
import jd.plugins.FilePackage;
import jd.plugins.PluginException;
import jd.plugins.PluginForHost;
import jd.plugins.PluginProgress;
import jd.plugins.download.DownloadInterface;

import org.jdownloader.captcha.blacklist.CaptchaBlackList;
import org.jdownloader.captcha.v2.Challenge;
import org.jdownloader.plugins.CaptchaStepProgress;
import org.jdownloader.plugins.SleepPluginProgress;
import org.jdownloader.plugins.controller.LazyPlugin;
import org.jdownloader.plugins.controller.host.LazyHostPlugin;

/**
 * open: the hoster's file into <path>/data.part, the way JD writes it (way A of note §5).
 * The daemon reads the part file as it grows and verifies it under the root.
 */
final class OpenTask extends Task {
    /** Fixed file name inside the task dir, so the daemon knows the part file up front. */
    static final String DATA = "data";

    private final String url;
    private final Account account;
    private final Account via;   ///< a multi-hoster that downloads the link instead; null: the hoster itself
    private final File dir;
    private final long have;
    private static final Map<DownloadLink, Long> BY_LINK = new java.util.concurrent.ConcurrentHashMap<DownloadLink, Long>();
    private volatile Driver driver;
    private volatile DownloadLink link;
    private String lastStatus;
    private String lastServer;
    /** The download is not written to data.part in file order (HLS/DASH through ffmpeg): bytes come with the done. */
    private volatile boolean muxed;
    /** ffmpeg was asked for once (Tools.request) */
    private boolean toolsAsked;

    /** The transfer waits once this many bytes of the file are in; 0: never (a proxy's paid pieces). */
    private volatile long limit;

    void setLimit(final long to) {
        limit = Math.max(0, to);
    }

    /** The open task that downloads @p dl, for a puzzle it raises. */
    static Long taskOfLink(final DownloadLink dl) {
        return BY_LINK.get(dl);
    }

    OpenTask(final long id, final String url, final Account account, final Account via, final String path, final long have) {
        super(id);
        this.url = url;
        this.account = account;
        this.via = via;
        this.dir = new File(path);
        this.have = Math.max(0, have);
    }

    @Override
    Thread newThread(final Runnable body) {
        // crawl on a plain thread; the download itself runs on Driver, a SingleDownloadController
        return new Thread(body, "resolver-open-" + id);
    }

    @Override
    void run() throws Throwable {
        SolverAccountsTask.awaitLoaded();
        status("link");
        final List<DownloadLink> links = Jd.crawl(url);
        if (cancelled.get()) {
            Out.send(id, "cancelled");
            return;
        }
        if (links.size() != 1) {
            if (links.isEmpty()) {
                Out.send(id, "gone");
            } else {
                Out.error(id, "folder", null);
            }
            return;
        }
        link = links.get(0);
        // JD clears its captcha blacklist only when its download watchdog stops, which never runs
        // here: a browser puzzle (BLOCK_HOSTER) would skip every later puzzle of that hoster. The
        // daemon decides what to skip, so each open starts without it.
        CaptchaBlackList.getInstance().onDownloadWatchdogStateIsStopped();
        BY_LINK.put(link, id);
        try {
            download();
        } finally {
            BY_LINK.remove(link);
            DownloadRate.report(id, null);
        }
    }

    private void download() throws Throwable {
        dir.mkdirs();
        final FilePackage fp = FilePackage.getInstance();
        fp.setDownloadDirectory(dir.getAbsolutePath());
        fp.add(link);
        link.setInternalTmpFilename(DATA);
        // one connection per file: the daemon reads data.part in order (resume, hashing, feed).
        // Maybe later (not planned): several connections per file, only for hosters known to
        // answer range requests, capped by the plugin's max chunks (k2s premium: up to 10).
        // JD itself uses 1 by default (GeneralSettings.maxChunksPerFile = 1).
        link.setChunks(1);
        // have: the daemon wrote the front of data.part; JD resumes from the last byte index
        final File part = new File(dir, DATA + ".part");
        if (have > 0 && part.length() >= have) {
            link.setChunksProgress(new long[] { have - 1 });
        } else {
            link.setChunksProgress(null);
        }
        PluginForHost proto = link.getDefaultPlugin();
        LazyHostPlugin viaPlugin = null;
        // a plugin without accounts: the login is for uploads only
        jd.plugins.Account acc = account == null || !proto.isPremiumEnabled() ? null : account.toJd(proto.getHost());
        if (via != null) {
            // the multi-hoster's plugin downloads the link with its account (JD's handleMultiHost)
            viaPlugin = Jd.hostPlugin(via.host);
            if (viaPlugin == null || !viaPlugin.hasFeature(LazyPlugin.FEATURE.MULTIHOST)) {
                Out.error(id, "noPlugin", via.host);
                return;
            }
            acc = via.toJd(viaPlugin.getHost());
            status("hosterAccount");
            CodeAsker.checking(id, via.host, acc.getUser());
            final AccountInfo ai;
            try {
                ai = Debrid.ensure(viaPlugin, acc);
            } catch (final Throwable e) {
                Out.send(Jd.failure(id, e));
                return;
            }
            final MultiHostHost mh = ai.getMultihostSupportedHost(link.getHost());
            if (mh == null || !Debrid.working(mh)) {
                Out.error(id, "unsupported", link.getHost());
                return;
            }
            proto = viaPlugin.getPrototype(null);
        }
        final CachedAccount ca = new CachedAccount(link.getHost(), acc, proto);
        // the thread's selector: browsers made on it (YouTube) take the route from there
        final DownloadLinkCandidate cand = new DownloadLinkCandidate(link, true, ca, new RouteSelector(), false);
        final Driver d = new Driver(cand, acc, viaPlugin, id, via != null ? via.host : link.getHost());
        driver = d;
        link.setDownloadLinkController(d);
        d.setSessionDownloadDirectory(dir.getAbsolutePath());
        d.setDaemon(true);
        d.start();
        long lastBytes = -1;
        String lastWait = null;
        // have > 0: where the bytes start, once JD decided (resumed from have, or from 0)
        Long from = have > 0 ? null : Long.valueOf(0);
        boolean fromSent = have == 0;
        boolean told = false;
        boolean muxedSent = false;
        boolean resumableSent = false;
        while (d.isAlive()) {
            // a limit: throttled as soon as the transfer opens, then often enough near it
            final long tick = System.nanoTime() + (limit > 0 ? 200 : 500) * 1000000L;
            while (d.isAlive() && System.nanoTime() < tick) {
                final long to = limit;
                // a speed limit: JD's speed manager writes 0 to each connection every 2 s
                d.join(to > 0 ? 5 : DownloadRate.limited() ? 10 : 100);
                throttle(d.downloadInterface(), part);
            }
            final DownloadInterface di = d.downloadInterface();
            if (di != null && !told) {
                told = true;
                muxed = !inOrder(di, part);
                Out.log("download interface " + di.getClass().getSimpleName() + (muxed ? ", muxed" : ""));
            }
            if (from == null && di != null) {
                final long[] cp = link.getChunksProgress();
                if (di.isResumedDownload()) {
                    // JD may start up to 1 KiB before have; from have on the bytes are new
                    from = Long.valueOf(have);
                } else if (cp != null && cp.length == 1 && cp[0] + 1 + 4096 < have) {
                    // a virgin start reset the progress: the hoster cannot resume
                    from = Long.valueOf(0);
                }
            }
            final long bytes = loaded(part);
            if ((bytes != lastBytes && bytes >= 0) || (from != null && !fromSent) || (muxed && !muxedSent)) {
                lastBytes = bytes;
                final Map<String, Object> m = Out.event(id, "progress");
                m.put("bytes", bytes);
                if (muxed) {
                    m.put("muxed", true);
                    muxedSent = true;
                }
                if (from != null && !fromSent) {
                    m.put("from", from);
                    fromSent = true;
                }
                final long total = link.getVerifiedFileSize() > 0 ? link.getVerifiedFileSize() : link.getKnownDownloadSize();
                if (total > 0) {
                    m.put("total", total);
                }
                m.put("path", part.getAbsolutePath());
                if (!resumableSent && di != null && bytes > have && from != null) {
                    // what the transfer showed: resumed, or a range answer to a range request
                    final Boolean r = resumable(di, from);
                    if (r != null) {
                        m.put("resumable", r);
                    }
                    resumableSent = true;
                }
                Out.send(m);
            }
            final PluginProgress pp = link.getPluginProgress();
            final String wait = pp instanceof SleepPluginProgress ? String.valueOf(pp.getCurrent() / 1000) : null;
            if (wait != null && !wait.equals(lastWait)) {
                final Map<String, Object> m = Out.event(id, "wait");
                m.put("seconds", pp.getCurrent() / 1000);
                m.put("reason", "timer");
                Out.send(m);
            }
            lastWait = wait;
            if (wait == null) {
                status(step(pp, di, acc != null, bytes), server(di));
            }
        }
        link.setDownloadLinkController(null);
        if (cancelled.get()) {
            Out.send(id, "cancelled");
            return;
        }
        if (d.failure != null && d.blocked != null) {
            // failed after a redirect or a request to a non-public address was refused
            Out.error(id, "private", d.blocked);
            return;
        }
        if (d.failure != null && Tools.missing(d.failure)) {
            // HLS/DASH without ffmpeg: the daemon fetches it, then the plugin runs again
            if (!toolsAsked) {
                toolsAsked = true;
                status("ffmpeg");
                if (Tools.request(this)) {
                    Out.log("ffmpeg there now, opening again");
                    download();
                    return;
                }
                if (cancelled.get()) {
                    Out.send(id, "cancelled");
                    return;
                }
            }
            Out.error(id, "ffmpeg", Tools.lastError() != null ? Tools.lastError() : "missing");
            return;
        }
        if (d.failure != null) {
            // JD's own check of the hoster's checksum failed: the bytes are bad, not the link
            final jd.plugins.download.HashResult hr = d.getHashResult();
            if (hr != null && !hr.match() && hr.getHashInfo() != null && hr.getHashInfo().isTrustworthy()) {
                Out.error(id, "hash", hr.getHashInfo().getType().name().toLowerCase(java.util.Locale.ROOT));
                return;
            }
            Out.send(Jd.failure(id, d.failure));
            return;
        }
        // JD renames data.part to data on success
        final File done = new File(dir, DATA);
        if (!done.isFile() && !part.isFile()) {
            // written whole under its own name (TextDownloader: a YouTube description, #344)
            for (final String name : new String[] { link.getFileOutput(), link.getName() == null ? null : new File(dir, link.getName()).getPath() }) {
                final File f = name == null ? null : new File(name);
                if (f != null && f.isFile() && dir.equals(f.getParentFile()) && f.renameTo(done)) {
                    break;
                }
            }
        }
        final File out = done.isFile() ? done : part;
        final Map<String, Object> m = Out.event(id, "done");
        m.put("size", out.length());
        m.put("path", out.getAbsolutePath());
        if (link.getName() != null) {
            m.put("name", link.getName());
        }
        m.put("resumed", d.resumedHere);
        if (have > 0) {
            m.put("from", d.resumedHere ? have : 0L);
        }
        CheckTask.putHash(m, link.getHashInfo());
        Out.send(m);
    }

    /**
     * What the plugin does before bytes flow, for the GUI's status: "hoster", "hosterAccount" (pages,
     * a login), "puzzle", "connect" (the transfer opens), "transfer" (bytes come).
     */
    private String step(final PluginProgress pp, final DownloadInterface di, final boolean account, final long bytes) {
        if (pp instanceof CaptchaStepProgress) {
            return "puzzle";
        }
        if (di == null) {
            return account ? "hosterAccount" : "hoster";
        }
        return bytes > have ? "transfer" : "connect";
    }

    /** Sends a status when it changed. */
    private void status(final String text) {
        status(text, null);
    }

    /** Sends a status when it or the download server changed; @p server: the host the bytes come from. */
    private void status(final String text, final String server) {
        if (text.equals(lastStatus) && (server == null || server.equals(lastServer))) {
            return;
        }
        lastStatus = text;
        final Map<String, Object> m = Out.event(id, "status");
        m.put("text", text);
        if (server != null) {
            lastServer = server;
            m.put("host", server);
        }
        Out.send(m);
    }

    /**
     * Holds the transfer at the limit: the connection stays open, read at a byte a second. JD's
     * throttle grants a second's worth at once, so near the limit it gets what is left to it.
     * The daemon's speed limit (DownloadRate) on top: the tighter of both.
     */
    private void throttle(final DownloadInterface di, final File part) {
        if (di == null) {
            DownloadRate.report(id, null);
            return;
        }
        // muxed (HLS through ffmpeg): no position limit, the speed limit holds where JD's connections read
        final long to = muxed ? 0 : limit;
        final long left = to <= 0 ? Long.MAX_VALUE : to - loaded(part);
        final int rate = left > (64L << 20) ? 0 : left <= 0 ? 1 : (int) Math.max(left, 64 << 10);
        try {
            final List<org.appwork.utils.net.throttledconnection.ThrottledConnection> conns = di.getManagedConnetionHandler().getConnections();
            DownloadRate.report(id, conns);
            for (final org.appwork.utils.net.throttledconnection.ThrottledConnection c : conns) {
                final int speed = DownloadRate.shareOf(c);
                c.setLimit(rate == 0 ? speed : speed == 0 ? rate : Math.min(rate, speed));
            }
        } catch (final Throwable ignore) {
            // not an HTTP transfer
        }
    }

    /** Whether the hoster resumes, as this transfer shows; null: it doesn't show. */
    private Boolean resumable(final DownloadInterface di, final Long from) {
        if (have > 0) {
            return from.longValue() == have;
        }
        if (!(di instanceof jd.plugins.download.raf.OldRAFDownload)) {
            return null;
        }
        if (!((jd.plugins.download.raf.OldRAFDownload) di).isRangeRequestSupported()) {
            return Boolean.FALSE;   // the plugin, or an answer that can't be ranged
        }
        try {
            final org.appwork.utils.net.httpconnection.HTTPConnection c = di.getConnection();
            return c != null && c.getRange() != null ? Boolean.TRUE : null;
        } catch (final Throwable e) {
            return null;
        }
    }

    /** The host of the transfer's connection (after redirects), null before it opens. */
    private static String server(final DownloadInterface di) {
        try {
            final org.appwork.utils.net.httpconnection.HTTPConnection c = di != null ? di.getConnection() : null;
            final java.net.URL u = c != null ? c.getURL() : null;
            final String h = u != null ? u.getHost() : null;
            return h == null || h.isEmpty() ? null : h.toLowerCase(java.util.Locale.ROOT);
        } catch (final Throwable e) {
            return null;
        }
    }

    /**
     * The bytes land in @p part in file order: a plain transfer (RAF, HTTP, raw segments) into our
     * part file. HLS (ffmpeg), DASH (streams merged at the end) and the like write elsewhere.
     */
    private static boolean inOrder(final DownloadInterface di, final File part) {
        if (!(di instanceof jd.plugins.download.raf.OldRAFDownload || di instanceof jd.plugins.download.raf.HTTPDownloader
                || di instanceof org.jdownloader.downloader.segment.SegmentDownloader)) {
            return false;
        }
        try {
            final jd.plugins.download.Downloadable d = di.getDownloadable();
            return d != null && new File(d.getFileOutputPart()).getCanonicalFile().equals(part.getCanonicalFile());
        } catch (final Throwable e) {
            return true;   // unknown: as before
        }
    }

    @Override
    void onCancel() {
        final Driver d = driver;
        if (d != null) {
            d.stopNow();
        }
    }

    /** Bytes on disk from the front: JD's last loaded index + 1, else the part file size; muxed: none before the done. */
    private long loaded(final File part) {
        if (muxed) {
            return 0;
        }
        final DownloadLink l = link;
        final long[] cp = l == null ? null : l.getChunksProgress();
        if (cp != null && cp.length == 1 && cp[0] >= 0) {
            return Math.min(cp[0] + 1, part.length());
        }
        return part.isFile() ? part.length() : 0;
    }

    /**
     * SingleDownloadController with the steps of its private download() (321-462), without the
     * watchdog's queue, the download list and the link collector (note §6).
     */
    private static final class Driver extends SingleDownloadController {
        /** captchas per open while automatic solvers answer wrong */
        private static final int CAPTCHA_TRIES = 3;
        private final jd.plugins.Account acc;
        private final java.util.concurrent.atomic.AtomicBoolean abort = new java.util.concurrent.atomic.AtomicBoolean(false);
        private volatile PluginForHost plugin;
        volatile Throwable failure;
        volatile boolean resumedHere;
        volatile String blocked;   ///< a host AddressGuard refused

        private final LazyHostPlugin via;
        private final long task;
        private final String loginHost;   ///< whose login a confirmation code is for
        private final org.appwork.utils.logging2.LogInterface log;

        Driver(final DownloadLinkCandidate cand, final jd.plugins.Account acc, final LazyHostPlugin via, final long task,
                final String loginHost) {
            super(cand, DownloadWatchDog.getInstance());
            this.acc = acc;
            this.via = via;
            this.task = task;
            this.loginHost = loginHost;
            this.log = Jd.quietLog(cand.getLink().getHost());
        }

        /**
         * JD sets its logger in the run() replaced here and takes none from outside. Without one
         * PluginForHost.setHasCaptcha throws a NullPointerException when a login that should need no
         * captcha (premium) gets one.
         */
        @Override
        public org.appwork.utils.logging2.LogInterface getLogger() {
            // null while the super constructor runs
            return log;
        }

        @Override
        public PluginForHost getProcessingPlugin() {
            return plugin;
        }

        @Override
        public boolean isAborting() {
            return abort.get();
        }

        @Override
        public boolean isActive() {
            return plugin != null;
        }

        DownloadInterface downloadInterface() {
            final PluginForHost p = plugin;
            return p == null ? null : p.getDownloadInterface();
        }

        void stopNow() {
            abort.set(true);
            final PluginForHost p = plugin;
            final DownloadInterface di = p == null ? null : p.getDownloadInterface();
            if (di != null) {
                try {
                    di.stopDownload();
                } catch (final Throwable ignore) {
                }
            }
            interrupt();
        }

        @Override
        public void run() {
            final DownloadLink dl = getDownloadLink();
            PluginForHost p = null;
            if (acc != null) {
                CodeAsker.checking(task, loginHost, acc.getUser());
            }
            try {
                for (int attempt = 1;; attempt++) {
                    failure = null;
                    try {
                        p = via == null ? Jd.newPlugin(dl) : Jd.newPlugin(dl, via);
                        plugin = p;
                        dl.setLivePlugin(p);
                        p.handle(dl, acc);
                        final DownloadInterface di = p.getDownloadInterface();
                        resumedHere = di != null && di.isResumedDownload();
                    } catch (final Throwable e) {
                        failure = e;
                    }
                    final boolean again = captchaResult(p) && attempt < CAPTCHA_TRIES;
                    dl.setLivePlugin(null);
                    if (p != null) {
                        try {
                            p.clean();
                        } catch (final Throwable ignore) {
                        }
                    }
                    plugin = null;
                    p = null;
                    if (!again || abort.get()) {
                        break;
                    }
                    Out.info("captcha for " + dl.getHost() + ": answer refused, trying a new one");
                }
            } finally {
                blocked = AddressGuard.takeBlocked(Thread.currentThread());
                CodeAsker.done();
            }
        }

        /**
         * Tells the solvers whether their answer was right, as JD's download() does (paid ones refund
         * a wrong one). True: an automatic solver's answer was refused before any transfer, worth a
         * new captcha. The user isn't asked over and over: their wrong answer ends the open.
         */
        private boolean captchaResult(final PluginForHost p) {
            if (p == null || abort.get()) {
                return false;
            }
            try {
                final Challenge<?> last = p.getLastestChallengeResponse();
                if (last == null) {
                    return false;
                }
                final Throwable e = failure;
                final boolean refused = e instanceof PluginException
                        && ((PluginException) e).getLinkStatus() == LinkStatus.ERROR_CAPTCHA;
                if (!refused) {
                    p.validateLastChallengeResponse();
                    return false;
                }
                p.invalidateLastChallengeResponse();
                if (e instanceof CaptchaException || !SolverChain.answered(last)) {
                    return false;
                }
                PuzzleSolver.refused(task);
                return p.getDownloadInterface() == null;
            } catch (final Throwable e) {
                Out.log("captcha feedback failed: " + e.getClass().getSimpleName());
                return false;
            }
        }
    }
}
