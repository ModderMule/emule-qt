# ---------------------------------------------------------------------------
# daemon.Dockerfile — emulecored daemon image, shared by every Docker test rig
#
# Usage:
#   docker build -f docker/daemon.Dockerfile -t emuleqt-daemon .
#
# Builds only the headless daemon (no GUI) in a minimal runtime image.
#
# Two rigs run on this image: docker/kad (Kademlia LAN network) and
# docker/httpcache (HTTP Cache swarm). The Kad entrypoint is baked in below as a
# fallback; both rigs bind-mount their own and override `entrypoint:` in their
# compose files, so a rig's behaviour can be edited without a rebuild.
# iptables lets the Kad rig firewall single nodes at runtime (FIREWALL4/6).
# ---------------------------------------------------------------------------

# === Stage 1: Build =========================================================
FROM --platform=linux/amd64 debian:trixie AS builder

ENV DEBIAN_FRONTEND=noninteractive

# System build dependencies (headless — skip X11/GL/Wayland libs)
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        curl \
        git \
        pkg-config \
        protobuf-compiler \
        python3 \
        python3-pip \
        python3-venv \
        zlib1g-dev liblzma-dev libbz2-dev \
        libssl-dev \
        libboost-dev \
        libglib2.0-dev \
        libdbus-1-dev \
        libpulse-dev \
        libva-dev \
        libfontconfig1-dev \
        libfreetype6-dev \
        libegl-dev \
        libgl-dev \
        libxkbcommon-dev \
    && rm -rf /var/lib/apt/lists/*

# Install Qt 6.12.1 via aqtinstall (qtgrpc ships QtProtobuf; protoc comes from apt)
RUN python3 -m venv /opt/aqt-venv \
    && /opt/aqt-venv/bin/pip install aqtinstall \
    && /opt/aqt-venv/bin/aqt install-qt linux desktop 6.12.1 linux_gcc_64 \
        -m qtmultimedia qthttpserver qtwebsockets qtgrpc \
        --base https://ftp.fau.de/qtproject/ \
        --outputdir /opt/Qt \
    && rm -rf /opt/aqt-venv

ENV CMAKE_PREFIX_PATH=/opt/Qt/6.12.1/gcc_64
ENV PATH="/opt/Qt/6.12.1/gcc_64/bin:${PATH}"
ENV LD_LIBRARY_PATH=/opt/Qt/6.12.1/gcc_64/lib

# Copy source and build only the daemon target
WORKDIR /src
COPY . .

# BitTorrent: libtorrent 2.1.3 built static (trixie's 2.0 is too old), Boost headers from apt
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEMULE_BITTORRENT=ON \
        -DEMULE_BUILD_TESTS=OFF -DEMULE_SEED_FROM_SOURCE_TREE=OFF \
    && cmake --build build --target emulecored --parallel "$(nproc)"

# === Stage 2: Minimal runtime ===============================================
FROM --platform=linux/amd64 debian:trixie-slim

ENV DEBIAN_FRONTEND=noninteractive

# Runtime dependencies only
RUN apt-get update && apt-get install -y --no-install-recommends \
        libssl3t64 \
        ca-certificates \
        zlib1g \
        liblzma5 \
        libbz2-1.0 \
        libglib2.0-0t64 \
        libdbus-1-3 \
        libpulse0 \
        libva2 \
        libva-drm2 \
        libfontconfig1 \
        libfreetype6 \
        libicu76 \
        libpcre2-16-0 \
        libdouble-conversion3 \
        libb2-1 \
        libgl1 \
        libxkbcommon0 \
        libegl1 \
        libgssapi-krb5-2 \
        binutils \
        iproute2 \
        procps \
        tcpdump \
        iptables \
    && rm -rf /var/lib/apt/lists/*

# Copy Qt shared libs from builder
COPY --from=builder /opt/Qt/6.12.1/gcc_64/lib /opt/qt/lib
ENV LD_LIBRARY_PATH=/opt/qt/lib

# TLS backend only — the rest of the plugin tree is GUI/multimedia
COPY --from=builder /opt/Qt/6.12.1/gcc_64/plugins/tls /opt/qt/plugins/tls
ENV QT_PLUGIN_PATH=/opt/qt/plugins

# Copy daemon binary
COPY --from=builder /src/build/src/daemon/emulecored /usr/local/bin/emulecored

# Copy bundled data (nodes.dat template, server.met)
COPY --from=builder /src/data/config /usr/local/share/emuleqt/config

# Verify no missing shared libraries (fail build early instead of at runtime)
RUN ldd /usr/local/bin/emulecored /opt/qt/plugins/tls/libqopensslbackend.so \
        | grep "not found" && exit 1 || true

# Network monitor — always in the image, runs only with NETMON=1
COPY docker/netmon.sh /usr/local/bin/netmon.sh
RUN chmod +x /usr/local/bin/netmon.sh

# Copy entrypoint
COPY docker/kad/entrypoint.sh /entrypoint.sh
RUN chmod +x /entrypoint.sh

ENTRYPOINT ["/entrypoint.sh"]
