// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.io.IOException;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import jd.http.Browser;
import jd.http.Request;
import jd.plugins.AccountInfo;
import jd.plugins.AccountUnavailableException;
import jd.plugins.PluginForHost;

/**
 * fetchAccountInfo without K2SApi's false "free" (k2s.cc, tezfiles.com, fboom.me): a refused
 * stored token makes it log in anew on another browser, then it reads the refusal still in its
 * own browser as the account's data: no expiry date, so a free account. And with no traffic left
 * it throws instead of telling the account: here an answer with 0 left.
 */
final class AccountInfos {
    private static final Pattern REFUSED = Pattern.compile("\"status\"\\s*:\\s*\"error\"", Pattern.CASE_INSENSITIVE);
    private static final Pattern TRAFFIC = Pattern.compile("\"available_traffic\"\\s*:\\s*\"?(-?\\d+)");
    private static final Pattern EXPIRES = Pattern.compile("\"account_expires\"\\s*:\\s*\"?(\\d+)");

    private AccountInfos() {
    }

    static AccountInfo fetch(final PluginForHost plugin, final jd.plugins.Account acc) throws Exception {
        final AccountInfo ai = ask(plugin, acc);
        if (!fromRefusal(plugin)) {
            return ai;
        }
        // the new token is in acc now
        Out.log(plugin.getHost() + ": stored session refused, asking again with the new one");
        plugin.setBrowser(GuardedBrowser.of(plugin));
        final AccountInfo again = ask(plugin, acc);
        if (fromRefusal(plugin)) {
            // no answer: the daemon keeps what it knows of the login
            throw new IOException("account info refused");
        }
        return again;
    }

    private static AccountInfo ask(final PluginForHost plugin, final jd.plugins.Account acc) throws Exception {
        try {
            return plugin.fetchAccountInfo(acc);
        } catch (final AccountUnavailableException e) {
            final AccountInfo ai = usedUp(plugin);
            if (ai == null) {
                throw e;
            }
            return ai;
        }
    }

    /** The account as K2SApi's last reply tells it when its traffic is used up, else null; the plugin set the type. */
    private static AccountInfo usedUp(final PluginForHost plugin) {
        final String body = lastReply(plugin);
        if (body == null || REFUSED.matcher(body).find()) {
            return null;
        }
        final Matcher traffic = TRAFFIC.matcher(body);
        if (!traffic.find() || Long.parseLong(traffic.group(1)) > 0) {
            return null;
        }
        final AccountInfo ai = new AccountInfo();
        ai.setTrafficLeft(0);
        final Matcher expires = EXPIRES.matcher(body);
        if (expires.find()) {
            final long ms = Long.parseLong(expires.group(1)) * 1000;
            // a past one: a free account that had premium once, still valid
            if (ms > System.currentTimeMillis()) {
                ai.setValidUntil(ms);
            }
        }
        return ai;
    }

    /** The plugin's last account info reply is an error, not data. */
    private static boolean fromRefusal(final PluginForHost plugin) {
        final String body = lastReply(plugin);
        return body != null && REFUSED.matcher(body).find();
    }

    /** K2SApi's last reply when it was the account info, else null. */
    private static String lastReply(final PluginForHost plugin) {
        final Browser br = plugin.getBrowser();
        final Request r = br == null ? null : br.getRequest();
        if (r == null || r.getUrl() == null || !r.getUrl().endsWith("/accountinfo")) {
            return null;
        }
        return r.getHtmlCode();
    }
}
