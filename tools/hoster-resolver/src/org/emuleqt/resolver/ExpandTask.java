// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

import jd.plugins.DownloadLink;

/** expand: the links a folder or list link stands for (deep: every hoster link on a page). LinkCrawler runs its own threads. */
final class ExpandTask extends Task {
    private final String url;
    private final boolean deep;

    ExpandTask(final long id, final String url, final boolean deep) {
        super(id);
        this.url = url;
        this.deep = deep;
    }

    @Override
    Thread newThread(final Runnable body) {
        return new Thread(body, "resolver-expand-" + id);
    }

    @Override
    void run() throws Throwable {
        final List<DownloadLink> links = Jd.crawl(url, deep);
        if (cancelled.get()) {
            Out.send(id, "cancelled");
            return;
        }
        if (links.isEmpty()) {
            Out.send(id, "gone");
            return;
        }
        final Map<String, Object> m = Out.event(id, "links");
        final List<Map<String, Object>> described = ResolverMain.describe(links);
        if (!deep) {
            putDirs(described, links);
        }
        m.put("links", described);
        Out.send(m);
    }

    /**
     * JD crawlers whose folder path of a file starts with the crawled folder's own name (read from
     * their source; WeTransfer: with the transfer's id). Others give a path from the owner's drive
     * or the site's root (OneDrive, Terabox, Baidu, archive.org, directory listings), or name a
     * subfolder twice (Linkbox, HiDrive): their links get no dir.
     */
    private static final Set<String> OWN_NAME_FIRST = new HashSet<String>(Arrays.asList(
            "BlockfilestoreComFolder", "BoxComCrawler", "CloudMailRuDecrypter", "CtDiskComFolder", "DiskYandexNetFolder",
            "DownloadRuFolder", "DropBoxComCrawler", "FilesterMeFolder", "FireloadComFolder", "FourShareVnFolder",
            "FourSharedComFolder", "GoFileIoCrawler", "GoogleDriveCrawler", "JumpshareComCrawler", "Keep2ShareCcDecrypter",
            "KoofrNetFolder", "MediafireComFolder", "MegaNzFolder", "OpenDriveComDecrypter", "PCloudComFolder",
            "PixeldrainComFolder", "SendspaceComFolder", "SimFileShareNetFolder", "TransferItCrawler", "TurboBitNetFolder",
            "UlozToFolder", "WeTransferComFolder"));
    /** And those whose path starts below the crawled folder. */
    private static final Set<String> BELOW = new HashSet<String>(Arrays.asList("DegooCom", "FexNetCrawler", "OdriveComCrawler"));

    /** Adds dir: [component, ...] to each link in a subfolder of the folder (hoster.md 4.2). */
    private void putDirs(final List<Map<String, Object>> described, final List<DownloadLink> links) {
        final List<String> paths = new ArrayList<String>();
        for (final DownloadLink dl : links) {
            paths.add(dl.getRelativeDownloadFolderPath());
        }
        final List<List<String>> dirs = dirsOf(Jd.crawlerClass(url), url, paths);
        for (int i = 0; dirs != null && i < dirs.size(); i++) {
            if (!dirs.get(i).isEmpty()) {
                described.get(i).put("dir", dirs.get(i));
            }
        }
    }

    /** Each path's components below the folder @p url; null: @p crawler's paths do not tell. */
    static List<List<String>> dirsOf(final String crawler, final String url, final List<String> paths) {
        final boolean own = crawler != null && OWN_NAME_FIRST.contains(crawler);
        if (!own && (crawler == null || !BELOW.contains(crawler))) {
            return null;
        }
        // a link into a shared folder: the path starts further up, at the share's root
        if (own && (crawler.equals("MegaNzFolder") && url.matches("(?i).*(/folder/[^/]+/(folder|file)/|#F![^!]+![^!?]+[!?]).*")
                || crawler.equals("PixeldrainComFolder") && url.matches("(?i).*/d/[^/?#]+/[^/?#].*")
                || crawler.equals("KoofrNetFolder") && url.contains("path=")
                || crawler.equals("OpenDriveComDecrypter") && url.contains("folderpath="))) {
            return null;
        }
        final List<List<String>> out = new ArrayList<List<String>>();
        String name = null;
        for (final String path : paths) {
            final List<String> dir = new ArrayList<String>();
            if (path != null) {
                for (final String c : path.split("/")) {
                    if (!c.trim().isEmpty()) {
                        dir.add(c);
                    }
                }
            }
            if (own && !dir.isEmpty()) {
                // a leading slash: the crawler did not learn the folder's name
                if (path.startsWith("/") || name != null && !name.equals(dir.get(0))) {
                    return null;
                }
                name = dir.remove(0);
            }
            out.add(dir);
        }
        return out;
    }
}
