// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

import jd.plugins.DownloadLink;
import jd.plugins.FilePackage;
import jd.plugins.PluginForHost;

import org.jdownloader.controlling.linkcrawler.LinkVariant;

/**
 * Media variants (YouTube qualities, JD's link grabber "Variant" column). A crawled variant link
 * has a plugin-only pattern (youtubev2://…) the daemon cannot add; its content URL
 * (watch?v=…#variant=…) is an http link the crawler turns back into that very variant.
 */
final class Variants {
    private Variants() {
    }

    /** The link as http(s): the pattern if it is one, else the plugin's content URL. */
    static String httpUrl(final DownloadLink dl) {
        final String pattern = dl.getPluginPatternMatcher();
        if (isHttp(pattern)) {
            return pattern;
        }
        try {
            final String content = dl.getContentUrl();
            if (isHttp(content)) {
                return content;
            }
        } catch (final Throwable t) {
            Out.log("variants: no content url: " + t);
        }
        return pattern;
    }

    /** Temp property Jd.crawl puts the crawled link's package name in. */
    static final String PACKAGE = "emuleqt.package";

    /** JD's package of the link (a video's title); null: none. */
    static String packageName(final DownloadLink dl) {
        final Object crawled = dl.getTempProperties().getProperty(PACKAGE, null);
        if (crawled instanceof String && !((String) crawled).isEmpty()) {
            return (String) crawled;
        }
        final FilePackage fp = dl.getFilePackage();
        if (fp == null || FilePackage.isDefaultFilePackage(fp)) {
            return null;
        }
        final String name = fp.getName();
        return name == null || name.isEmpty() ? null : name;
    }

    /**
     * Adds variants: [{url, name, file?, height?}] and variant (index of JD's pick) to @p m when the
     * link has several, each with an http URL of its own. Nothing when any is missing.
     */
    static void put(final Map<String, Object> m, final DownloadLink dl) {
        if (!dl.hasVariantSupport()) {
            return;
        }
        try {
            final PluginForHost plugin = dl.getDefaultPlugin();
            final List<? extends LinkVariant> all = plugin == null ? null : plugin.getVariantsByLink(dl);
            if (all == null || all.size() < 2) {
                return;
            }
            final LinkVariant active = plugin.getActiveVariantByLink(dl);
            final List<Map<String, Object>> out = new ArrayList<Map<String, Object>>();
            final Set<String> urls = new HashSet<String>();
            int activeAt = 0;
            for (final LinkVariant v : all) {
                // a copy: setActiveVariantByLink rewrites the link
                final DownloadLink c = new DownloadLink(plugin, dl.getName(), dl.getHost(), dl.getPluginPatternMatcher(), true);
                c.setProperties(dl.getProperties());
                plugin.setActiveVariantByLink(c, v);
                final String url = c.getContentUrl();
                if (!isHttp(url) || !urls.add(url)) {
                    return;   // the plugin keeps no variant in its URL: a choice could not be told apart
                }
                final Map<String, Object> e = new LinkedHashMap<String, Object>();
                e.put("url", url);
                e.put("name", v._getName(c));
                final String file = c.getName();
                if (file != null && !file.isEmpty()) {
                    e.put("file", file);
                }
                final int height = videoHeight(v);
                if (height > 0) {
                    e.put("height", height);
                }
                if (active != null && v._getUniqueId().equals(active._getUniqueId())) {
                    activeAt = out.size();
                }
                out.add(e);
            }
            m.put("variants", out);
            m.put("variant", activeAt);
        } catch (final Throwable t) {
            Out.log("variants: " + dl.getHost() + ": " + t);
        }
    }

    /** VideoInterface.getVideoHeight() by name: the plugin's classes are its class loader's. */
    private static int videoHeight(final LinkVariant v) {
        try {
            final Method m = v.getClass().getMethod("getVideoHeight");
            final Object h = m.invoke(v);
            return h instanceof Integer ? (Integer) h : 0;
        } catch (final Throwable t) {
            return 0;
        }
    }

    private static boolean isHttp(final String url) {
        return url != null && (url.startsWith("http://") || url.startsWith("https://"));
    }
}
