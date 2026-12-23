// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

import jd.plugins.DownloadLink;

import org.appwork.storage.JSonStorage;
import org.appwork.storage.TypeRef;
import org.jdownloader.plugins.controller.host.LazyHostPlugin;

/**
 * Entry point. Reads the auth token from stdin, connects to the daemon's loopback port
 * (-Demuleqt.port), then reads one JSON request per line and answers with events there
 * (hoster-resolver.local.md §4). Ends when the socket closes, so it dies with the daemon.
 */
public final class ResolverMain {
    /** Bumped when a request or event changes shape. */
    static final int PROTOCOL = 2;

    /** Running tasks by request id, for cancel and answer. */
    static final Map<Long, Task> TASKS = new ConcurrentHashMap<Long, Task>();

    private ResolverMain() {
    }

    public static void main(final String[] args) throws Exception {
        // token first, then stdin is empty: JD code reading the console gets EOF, never a request
        final String token = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8)).readLine();
        System.setIn(new ByteArrayInputStream(new byte[0]));
        final Integer port = Integer.getInteger("emuleqt.port");
        if (token == null || token.isBlank() || port == null) {
            Out.log("no daemon port or token, protocol " + PROTOCOL + " needs both");
            System.exit(2);
        }
        Out.connect(port, token.trim());
        // JD runs outside its updater install here, which AppWorkUtils takes for an IDE: that would pick
        // the new HTTPDownloader (no resume from chunksProgress) and IDE-only checks. Be the
        // release build. Must run before BrowserAdapter loads (its NEW_CORE is final).
        org.appwork.utils.DebugMode.TRUE_IN_IDE_ELSE_FALSE = false;
        // JD's core is Core.jar now, which would make PluginClassLoader want bcprov under ROOT/libs
        // (JD's updater layout). Keep the loose-classes behaviour the driver was made for.
        Jd.notJared();
        Jd.init();
        Tools.init();
        // JD's RemoteAPIController wraps the dialog handler when its class loads, lazily, maybe mid-login
        // (on top of CodeAsker: a code dialog then parks forever). Load it now, under ours; no API port.
        try {
            org.appwork.storage.config.JsonConfig.create(org.jdownloader.api.RemoteAPIConfig.class).setDeprecatedApiEnabled(false);
            org.jdownloader.api.RemoteAPIController.getInstance();
        } catch (final Throwable e) {
            Out.log("JD remote API: " + e);
        }
        PuzzleSolver.install();
        SolverChain.install();
        LoginSolver.install();
        // solver accounts JD saved last run: the daemon sends the current ones
        SolverAccountsTask.clear();
        HeadlessUserIO.install();
        CodeAsker.install();
        Out.log("ready, " + Jd.hostPluginCount() + " host and " + Jd.crawlerPluginCount() + " crawler plugins");
        final BufferedReader in = Out.input();
        String line;
        while ((line = in.readLine()) != null) {
            if (line.isBlank()) {
                continue;
            }
            Map<String, Object> req;
            try {
                req = JSonStorage.restoreFromString(line, TypeRef.MAP);
            } catch (final Throwable e) {
                Out.log("bad request line");
                continue;
            }
            try {
                dispatch(req);
            } catch (final Throwable e) {
                Out.error(num(req.get("id")), "defect", e.getClass().getSimpleName());
            }
        }
        for (final Task t : TASKS.values()) {
            t.cancel();
        }
        System.exit(0);
    }

    static long num(final Object o) {
        return o instanceof Number ? ((Number) o).longValue() : 0;
    }

    static String str(final Object o) {
        return o == null ? null : o.toString();
    }

    @SuppressWarnings("unchecked")
    private static void dispatch(final Map<String, Object> req) {
        final long id = num(req.get("id"));
        final String op = str(req.get("op"));
        if (op == null) {
            Out.error(id, "bad", "no op");
            return;
        }
        switch (op) {
        case "hello": {
            final Map<String, Object> m = Out.event(id, "hello");
            m.put("protocol", PROTOCOL);
            m.put("jdRevision", str(System.getProperty("emuleqt.jdRevision", "?")));
            m.put("hosts", Jd.hostPluginCount());
            m.put("crawlers", Jd.crawlerPluginCount());
            // what this sidecar can do beyond its protocol (older ones send none)
            m.put("deep", true);
            m.put("bind", true);
            m.put("generic", true);
            m.put("debrid", true);
            m.put("accountHosts", true);
            m.put("code", true);
            // takes limit (open tasks stop at a byte) and tells resumable
            m.put("limit", true);
            // takes rate (download speed of all open tasks, bytes/s)
            m.put("rate", true);
            // takes setTools (ffmpeg paths) at run time
            m.put("tools", true);
            // uploadSession: a plugin login's cookies, UA, props for the upload worker
            m.put("uploadSession", true);
            Out.send(m);
            break;
        }
        case "setProxy":
            Jd.setProxy(str(req.get("url")));
            Out.send(id, "ok");
            break;
        case "setBind":
            Jd.setBind(str(req.get("address")));
            Out.send(id, "ok");
            break;
        case "setGeneric":
            Jd.setGeneric(Boolean.TRUE.equals(req.get("on")));
            Out.send(id, "ok");
            break;
        case "setTools":
            Tools.set(str(req.get("ffmpeg")), str(req.get("ffprobe")), str(req.get("error")));
            Out.send(id, "ok");
            break;
        case "setPuzzles":
            PuzzleSolver.setAsk(!"never".equals(str(req.get("mode"))));
            Out.send(id, "ok");
            break;
        case "match": {
            final Map<String, Object> m = Out.event(id, "match");
            final String url = str(req.get("url"));
            final String host = Jd.match(url);
            if (host != null) {
                m.put("host", host);
                // only JD's generic plugin takes it: "file" or "any"
                final String generic = Jd.genericKind(url);
                if (generic != null) {
                    m.put("generic", generic);
                }
                // a hoster's aliases, for account matching
                final LazyHostPlugin hp = Jd.matchHostPlugin(url);
                if (hp != null && host.equals(hp.getDisplayName())) {
                    m.put("sites", Jd.sites(hp));
                }
            }
            Out.send(m);
            break;
        }
        case "sites": {
            final Map<String, Object> m = Out.event(id, "sites");
            final LazyHostPlugin hp = Jd.hostPlugin(str(req.get("host")));
            if (hp != null) {
                m.put("host", hp.getHost());
                m.put("sites", Jd.sites(hp));
            }
            Out.send(m);
            break;
        }
        case "accountHosts":
            // the Add account dialog's list, as JD's: plugins that take a premium account
            Out.send(Jd.accountHosts(id));
            break;
        case "favicon":
            start(new FaviconTask(id, str(req.get("host"))));
            break;
        case "check":
            start(new CheckTask(id, str(req.get("url")), Account.of(req), Boolean.TRUE.equals(req.get("first"))));
            break;
        case "expand":
            start(new ExpandTask(id, str(req.get("url")), Boolean.TRUE.equals(req.get("deep"))));
            break;
        case "container":
            start(new ContainerTask(id, str(req.get("path"))));
            break;
        case "open":
            start(new OpenTask(id, str(req.get("url")), Account.of(req), Account.via(req), str(req.get("path")), num(req.get("have"))));
            break;
        case "limit": {
            final Task t = TASKS.get(num(req.get("task")));
            if (t instanceof OpenTask) {
                ((OpenTask) t).setLimit(num(req.get("to")));
            }
            break;
        }
        case "rate":
            DownloadRate.set(num(req.get("bps")));
            break;
        case "accountCheck":
            start(new AccountTask(id, str(req.get("host")), Account.of(req), Boolean.TRUE.equals(req.get("askLogin"))));
            break;
        case "uploadSession":
            start(new UploadSessionTask(id, str(req.get("host")), Account.of(req)));
            break;
        case "solverAccounts": {
            final List<Map<String, Object>> accs = new ArrayList<Map<String, Object>>();
            if (req.get("accounts") instanceof List) {
                for (final Object o : (List<?>) req.get("accounts")) {
                    if (o instanceof Map) {
                        accs.add((Map<String, Object>) o);
                    }
                }
            }
            start(new SolverAccountsTask(id, accs));
            break;
        }
        case "solveTest":
            start(new SolveTestTask(id, str(req.get("solver")), str(req.get("type")), str(req.get("image"))));
            break;
        case "answer":
            PuzzleSolver.answer(num(req.get("puzzle")), str(req.get("text")));
            break;
        case "answerCode":
            CodeAsker.answer(num(req.get("task")), str(req.get("text")));
            break;
        case "cancel": {
            final Task t = TASKS.get(num(req.get("task")));
            if (t != null) {
                t.cancel();
            } else {
                Out.send(num(req.get("task")), "cancelled");
            }
            break;
        }
        default:
            Out.error(id, "bad", "unknown op");
        }
    }

    private static void start(final Task t) {
        TASKS.put(t.id, t);
        t.begin();
    }

    /** Links as events: {url, name?, size?, host, package?, variants?, variant?} (expand adds dir?); url always http(s) when the plugin has one. */
    static List<Map<String, Object>> describe(final List<DownloadLink> links) {
        final List<Map<String, Object>> out = new ArrayList<Map<String, Object>>();
        for (final DownloadLink dl : links) {
            final Map<String, Object> m = new java.util.LinkedHashMap<String, Object>();
            m.put("url", Variants.httpUrl(dl));
            if (dl.getName() != null) {
                m.put("name", dl.getName());
            }
            if (dl.getKnownDownloadSize() > 0) {
                m.put("size", dl.getKnownDownloadSize());
            }
            m.put("host", dl.getHost());
            final String pkg = Variants.packageName(dl);
            if (pkg != null) {
                m.put("package", pkg);
            }
            Variants.put(m, dl);
            out.add(m);
        }
        return out;
    }
}
