// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

import jd.controlling.accountchecker.AccountCheckerThread;
import jd.http.Browser;
import jd.http.Cookie;
import jd.http.Cookies;
import jd.http.Request;
import jd.plugins.AccountInfo;
import jd.plugins.PluginForHost;

import org.jdownloader.plugins.controller.PluginClassLoader;
import org.jdownloader.plugins.controller.host.LazyHostPlugin;

/**
 * uploadSession: the plugin logs in (fetchAccountInfo) and its browser's session goes to the
 * upload worker: cookies, user agent, account properties, the API key when the plugin has one
 * (hoster-upload.local.md §6.2). Cookie values and logins are never logged.
 */
final class UploadSessionTask extends Task {
    private final String host;
    private final Account account;

    UploadSessionTask(final long id, final String host, final Account account) {
        super(id);
        this.host = host;
        this.account = account;
    }

    @Override
    Thread newThread(final Runnable body) {
        // plugins check the thread type: a login runs like JD's account check
        return new AccountCheckerThread() {
            @Override
            public void run() {
                body.run();
            }
        };
    }

    @Override
    void run() throws Throwable {
        SolverAccountsTask.awaitLoaded();
        final LazyHostPlugin lazy = host == null ? null : Jd.hostPlugin(host);
        if (lazy == null || account == null) {
            Out.error(id, "noPlugin", null);
            return;
        }
        // an upload-only login (lockerup's manualOnly hosts)
        if (!lazy.isPremium()) {
            Out.error(id, "noAccounts", null);
            return;
        }
        final PluginClassLoader.PluginClassLoaderChild cl = PluginClassLoader.getInstance().getChild();
        PluginClassLoader.setThreadPluginClassLoaderChild(cl, cl);
        final PluginForHost plugin = lazy.newInstance(cl);
        plugin.setBrowser(GuardedBrowser.of(plugin));
        plugin.setLogger(Jd.quietLog(lazy.getDisplayName()));
        final jd.plugins.Account acc = account.toJd(lazy.getHost());
        // codes (2FA, mail confirm) and login captchas as in accountCheck; no browser login here
        CodeAsker.checking(id, host, acc.getUser());
        PuzzleSolver.checking(plugin, id);
        try {
            final AccountInfo ai;
            try {
                ai = AccountInfos.fetch(plugin, acc);
            } catch (final jd.plugins.PluginException e) {
                if (e instanceof jd.plugins.CaptchaException || e.getLinkStatus() == jd.plugins.LinkStatus.ERROR_CAPTCHA) {
                    if (cancelled.get()) {
                        Out.send(id, "cancelled");
                    } else {
                        Out.error(id, "captcha", PuzzleSolver.outcome(id));
                    }
                } else if (LoginSolver.needsBrowser(plugin)) {
                    Out.error(id, "browserLogin", null);
                } else if (e.getLinkStatus() == jd.plugins.LinkStatus.ERROR_PLUGIN_DEFECT) {
                    Out.error(id, "defect", clip(e.getMessage()));
                } else if (e instanceof jd.plugins.AccountUnavailableException
                        || e.getLinkStatus() == jd.plugins.LinkStatus.ERROR_TEMPORARILY_UNAVAILABLE
                        || e.getLinkStatus() == jd.plugins.LinkStatus.ERROR_HOSTER_TEMPORARILY_UNAVAILABLE) {
                    // host down or busy: says nothing about the login
                    Out.error(id, "unavailable", clip(e.getMessage()));
                } else {
                    // the plugin's reason ("Your login informations are incorrect", ...)
                    Out.error(id, "login", clip(e.getMessage()));
                }
                return;
            }
            if (cancelled.get()) {
                Out.send(id, "cancelled");
                return;
            }
            Debrid.adopt(acc, ai);
            final Browser br = plugin.getBrowser();
            final Map<String, Object> m = Out.event(id, "session");
            m.put("host", lazy.getHost());
            m.put("cookies", cookies(br, Jd.sites(lazy)));
            final String ua = userAgent(br);
            if (ua != null) {
                m.put("userAgent", ua);
            }
            final Map<String, Object> state = Account.state(acc);
            m.put("props", state);
            final String key = apiKey(plugin, acc);
            if (key != null) {
                m.put("apiKey", key);
            }
            // the daemon keeps it like accountCheck's
            m.put("state", state);
            Out.log("upload session for " + lazy.getHost() + ": " + ((List<?>) m.get("cookies")).size() + " cookies"
                    + (key != null ? ", API key" : ""));
            Out.send(m);
        } finally {
            LoginSolver.done(plugin);
            CodeAsker.done();
            PuzzleSolver.done(plugin);
            plugin.clean();
        }
    }

