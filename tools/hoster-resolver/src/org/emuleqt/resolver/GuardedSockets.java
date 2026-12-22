// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.io.IOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.Socket;
import java.net.SocketAddress;

import org.appwork.utils.net.DefaultSocketFactory;
import org.appwork.utils.net.SocketFactory;
import org.appwork.utils.net.httpconnection.HTTPConnection;
import org.appwork.utils.net.httpconnection.HTTPProxy;

/**
 * Every HTTP socket JD opens: a direct one refuses a non-public address at its connect, so the
 * address checked is the one connected to. Covers what AddressGuard and GuardedBrowser can't see:
 * plugins with a browser class of their own, their redirects, a name that changes its address in
 * between. Through the user's HTTP proxy the peer is the proxy itself (may be local): the URL's host
 * is checked by its name only. A SOCKS connection does not pass here.
 */
final class GuardedSockets extends DefaultSocketFactory {
    static void install() {
        SocketFactory.set(new GuardedSockets());
    }

    @Override
    public Socket createSocket(final HTTPConnection connection, final InetAddress bind) {
        final HTTPProxy proxy = connection == null ? null : connection.getProxy();
        if (proxy != null && !proxy.isLocal()) {
            AddressGuard.check(connection.getURL().getHost(), false);
            return super.createSocket(connection, bind);
        }
        return new Guarded();
    }

    private static final class Guarded extends Socket {
        Guarded() {
            super(Proxy.NO_PROXY);
        }

        @Override
        public void connect(final SocketAddress to) throws IOException {
            connect(to, 0);
        }

        @Override
        public void connect(final SocketAddress to, final int timeout) throws IOException {
            if (to instanceof InetSocketAddress) {
                final InetSocketAddress a = (InetSocketAddress) to;
                if (a.getAddress() != null) {
                    AddressGuard.checkAddress(a.getAddress());
                }
            }
            super.connect(to, timeout);
        }
    }
}
