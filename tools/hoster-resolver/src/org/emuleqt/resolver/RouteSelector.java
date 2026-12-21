// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.io.IOException;
import java.net.URL;
import java.util.Collections;
import java.util.List;

import jd.controlling.proxy.AbstractProxySelectorImpl;
import jd.http.Browser;
import jd.http.ProxySelectorInterface;
import jd.http.Request;

import org.appwork.utils.net.httpconnection.HTTPProxy;
import org.jdownloader.updatev2.ProxyData;

/**
 * A download's proxy selector (DownloadLinkCandidate, the thread's BrowserSettings): asks the
 * current route, Jd's global AddressGuard (the user's proxy or the bound address). Plugins that
 * set their browser from the thread (YouTube: br.setProxy(br.getThreadProxy())) got null
 * without one and failed (#344).
 */
final class RouteSelector extends AbstractProxySelectorImpl {
    private static ProxySelectorInterface route() {
        return Browser._getGlobalProxy();
    }

    @Override
    public List<HTTPProxy> getProxiesByURL(final URL url) {
        final ProxySelectorInterface r = route();
        return r == null ? Collections.singletonList(HTTPProxy.NONE) : r.getProxiesByURL(url);
    }

    @Override
    public boolean updateProxy(final Request request, final int retryCounter) {
        final ProxySelectorInterface r = route();
        return r != null && r.updateProxy(request, retryCounter);
    }

    @Override
    public boolean reportConnectException(final Request request, final int retryCounter, final IOException e) {
        final ProxySelectorInterface r = route();
        return r != null && r.reportConnectException(request, retryCounter, e);
    }

    @Override
    public ProxyData toProxyData() {
        return null;
    }

    @Override
    public String toDetailsString() {
        return String.valueOf(route());
    }

    @Override
    public Type getType() {
        return Type.DIRECT;
    }

    @Override
    public boolean isPreferNativeImplementation() {
        return false;
    }

    @Override
    public void setPreferNativeImplementation(final boolean preferNativeImplementation) {
    }

    @Override
    public String toExportString() {
        return null;
    }

    @Override
    protected boolean isLocal() {
        return false;
    }

    @Override
    public boolean isResolveDNSLocally() {
        return false;
    }

    @Override
    public void setResolveDNSLocally(final boolean resolveLocally) {
    }
}
