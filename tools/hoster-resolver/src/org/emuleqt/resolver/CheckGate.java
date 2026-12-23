// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Few link checks per hoster plugin at once, in arrival order, the user's (CheckTask.first)
 * before the others: after a start hundreds of rechecks may wait. The daemon sends a package's checks
 * all together; plugins like K2SApi run every API call under one static lock (unfair, not
 * interruptible), so dozens of check threads there starve an account check or a download open
 * for minutes, cancelled ones included. JD's own LinkChecker checks one batch per host too.
 * Waiting here is interruptible: a cancelled check leaves before it touches the plugin.
 * A check with a turn may take waiting ones into one mass check (claim), as JD's LinkChecker does.
 */
final class CheckGate {
    /** Checks of one plugin inside JD code at once. */
    static final int PER_HOST = 2;
    /** Links in one mass check: XFS's API takes 50 a request (JD's rounds: 100). */
    static final int BATCH = 50;

    private static final Map<String, CheckGate> GATES = new ConcurrentHashMap<String, CheckGate>();

    private int free = PER_HOST;
    private final List<CheckTask> waiting = new ArrayList<CheckTask>();

    private CheckGate() {
    }

    /** @p url's plugin gate; null: none (generic or unknown plugin). */
    static CheckGate of(final String url) {
        final String host = url == null ? null : Jd.match(url);
        if (host == null || Jd.DIRECT_HTTP.equals(host)) {
            return null;
        }
        return GATES.computeIfAbsent(host, h -> new CheckGate());
    }

    /** Waits for a turn (true; leave() after) or for a check with a turn to claim @p t (false). */
    synchronized boolean enter(final CheckTask t) throws InterruptedException {
        int at = waiting.size();
        while (t.first && at > 0 && !waiting.get(at - 1).first) {
            at--;
        }
        waiting.add(at, t);
        try {
            while (true) {
                if (t.claimed) {
                    return false;
                }
                if (free > 0 && waiting.get(0) == t) {
                    waiting.remove(0);
                    free--;
                    return true;
                }
                wait();
            }
        } catch (final InterruptedException e) {
            waiting.remove(t);
            notifyAll();
            throw e;
        }
    }

    synchronized void leave() {
        free++;
        notifyAll();
    }

    /** Takes up to @p max waiting checks that may join a mass check, oldest first. */
    synchronized List<CheckTask> claim(final int max) {
        final List<CheckTask> out = new ArrayList<CheckTask>();
        for (final Iterator<CheckTask> it = waiting.iterator(); it.hasNext() && out.size() < max;) {
            final CheckTask t = it.next();
            if (t.single || t.cancelled.get()) {
                continue;
            }
            it.remove();
            t.claimed = true;
            out.add(t);
        }
        if (!out.isEmpty()) {
            notifyAll();
        }
        return out;
    }
}
