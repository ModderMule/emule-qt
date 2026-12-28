// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.Map;

import jd.controlling.accountchecker.AccountCheckerThread;
import jd.plugins.AccountInfo;
import jd.plugins.PluginForHost;

import org.jdownloader.plugins.controller.LazyPlugin;
import org.jdownloader.plugins.controller.PluginClassLoader;
import org.jdownloader.plugins.controller.host.LazyHostPlugin;

/**
 * accountCheck: is a login valid, premium, until when, how much traffic, downloads at once; a
 * solver service's credit.
 */
final class AccountTask extends Task {
    private final String host;
    private final Account account;
    /** the user asked: a browser login goes to them (LoginSolver), else it fails */
    private final boolean askLogin;

    AccountTask(final long id, final String host, final Account account, final boolean askLogin) {
        super(id);
        this.host = host;
        this.account = account;
        this.askLogin = askLogin;
    }

    @Override
    Thread newThread(final Runnable body) {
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
        final Map<String, Object> m = Out.event(id, "account");
        // a browser login (OAuth device flow) goes to the user as a `login` event
        if (askLogin) {
            LoginSolver.checking(plugin, id);
        }
        // a confirmation code (2FA, a "new sign in" mail) always: the GUI shows it like a puzzle
        CodeAsker.checking(id, host, acc.getUser());
        PuzzleSolver.checking(plugin, id);
        try {
            final AccountInfo ai = AccountInfos.fetch(plugin, acc);
            final boolean expired = ai != null && ai.isExpired();
            Debrid.adopt(acc, ai);
            m.put("valid", ai != null && !expired);
            final jd.plugins.Account.AccountType type = acc.getType();
            // login worked, account unusable: a free one the plugin can't use (Real-Debrid), or expired
            if (expired) {
                m.put("unusable", type == jd.plugins.Account.AccountType.FREE ? "free" : "expired");
            }
            // JD's "Unlimited": the site says so, or tells no limit
            if (ai != null && !expired && ai.isUnlimitedTraffic()) {
                m.put("unlimited", true);
            }
            m.put("premium", type == jd.plugins.Account.AccountType.PREMIUM || type == jd.plugins.Account.AccountType.LIFETIME);
            // whether this login resumes at an offset, when the plugin says so without a link
            final Boolean resumable = Jd.resumable(plugin, null, acc);
            if (resumable != null) {
                m.put("resumable", resumable);
            }
            // JD's downloads at once for this account (what fetchAccountInfo set, else the plugin's)
            final Integer max = maxDownloads(plugin, acc);
            if (max != null) {
                m.put("maxDownloads", max);
            }
            if (ai != null && ai.getValidUntil() > 0) {
                m.put("expires", ai.getValidUntil() / 1000);
            }
            if (ai != null && !ai.isUnlimitedTraffic() && ai.getTrafficLeft() >= 0) {
                m.put("trafficLeft", ai.getTrafficLeft());
                if (ai.getTrafficMax() > 0) {
                    m.put("trafficMax", ai.getTrafficMax());
                }
                // bought traffic that never refills by itself
                if (!ai.isTrafficRefill()) {
                    m.put("noRefill", true);
                }
            }
            // a multi-hoster: the hosts it downloads, with their quotas
            if (ai != null && lazy.hasFeature(LazyPlugin.FEATURE.MULTIHOST) && ai.getMultiHostSupportV2() != null) {
                m.put("multi", true);
                m.put("hosts", Debrid.hosts(ai));
            }
            // the plugin's session for the next run (the daemon keeps it in memory)
            m.put("state", Account.state(acc));
            if (ai != null && lazy.hasFeature(LazyPlugin.FEATURE.CAPTCHA_SOLVER)) {
                m.put("balance", ai.getAccountBalance());
                if (ai.getCurrency() != null) {
                    m.put("currency", ai.getCurrency().getCurrencyCode());
                }
            }
        } catch (final jd.plugins.PluginException e) {
            if (e instanceof jd.plugins.CaptchaException || e.getLinkStatus() == jd.plugins.LinkStatus.ERROR_CAPTCHA) {
                // the login's captcha stayed unsolved: says nothing about the login
                if (cancelled.get()) {
                    Out.send(id, "cancelled");
                } else {
                    Out.error(id, "captcha", PuzzleSolver.outcome(id));
                }
                return;
            }
            if (e instanceof jd.plugins.AccountUnavailableException && !LoginSolver.needsBrowser(plugin)) {
                // unusable for a while (a limit, the site busy): says nothing about the login
                Out.error(id, "unavailable", e.getMessage());
                return;
            }
            m.put("valid", false);
            // the plugin's reason ("OAuth Failed", "Your login informations are incorrect", ...)
            final String why = e.getMessage();
            if (LoginSolver.needsBrowser(plugin)) {
                // no session (or it ran out): only a browser login the user starts helps
                m.put("error", "browserLogin");
            } else if (why != null && !why.isBlank()) {
                m.put("error", why.length() > 200 ? why.substring(0, 200) : why);
            }
        } finally {
            LoginSolver.done(plugin);
            CodeAsker.done();
            PuzzleSolver.done(plugin);
            plugin.clean();
        }
        Out.send(m);
    }

    /** JD's getMaxSimultanDownload for @p acc without a link: -1 unlimited, null unknown. */
    private static Integer maxDownloads(final PluginForHost plugin, final jd.plugins.Account acc) {
        try {
            final int n = plugin.getMaxSimultanDownload(null, acc, null);
            return n == Integer.MAX_VALUE ? -1 : Math.max(n, 0);
        } catch (final Throwable e) {
            // a plugin that needs the link
            return null;
        }
    }
}
