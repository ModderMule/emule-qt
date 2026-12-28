# eMule Qt

[![Windows CI](https://github.com/ModderMule/emule-qt/actions/workflows/windows.yml/badge.svg)](https://github.com/ModderMule/emule-qt/actions/workflows/windows.yml) [![macOS CI](https://github.com/ModderMule/emule-qt/actions/workflows/macos.yml/badge.svg)](https://github.com/ModderMule/emule-qt/actions/workflows/macos.yml) [![Linux CI](https://github.com/ModderMule/emule-qt/actions/workflows/linux.yml/badge.svg)](https://github.com/ModderMule/emule-qt/actions/workflows/linux.yml)

[![Release](https://img.shields.io/github/v/release/ModderMule/emule-qt)](https://github.com/ModderMule/emule-qt/releases/latest) [![Downloads](https://img.shields.io/github/downloads/ModderMule/emule-qt/total)](https://github.com/ModderMule/emule-qt/releases) [![Docker](https://ghcr-badge.egpl.dev/moddermule/emuleqt/latest_tag?label=docker)](https://github.com/ModderMule/emule-qt/pkgs/container/emuleqt) [![License](https://img.shields.io/github/license/ModderMule/emule-qt)](https://github.com/ModderMule/emule-qt/blob/main/LICENSE) ![Platforms](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-blue) ![Qt 6](https://img.shields.io/badge/Qt-6-41CD52?logo=qt&logoColor=white) ![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)

**eMule Qt** is a free, open-source file sharing client for the **ED2K** and **Kademlia** networks that also downloads **BitTorrent**, **Usenet** and **file hoster** links — all from one client, rebuilt from the ground up with **Qt 6** and **modern C++23**.

Cross-platform. Fully compatible with the existing eMule network.

Website: [emule-qt.org](https://emule-qt.org/) · Downloads: [GitHub Releases](https://github.com/ModderMule/emule-qt/releases/latest)

<p align="center">
  <img src="docs/screens/transfers-window.png" alt="eMule Qt transfers window" width="800">
</p>

## Features

- **ED2K & Kademlia** — Server-based and decentralized DHT networks for maximum source availability
- **Protocol Obfuscation** — TCP/UDP encryption enabled by default
- **AICH Verification** — Chunk-level integrity checks with automatic corruption recovery
- **Queue & Credit System** — The proven eMule reward system for fair sharing
- **Built-in Web Server** — Remote control from any browser via the classic web interface
- **Advanced Search** — Expression-based queries across multiple networks
- **IRC Chat & Messages** — Built-in IRC client and peer-to-peer messaging
- **IP Filtering** — Dynamic blocklists with automatic updates
- **Media & Archive Preview** — Preview video files and browse archives before download completes
- **Statistics** — Real-time bandwidth graphs, connection metrics, and Kademlia visualization
- **Internationalization** — 13 languages out of the box

## Unique Features

*Not found in the original eMule.*

- **ed3k Network** — eMule Qt's own network beside eD2K and Kad: everything over obfuscated QUIC on one UDP port, NAT traversal and IPv6 built into the protocol, Ed25519 node identities, BLAKE3 files checked in 256 KiB blocks, and index nodes anyone can run — while eMule peers keep serving the same downloads ([details](https://emule-qt.org/features/ed3k-network/), [spec](https://github.com/ed3k-protocol/ed3k-spec))
- **Live Streaming** — Broadcast live video from an ffmpeg or OBS output folder over ed3k with no streaming server: viewers pass the stream on to each other and watch in their browser, VLC or mpv; public channels are found by search, private ones only by their link ([details](https://emule-qt.org/features/live-streaming/))
- **ed3k Sets** — A folder, album or series shared under one link that grows: followers get each new version by themselves and download only what is new; sets can be hidden, written by several authors, or carry a website ([details](https://emule-qt.org/features/ed3k-sets/))
- **BitTorrent Downloads** — Torrents and magnet links, powered by libtorrent: DHT, PEX, local peer discovery, encryption, per-file selection, seeding limits by ratio or time, optional anonymous downloads over I2P (with an i2pd router fetched on demand, or your own), and torrent results from Torznab indexers and eD2K servers in the same Search tab, plus more sources than the swarm alone through ALIAS joins and candidate files ([details](https://emule-qt.org/features/bittorrent/))
- **More Sources** — The same file is found on the other networks too and feeds the download you started: by signed ALIAS records that link the hashes of one file, or as a candidate with the same size and a similar name, always checked against the download's own hash ([details](https://emule-qt.org/features/more-sources/))
- **File Hoster Downloads** — Paste links from more than 3,500 one-click hosters and 1,000 link sites; the daemon resolves them with JDownloader's plugins (Java is fetched for you), shows image captchas, uses your premium accounts, falls back to mirrors, resumes broken transfers, groups files into packages, opens DLC containers and extracts finished archives with their passwords ([details](https://emule-qt.org/features/file-hosters/))
- **Usenet Downloads** — A complete NNTP engine in the daemon: up to 16 providers on a priority and failover ladder, TLS, allowance tracking, PAR2 repair, and unpacking that finishes as the download does ([details](docs/usenet-module.md))
- **Indexer Search** — newznab and Torznab indexers queried in parallel from the same Search tab and de-duplicated, with the grab done daemon-side so the GUI never holds an API key or a download URL
- **Auto-Download Feeds** — A saved indexer query or an RSS URL polled on a schedule, filtered by regex, size and age, and queued into the category you chose
- **Cross-Platform** — One codebase running natively on Windows, macOS, and Linux; the original is MFC and Windows-only
- **Daemon/GUI Split** — Headless `emulecored` + `emuleqt` GUI over a CBOR IPC link (TLS with a pinned certificate when remote); run the core on a server or NAS and attach the GUI locally or remotely
- **qDonkey Phone App** — Control your core from an iPhone or Android phone: pair by QR code, reach it from anywhere through the ed3k network with no port forwarding, search and manage all networks, stream videos while they download, and chat in ed3k rooms even without a core ([details](https://emule-qt.org/features/qdonkey/), [source](https://github.com/ed3k-protocol/qDonkey))
- **IPv6** — Dual-stack across client-to-client, client-to-server, Kademlia, and eD2K links, so IPv6-only and CGNAT users can participate fully — additive and legacy-safe ([spec](docs/protocol/ipv6-spec.md))
- **HTTP Cache** — When several peers want the same part, encrypt and upload it once, then hand each peer a URL and key; the cache server never sees plaintext ([spec](docs/protocol/http-cache-spec.md))
- **PCP & NAT-PMP Port Mapping** — Three backends raced at startup — PCP, NAT-PMP, and UPnP IGD1/IGD2 with IPv6 pinholes — graded on whether the exact port was actually granted ([details](docs/port-mapping.md))
- **NAT Traversal for LowID Clients** — Two LowID peers can now transfer to each other (IPv6 fallback, QUIC): a server or Kad buddy introduces them, both punch their NATs, and the link runs over direct TCP/IPv6 when both have it, else over an obfuscated QUIC stream compatible with eMuleAI and aMule ([details](https://emule-qt.org/features/nat-traversal/))
- **REST API** — A JSON `/api/v1/*` interface with API-key auth alongside the classic web UI, for scripts and dashboards; browser apps on another origin are opted in with `webserver.corsAllowedOrigins` in `preferences.yml`
- **CLI Control** — Drive a running daemon from the shell: `--add-link`, `--add-nzb`, `--add-torrent`, `--connect`, `--disconnect`, `--connect-kad`
- **MCP Server for AI Assistants** — A Model Context Protocol endpoint at `/mcp` on the web server's port, so an assistant can search, queue and manage downloads (eD2K, ed3k, Usenet, BitTorrent, hosters, newznab/torznab indexers) through more than 100 tools that share the REST API's validation and code; read-only switch, API-key auth, and an `emuleqt-mcp` stdio bridge for clients that only start a local program ([details](docs/rest-api.md#mcp))
- **Extended Source Exchange** — Source exchange widened with each source's server endpoint, user hash, and obfuscation options, negotiated per peer
- **Save/Load Sources** — Each part file's best sources are written to disk and re-injected on restart, so a download resumes at speed instead of rebuilding its source list
- **Country Flags** — MorphXT-style flags next to every client, source, server, Kad contact, friend and news server, from a MaxMind GeoLite2 database the daemon keeps up to date ([details](https://emule-qt.org/features/country-flags/))
- **Fake-File Detector** — A Confidence column in search results, indexer results and downloads that scores how likely a file is not what its name says — conflicting names, a program or archive named like a video, implausible media data, spam and fake ratings — with every reason in the tooltip; it warns, never hides or blocks ([details](https://emule-qt.org/features/fake-file-detector/))
- **Upload Queue Persistence** — The waiting list survives a restart with every peer's earned wait time intact, so queued peers keep their position ([details](https://emule-qt.org/features/persistence/))
- **PowerShare** — Requesters of rare files are served ahead of the normal upload queue, on eD2K and ed3k: per file or for all, by hand or automatically, with complete sources estimated from requesters, the server, Kad and ed3k, and slots always left for everyone else ([details](https://emule-qt.org/features/uploads/))
- **Hardened Kademlia** — Node reputation with one-node-per-IP enforcement, variance-based adaptive timeouts, and a public IP adopted only once several independent peers agree on it
- **Persistent Statistics** — Graph history is collected in the core rather than the window, so traces survive a GUI restart and two GUIs on one daemon see the same picture
- **Modern Foundation** — C++23 and Qt 6 throughout, human-readable YAML configuration with encrypted secrets, a cross-platform crash handler, and 150+ automated test executables

[Comparison with eMule, qBittorrent, JDownloader and SABnzbd](https://emule-qt.org/features/comparison/)

## Building

**Requirements:**
- Qt 6.10+
- CMake 3.25+
- C++23 compiler (Clang 16+, GCC 13+, MSVC 2022+)

### macOS / Linux

```bash
scripts/build.sh
```

Binaries are output to `build/`.

### Windows

Open `src/eMuleQt.sln` in Visual Studio 2022 (or later) and build. See [docs/windows-build.md](docs/windows-build.md) for dependency setup (should be done by Visual Studio automatically).

The Usenet module builds by default and pulls two extra libraries on first configure: [rapidyenc](https://github.com/animetosho/rapidyenc) for SIMD yEnc decoding and [par2cmdline-turbo](https://github.com/nzbgetcom/par2cmdline-turbo) for PAR2 verify and repair. Both are optional — `-DEMULE_USENET_RAPIDYENC=OFF` selects the built-in scalar decoder and `-DEMULE_USENET_PAR2=OFF` drops verify and repair — and the queue still downloads, assembles and shares either way. On Windows both arrive as vcpkg overlay ports from `src/vcpkg-ports/`.

## Running

Start the GUI (launches the daemon automatically):
```bash
build/emuleqt
```

Optionally run the daemon standalone for headless/server use — the GUI can connect remotely over IPC (default port 4712):
```bash
build/emulecored
```

Docker: `ghcr.io/moddermule/emuleqt` runs the core, with the GUI in the browser as an option. See [docs/docker.md](docs/docker.md).

To create a distributable app bundle, use the platform-specific scripts: `scripts/bundle-macos.sh`, `scripts/bundle-linux.sh`, or `scripts/bundle-win.ps1`.

## Architecture

```
emuleqt (GUI)  ←—  IPC/CBOR over TCP  —→  emulecored (Daemon)
                                              ├── ED2K Protocol
                                              ├── Kademlia DHT
                                              ├── BitTorrent (libtorrent)
                                              ├── Usenet (NNTP / NZB)
                                              ├── File Hosters (JDownloader plugins)
                                              ├── Indexer Search & Feeds
                                              ├── Web Server / REST API
                                              └── File Management
```

## Contributing

- Report bugs and suggest features via [GitHub Issues](https://github.com/ModderMule/emule-qt/issues)
- Submit pull requests
- run nodes 24/7 to support the new ed3k network!

## License

GPL-2.0 — see [LICENSE](LICENSE).

Based on the original [eMule](https://www.emule-project.com/) by Merkur.

Torrent features implemented thanks to [libtorrent](https://www.libtorrent.org/).

File hoster downloads use a custom process extension implemented via [JDownloader](https://jdownloader.org/).

GeoLite2 country data by [MaxMind](https://www.maxmind.com).

---

[emule-qt.org](https://emule-qt.org/)
