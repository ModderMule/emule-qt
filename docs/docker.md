# Docker image

The official image `ghcr.io/moddermule/emuleqt` runs the headless core
(`emulecored`) and optionally the Qt GUI on a virtual display, viewed in a
browser. It is built for `linux/amd64` and `linux/arm64` on every release.

| Tag | Meaning |
|---|---|
| `latest`, `X.Y.Z`, `X.Y` | release builds |
| `edge` | manual build from `main` |

## Quick start

On a NAS or a Linux host, use host networking:

```bash
docker run -d --name emuleqt \
  --stop-timeout 60 --network host \
  -e EMULEQT_WEB_PASSWORD=change-me \
  -v ./config:/config -v ./data:/data \
  ghcr.io/moddermule/emuleqt:latest
```

The web UI is at `http://<host>:4711`. Compose examples:
[`compose.yml`](../docker/emuleqt/compose.yml) (host networking, NAS/Linux) and
[`compose.bridge.yml`](../docker/emuleqt/compose.bridge.yml) (published ports, Docker
Desktop). See [Networking](#networking) for why host networking is the default.

Docker Desktop on Mac/Windows, or a host whose ports are taken:

```bash
docker run -d --name emuleqt \
  --stop-timeout 60 \
  -e EMULEQT_WEB_PASSWORD=change-me \
  -p 4662:4662/tcp -p 4662:4662/udp -p 6881:6881/tcp -p 6881:6881/udp \
  -p 4711:4711 -p 4712:4712 \
  -v ./config:/config -v ./data:/data \
  ghcr.io/moddermule/emuleqt:latest
```

Give the container time to stop (`--stop-timeout 60` or `stop_grace_period:
60s`). On `SIGTERM` the core saves its part files before it exits.

## Upgrading

`docker pull` alone only downloads the image: the running container stays on the old
version until it is recreated. Settings, identity and downloads live in `/config` and
`/data` and survive that, **if both are mounted**. Check first:

```bash
docker inspect -f '{{range .Mounts}}{{.Type}} {{.Source}} -> {{.Destination}}{{println}}{{end}}' emuleqt
```

A long random volume name for `/config` or `/data` means an anonymous volume: a new
`docker run` starts empty. Copy the data out first (`docker cp emuleqt:/config ./config`,
same for `/data`) and mount the copies.

Compose, in the folder of your compose file (with `-f <file>` if it isn't named
`compose.yml`):

```bash
docker compose pull
docker compose up -d
```

Plain `docker run`:

```bash
docker pull ghcr.io/moddermule/emuleqt:latest
docker stop -t 60 emuleqt
docker rm emuleqt
docker run -d --name emuleqt ...   # same options as before
```

`docker image prune` then removes old untagged images, of every app on the host.

- `EMULEQT_*` variables marked "first start only" do not change an existing `/config`.
- Update a native GUI that connects to the container to the same version: GUI and core
  are not kept compatible across versions.
- With `EMULEQT_GUI=1` the GUI comes from the image and is updated with it. Below the
  minimum supported version it shows a warning and keeps running.
- `--autoupdate` is off in a container: the core can't replace its own image.
- Behind Gluetun: recreate `emuleqt` too whenever `gluetun` is recreated, it uses that
  container's network. `docker compose up -d` does this.

### NAS and container UIs

Menu names differ between versions. Back up the `/config` folder first, and recreate
the container with the same folders, ports and variables.

| UI | Steps |
|---|---|
| Synology Container Manager | Project: stop it, then Action → Build, after downloading the new image in Registry. Single container: download `latest` again in Registry, stop the container, Action → Reset |
| QNAP Container Station | pull the image again, then recreate the container or application |
| Unraid | Docker tab → Check for Updates → apply update |
| Portainer | stack: Update the stack with "Re-pull image" on. Container: Recreate with "Re-pull image" on |

If the UI has no such button, run the compose commands above over SSH.

### Rollback

Back up `/config` before an upgrade, with the container stopped:

```bash
docker compose stop
sudo cp -a ./config ./config.bak
docker compose pull && docker compose up -d
```

To go back, set a fixed version instead of `latest` in the compose file
(`image: ghcr.io/moddermule/emuleqt:X.Y.Z`), then:

```bash
docker compose down
sudo mv ./config ./config.new && sudo cp -a ./config.bak ./config
docker compose up -d
```

An older core may not read files a newer one wrote, so restore the backup with it.
Downloads that progressed after the backup have newer part files in `/data/temp`;
the core may check them again. `X.Y.Z` pins one release, `X.Y` follows its patch
releases, `latest` follows every release.

### Automatic updates

Optional. Run the two compose commands from cron or the NAS task scheduler, as a user
who may use Docker:

```cron
30 4 * * 0  cd /path/to/emuleqt && docker compose pull -q && docker compose up -d
```

`up -d` only recreates the container when the image or the compose file changed.
With `latest` this also installs releases with bigger changes; `X.Y` limits it to
patch releases. Keep backups of `/config`. Tools that update containers through the
Docker socket work too, but that socket gives them root on the host. Set their stop
timeout to 60 s or more.

## Volumes

| Path | Content |
|---|---|
| `/config` | `preferences.yml`, `server.met`, `nodes.dat`, part-file index, logs. `/config/gui` holds the in-container GUI's own prefs. `ed3k/`: the ed3k node's state (identity key, lists; the hoster resolver and Java runtime only while hoster downloads are on). `BT/`: torrent session and resume data. `webserver/`: only overrides of the web UI files shipped in the image (see its `README.txt`) |
| `/data/incoming` | completed downloads (shared) |
| `/data/temp` | part files |

Files are written as `PUID:PGID` (default `1000:1000`). Set both to your host
user so the bind mounts stay yours.

Or start the container as that user directly (`--user 568:568`, compose `user:`, as
TrueNAS apps do): no remap and no chown then, so `/config` and `/data` must already
belong to it; `PUID`/`PGID` are ignored and HOME is `/config/home`.

### Cloud storage and other host mounts

To share files from Google Drive, OneDrive, S3, a NAS and so on, mount them on the
host (rclone, NFS, SMB) and bind the folder in read-only, then add it as a shared
folder. Use `rslave` propagation: a plain bind is a snapshot, and when the host mounts
the folder again (rclone restarted, NAS back after a reboot) the container keeps
seeing an empty folder.

```
docker run ... -v /mnt/gdrive:/shares/gdrive:ro,rslave ...
```

Compose: long volume syntax with `bind: { propagation: rslave }` (example in
`docker/emuleqt/compose.yml`). The entrypoint logs a warning for a cloud or network
mount bound without it. Mount with rclone's `--vfs-cache-mode full`, so peers'
scattered block requests are served from the cache. The first hash reads each file
once, in full.

## Networking

**Host networking** (`network_mode: host`, `--network host`) is the default for a
NAS or a Linux host. The core then uses the host's own addresses:

- peers connect straight to the core. Docker's bridge NAT has two failure modes
  that look like a bad router setup:
  - Kad stays firewalled while TCP works. After a container restart a stale UDP
    conntrack entry can catch incoming UDP before Docker's port forward does
    (moby #8795), until the entry times out or is flushed.
  - HighID and LowID alternate, peers drop the source, no uploads. When Docker's
    iptables rules are missing (Synology after a DSM firewall reload) the userland
    `docker-proxy` relays each peer, and every peer then comes from the bridge
    gateway (`172.17.0.1`). Per-IP limits and bans, LowID callbacks and source
    exchange break. The core logs a warning when the first 20 incoming peers
    all come from the default gateway.
- IPv6 works (eD2K, Kad, ed3k, BitTorrent).
- UPnP/NAT-PMP can map the ports on the router. With `EMULEQT_UPNP=auto` (the
  default) the entrypoint turns it on when it sees host networking.

Every port is then opened on the host itself, so pick free ones with the
`EMULEQT_*_PORT` variables. Host networking does not work with Gluetun (that
setup uses Gluetun's network) and on Docker Desktop for Mac/Windows. Use the
bridge network with published ports there
([`compose.bridge.yml`](../docker/emuleqt/compose.bridge.yml)).

### Ports

| Port | Variable | Use | Bridge network: expose |
|---|---|---|---|
| 4662/tcp | `EMULEQT_TCP_PORT` | eD2K client connections | yes, same port on host and container |
| 4662/udp | `EMULEQT_TCP_PORT` | eD2K + Kad UDP (and ed3k) | yes, same port on host and container |
| 6881/tcp+udp | `EMULEQT_BT_PORT` | BitTorrent peers | yes, same port on host and container |
| 4711/tcp | `EMULEQT_WEB_PORT` | web UI, REST API, MCP | LAN or reverse proxy |
| 4712/tcp | `EMULEQT_IPC_PORT` | GUI IPC (token, TLS) | LAN only |
| 5800/tcp | `EMULEQT_GUI_PORT` | GUI via noVNC (`EMULEQT_GUI=1`) | LAN only |
| 5900/tcp | `EMULEQT_VNC_PORT` | raw VNC (`EMULEQT_VNC_EXPOSE=1`; else noVNC uses a unix socket) | optional |

Peers are told the P2P ports, so on a bridge network the host side must match. To
use other ports, change both sides together: `-e EMULEQT_TCP_PORT=5662 -p
5662:5662/tcp -p 5662:5662/udp`. TCP and UDP use one port number (eD2K compat,
ed3k Protocol.md §14.1). Without UPnP, forward the eD2K and BitTorrent ports, TCP
and UDP, on your router for a HighID and incoming torrent peers.

Existing containers keep their `preferences.yml`: the port variables, UPnP and the
BitTorrent port only apply to a new `/config`. After switching an existing
container to host networking, turn on "Use UPnP to Setup Ports" in Options → Connection
if your router supports it. Containers created before the single port keep the
old UDP port (4672): keep mapping `4672:4672/udp` for them. The BitTorrent port of
an older container is the core default, 6881, unless it was changed.

## Environment

**These are applied on the first start only**, when `/config/preferences.yml`
does not exist yet. After that the core owns the file and rewrites it. Change
settings through the web UI or the GUI, or stop the container and edit the
file.

| Variable | Default | |
|---|---|---|
| `PUID` / `PGID` | `1000` | owner of `/config` and `/data` (applied every start) |
| `EMULEQT_TCP_PORT` | `4662` | eD2K TCP port |
| `EMULEQT_UDP_PORT` | = TCP port | eD2K/Kad UDP port; one port for TCP and UDP unless set |
| `EMULEQT_BT_PORT` | `6881` | BitTorrent port, TCP and UDP |
| `EMULEQT_WEB_PORT` | `4711` | web UI, REST API, MCP |
| `EMULEQT_IPC_PORT` | `4712` | GUI IPC; the health check follows it |
| `EMULEQT_IPC_LISTEN` | `0.0.0.0` | IPC bind address; `127.0.0.1` with host networking and no outside GUI |
| `EMULEQT_UPNP` | `auto` | UPnP/NAT-PMP port mapping: `auto` = on with host networking (off behind Gluetun), `1`, `0` |
| `EMULEQT_NICK` | core default | user nick |
| `EMULEQT_IPC_TOKEN` | random | GUI IPC token; a generated one is printed in `docker logs` |
| `EMULEQT_WEB` | `1` | web server on :4711 |
| `EMULEQT_WEB_PASSWORD` | – | web UI admin password; without it login is refused |
| `EMULEQT_REST` | `0` | REST API under `/api/v1` |
| `EMULEQT_MCP` | `0` | MCP endpoint for AI clients |
| `EMULEQT_API_KEY` | – | key for REST/MCP (`X-Api-Key` or `Authorization: Bearer`) |
| `EMULEQT_GUI` | `0` | run the GUI on a virtual display (applied every start) |
| `EMULEQT_GUI_RES` | `1600x1000x24` | virtual display size |
| `EMULEQT_GUI_PORT` | `5800` | noVNC port (applied every start) |
| `EMULEQT_VNC_PORT` | `5900` | raw VNC port with `EMULEQT_VNC_EXPOSE=1` (applied every start) |
| `EMULEQT_VNC_PASSWORD` | – | password for noVNC/VNC; without it the GUI is open |
| `EMULEQT_VNC_EXPOSE` | `0` | also listen for raw VNC on 5900 |
| `EMULEQT_ARR` | `0` | Sonarr/Radarr bridge: qBittorrent API and Torznab on :4711 (needs `EMULEQT_API_KEY`) |
| `EMULEQT_GLUETUN` | `0` | take the listen port from Gluetun's port forwarding |
| `EMULEQT_GLUETUN_URL` | `http://127.0.0.1:8000` | Gluetun control server |
| `EMULEQT_GLUETUN_API_KEY` | – | key of the control server's auth role |
| `EMULEQT_GLUETUN_PORT_FOR` | `ed2k` | `ed2k` (TCP and UDP) or `bt` |

## GUI in the browser

```bash
docker run ... -e EMULEQT_GUI=1 -e EMULEQT_VNC_PASSWORD=change-me -p 5800:5800 ...
```

Open `http://<host>:5800`. The image runs Xvfb, openbox, x11vnc and noVNC.
Closing the GUI window restarts the GUI; the core keeps running.
Options → General → Core shows the core's token, for **Pair Phone** or a GUI elsewhere.

## Native GUI connecting to the container

A GUI on another machine connects over IPC on 4712 with the token. Either
start the GUI without a local core and enter host, port and token in the
connect dialog, or set it in the GUI's `preferences.yml`:

```yaml
ipc:
  enabled: true
  port: 4712
  listenAddress: "192.168.1.10"   # Docker host; 127.0.0.1 if on the same machine
  daemonPath: "local"
  tokens:
    - "<token from docker logs or EMULEQT_IPC_TOKEN>"
```

A remote core entered in the connect dialog, or in Options → General → Core while
the GUI's own core is detached, is kept in the GUI's `uistate.yml` (`remoteCore`)
and wins over `preferences.yml` at the next start. Entering `127.0.0.1` goes back
to the local core. While the core is attached, a remote address entered in Options
is not kept.

The link runs over TLS whenever a token is sent. The core creates a
self-signed certificate on first start (`/config/ipc-cert.pem`, `ipc-key.pem`)
and logs its SHA-256 fingerprint. The GUI pins that fingerprint on its first
connect (Options → General → Core → Trusted cores). If the core later shows a
different certificate, the GUI asks before it sends anything. Compare with the
fingerprint in `docker logs` before you trust it. Keep `/config` on a volume, or
every new container gets a new certificate.

Quitting that GUI leaves the core in the container running.

## REST API and MCP

With `EMULEQT_REST=1` and `EMULEQT_API_KEY` set:

```bash
curl -H "X-Api-Key: $KEY" http://<host>:4711/api/v1/openapi.json
```

Swagger UI is at `/api/v1/docs`. See [rest-api.md](rest-api.md). The MCP
bridge for stdio AI clients is in the image and in every release:

```bash
emuleqt-mcp --url http://<host>:4711/mcp --api-key "$KEY"
```

## Behind Gluetun (VPN)

[docker/emuleqt/compose.gluetun.yml](../docker/emuleqt/compose.gluetun.yml) runs the
core in Gluetun's network (`network_mode: service:gluetun`). Every packet goes
through the VPN, so UPnP cannot open a port. With `EMULEQT_GLUETUN=1` the core
reads the provider's forwarded port from the control server every minute
(`/v1/portforward`, before Gluetun 3.40 `/v1/openvpn/portforwarded`) and makes it
the eD2K port, TCP and UDP. Gluetun picks a new port on every reconnect; the
core follows. While a network is connected the new port takes effect at the
next restart (the log says so). The VPN state and public IP go to the log too.

The LAN ports (4711, 4712, 5800) are published on the `gluetun` service, not on
`emuleqt`. In the GUI the same switch is Options → Advanced → Integrations.

## Sonarr and Radarr

With `EMULEQT_ARR=1` and `EMULEQT_API_KEY` set, the web port also serves:

- a qBittorrent Web API (`/api/v2`). In Sonarr/Radarr add a download client
  "qBittorrent": host and port of the container (4711), any user name,
  password = the API key.
- a Torznab indexer (`/torznab/api`). Add an indexer "Torznab": URL
  `http://<host>:4711/torznab`, API key = the API key.

A search from Sonarr or Radarr runs an eD2K/Kad search and answers after the
search time (default 30 s). eD2K files pose as torrents whose info hash is the
MD4 plus eight zeros; the magnet carries the name and size, so the add builds
the ed2k link from it. Finished files stay in the list until Sonarr or Radarr
removes them after import.

Real torrents are in the same list, with BitTorrent switched on: a magnet or a
`.torrent` that Sonarr/Radarr sends goes to the Torrents list, in the category
it names (created when missing), and the rows show their real info hash. Seed
limits are the BitTorrent options' ratio and seed time, or the ones Sonarr sets
per indexer; at the limit the torrent pauses and Sonarr/Radarr may remove it
after import. A torrent stopped by "minimum seeds" alone is not removed by them.

eD2K has no feed. Add the Sonarr/Radarr instances (address and API key) in
Options → Advanced → Integrations: their Wanted › Missing lists are read every
hour and searched in the background, and the hits are served as the indexer's
RSS feed. Up to 1000 missing episodes or movies per instance are read. A series
is one search for all its missing episodes, `S01E05` and `1x05` names both count.
The titles are searched on Kad, one every 90 s, those searched longest ago first,
so 100 titles take about 2.5 hours and 1000 about a day. Until there are hits the feed holds one placeholder row, because
Sonarr's indexer test fails on an empty feed.

**Enhance feed data for Sonarr and Radarr** (Options → Advanced → Indexers/RSS →
RSS feeds, on by default; `indexers.enhanceFeed`) adds to the releases:

- the IMDb id, when the file name starts with the title and only the year or the
  episode follows
- a file's other names on the network, as releases of their own (5 per file)
- the movie year next to the title: `My.Movie.(Director,2009)` is offered as
  `My.Movie.(2009).(Director)`. The file itself keeps its name.

The Integrations page then also lists the wanted titles with their last search
and hits, the errors of each instance, and a "Run now" button.

## Security

- 4711, 4712 and 5800 control the client. Keep them on the LAN or behind a
  reverse proxy with TLS. Never forward them on the router.
- 4712 needs TLS from any client that isn't on loopback, and the token is only
  ever sent inside TLS. A plaintext remote client is dropped.
- For HTTPS on the web server, mount a cert and set `webserver.httpsEnabled`,
  `certPath` and `keyPath` in `/config/preferences.yml`.
- Always set `EMULEQT_VNC_PASSWORD` with `EMULEQT_GUI=1`.
- With host networking these ports listen on every host address. UPnP maps
  only the P2P ports; `ipc.upnp` and `webserver.upnp` stay off. Without a GUI on
  another computer set `EMULEQT_IPC_LISTEN=127.0.0.1`.

## Building locally

From the project root, with submodules checked out
(`git submodule update --init external/enodemeta external/specialdlp`):

```bash
docker build -f docker/emuleqt/Dockerfile -t emuleqt .
```

The build runs `scripts/bundle-linux.sh deploy-qt`, so the image holds the same
layout as the Linux tarball under `/opt/emuleqt`. CI:
[`.github/workflows/docker.yml`](../.github/workflows/docker.yml), called from
`release.yml`. Run it by hand from `main` to push `edge`.

The images under `docker/kad` and `docker/httpcache` are test rigs, not this
image.