    private static String clip(final String s) {
        if (s == null || s.isBlank()) {
            return null;
        }
        return s.length() > 200 ? s.substring(0, 200) : s;
    }

    /** @p br's cookies of @p sites and their subdomains: {name, value, domain, path, secure}. */
    private static List<Map<String, Object>> cookies(final Browser br, final List<String> sites) {
        final List<Map<String, Object>> out = new ArrayList<Map<String, Object>>();
        if (br == null) {
            return out;
        }
        final Map<String, Cookies> all = br.getCookies();
        final Map<String, Cookies> copy;
        synchronized (all) {
            copy = new HashMap<String, Cookies>(all);
        }
        for (final Map.Entry<String, Cookies> e : copy.entrySet()) {
            if (e.getValue() == null) {
                continue;
            }
            for (final Cookie c : new ArrayList<Cookie>(e.getValue().getCookies())) {
                if (c == null || c.getKey() == null || c.getValue() == null || c.isExpired()) {
                    continue;
                }
                final String domain = c.getDomain() != null && !c.getDomain().isBlank() ? c.getDomain() : e.getKey();
                if (!ofSites(domain, sites) && !ofSites(e.getKey(), sites)) {
                    continue;
                }
                final Map<String, Object> m = new LinkedHashMap<String, Object>();
                m.put("name", c.getKey());
                m.put("value", c.getValue());
                m.put("domain", domain);
                m.put("path", c.getPath() != null && !c.getPath().isEmpty() ? c.getPath() : "/");
                // only over https
                m.put("secure", Boolean.TRUE.equals(c.isSecure()));
                out.add(m);
            }
        }
        return out;
    }

    private static boolean ofSites(final String domain, final List<String> sites) {
        if (domain == null) {
            return false;
        }
        String d = domain.toLowerCase(Locale.ROOT);
        if (d.startsWith(".")) {
            d = d.substring(1);
        }
        for (final String s : sites) {
            if (d.equals(s) || d.endsWith("." + s)) {
                return true;
            }
        }
        return false;
    }

    /** The UA the login sent (last request), else the browser's header. */
    private static String userAgent(final Browser br) {
        if (br == null) {
            return null;
        }
        final Request r = br.getRequest();
        String ua = r != null && r.getHeaders() != null ? r.getHeaders().getValue("User-Agent") : null;
        if (ua == null || ua.isBlank()) {
            ua = br.getHeaders() != null ? br.getHeaders().getValue("User-Agent") : null;
        }
        return ua == null || ua.isBlank() ? null : ua;
    }

    /** XFileSharingProBasic's getAPIKeyFromAccount (any plugin with that method), else null. */
    private static String apiKey(final PluginForHost plugin, final jd.plugins.Account acc) {
        for (Class<?> c = plugin.getClass(); c != null && c != Object.class; c = c.getSuperclass()) {
            try {
                final Method m = c.getDeclaredMethod("getAPIKeyFromAccount", jd.plugins.Account.class);
                m.setAccessible(true);
                final Object v = m.invoke(plugin, acc);
                return v instanceof String && !((String) v).isBlank() ? ((String) v).trim() : null;
            } catch (final NoSuchMethodException e) {
                // look further up
            } catch (final Throwable e) {
                return null;
            }
        }
        return null;
    }
}
