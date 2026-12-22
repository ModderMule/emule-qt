// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;

import org.appwork.utils.net.throttledconnection.ThrottledConnection;

/**
 * The daemon's download speed limit over all open tasks (op "rate", bytes/s, 0 = none). Each HTTP
 * connection gets a share: a connection that used less than its share last round keeps what it
 * used plus room to grow, the rest is split among the others (water-filling). JD's own
 * DownloadSpeedManager splits evenly every 2 s and writes 0 without a JD limit; OpenTask writes
 * these shares far more often, so its writes don't matter.
 */
final class DownloadRate {
    /** room a connection gets over what it used: half, at least this */
    private static final int MIN_ROOM = 64 << 10;
    /** a share is recomputed this often: JD's throttle grants a second's worth at once, a
     * shorter round reads a throttled connection as idle (was 500 ms: shares shrank to nothing) */
    private static final long ROUND_NS = 2000L * 1000000L;

    private static volatile long limit;
    private static long roundAt;
    /** false: roundAt means nothing yet (nanoTime may be negative) */
    private static boolean hasRound;
    private static Map<ThrottledConnection, Integer> shares = new IdentityHashMap<ThrottledConnection, Integer>();
    /** connection → (bytes transferred, share) at the last round */
    private static final Map<ThrottledConnection, long[]> LAST = new IdentityHashMap<ThrottledConnection, long[]>();
    /** the connections of each running open task */
    private static final Map<Long, List<ThrottledConnection>> TASKS = new HashMap<Long, List<ThrottledConnection>>();

    private DownloadRate() {
    }

    static synchronized void set(final long bytesPerSec) {
        final long to = Math.max(0, bytesPerSec);
        if (limit <= 0) {
            hasRound = false;   // a limit from now on: split at the next ask
        } else if (to > 0 && to != limit) {
            // another limit: the shares follow at once, the round's use counts stay
            for (final Map.Entry<ThrottledConnection, Integer> e : shares.entrySet()) {
                final double part = e.getValue().doubleValue() * to / limit;
                e.setValue(Integer.valueOf((int) Math.min(Integer.MAX_VALUE, Math.max(1, part))));
            }
        }
        limit = to;
    }

    static boolean limited() {
        return limit > 0;
    }

    /** Task @p task's connections now; null or empty: it has none (ended, not opened yet). */
    static synchronized void report(final long task, final List<ThrottledConnection> conns) {
        if (conns == null || conns.isEmpty()) {
            TASKS.remove(task);
        } else {
            TASKS.put(task, new ArrayList<ThrottledConnection>(conns));
        }
    }

    /** @p c's share, bytes/s; 0: no limit. */
    static synchronized int shareOf(final ThrottledConnection c) {
        final long to = limit;
        if (to <= 0) {
            shares.clear();
            LAST.clear();
            return 0;
        }
        final long now = System.nanoTime();
        if (!hasRound || now - roundAt >= ROUND_NS) {
            final long ns = hasRound ? now - roundAt : 0;
            hasRound = true;
            roundAt = now;
            shares = split(to, ns);
        }
        final Integer s = shares.get(c);
        // new since the round: an even part until the next one
        return s != null ? s.intValue() : (int) Math.min(Integer.MAX_VALUE, Math.max(1, to / (shares.size() + 1)));
    }

    /** The water-fill over every running connection; @p ns since the last round. */
    private static Map<ThrottledConnection, Integer> split(final long to, final long ns) {
        final List<ThrottledConnection> all = new ArrayList<ThrottledConnection>();
        for (final List<ThrottledConnection> l : TASKS.values()) {
            all.addAll(l);
        }
        // demand: what it used, when it stayed well under its share; else it may take any
        final Map<ThrottledConnection, Long> want = new IdentityHashMap<ThrottledConnection, Long>();
        final Map<ThrottledConnection, long[]> seen = new IdentityHashMap<ThrottledConnection, long[]>();
        for (final ThrottledConnection c : all) {
            final long done = c.transfered();
            final long[] prev = LAST.get(c);
            seen.put(c, new long[] { done, 0 });
            if (prev == null || ns <= 0 || ns > 5L * ROUND_NS) {
                continue;   // new or after a pause: unbounded
            }
            final long used = Math.max(0, done - prev[0]) * 1000000000L / ns;
            // well under its share (a slow server): what it used and room to grow
            if (prev[1] > 0 && used * 2 < prev[1]) {
                want.put(c, used + Math.max(MIN_ROOM, used / 2));
            }
        }
        final Map<ThrottledConnection, Integer> out = new IdentityHashMap<ThrottledConnection, Integer>();
        final List<ThrottledConnection> open = new ArrayList<ThrottledConnection>(all);
        long left = to;
        boolean moved = true;
        while (moved && !open.isEmpty()) {
            moved = false;
            final long fair = left / open.size();
            for (int i = open.size() - 1; i >= 0; i--) {
                final Long w = want.get(open.get(i));
                if (w != null && w.longValue() < fair) {
                    out.put(open.get(i), Integer.valueOf((int) Math.min(Integer.MAX_VALUE, Math.max(1, w.longValue()))));
                    left -= w.longValue();
                    open.remove(i);
                    moved = true;
                }
            }
        }
        if (!open.isEmpty()) {
            final int each = (int) Math.min(Integer.MAX_VALUE, Math.max(1, left / open.size()));
            for (final ThrottledConnection c : open) {
                out.put(c, Integer.valueOf(each));
            }
        } else if (left > 0 && !out.isEmpty()) {
            // every one under its share: the rest spread over all, a cap below the limit helps no one
            final long extra = left / out.size();
            for (final Map.Entry<ThrottledConnection, Integer> e : out.entrySet()) {
                e.setValue(Integer.valueOf((int) Math.min(Integer.MAX_VALUE, e.getValue().longValue() + extra)));
            }
        }
        LAST.clear();
        for (final Map.Entry<ThrottledConnection, long[]> e : seen.entrySet()) {
            e.getValue()[1] = out.get(e.getKey()).longValue();
            LAST.put(e.getKey(), e.getValue());
        }
        return out;
    }
}
