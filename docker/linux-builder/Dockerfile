# ---------------------------------------------------------------------------
# emuleqt-linux-builder: local image to build and test on Linux (arm64 + amd64)
#
# Build (from project root):
#   docker build -f docker/linux-builder/Dockerfile -t emuleqt-linux-builder:latest scripts
#
# Holds tools only, the source is mounted. Use: docs/qt-upgrade.md
# ---------------------------------------------------------------------------

FROM rust:1-trixie

ARG QT_VERSION=6.12.1
ARG TARGETARCH
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git curl perl pkg-config protobuf-compiler \
        python3 python3-venv \
        zlib1g-dev liblzma-dev libbz2-dev libssl-dev libboost-dev \
        libgl1-mesa-dev libegl1-mesa-dev libvulkan-dev libdbus-1-dev libglib2.0-dev libpulse-dev libva-dev \
        libfontconfig1-dev libfreetype6-dev libxkbcommon-dev libxkbcommon-x11-dev libwayland-dev \
        libx11-dev libx11-xcb-dev libxcb1-dev libxcb-cursor-dev libxcb-icccm4-dev \
        libxcb-image0-dev libxcb-keysyms1-dev libxcb-render-util0-dev libxcb-shape0-dev \
        libxcb-xinerama0-dev libxcb-xkb-dev libxcb-randr0-dev \
        xvfb xauth \
    && rm -rf /var/lib/apt/lists/*

# Same modules as linux.yml. /opt/qt: version- and arch-free path
RUN case "$TARGETARCH" in \
        amd64) AQT_HOST=linux;       AQT_ARCH=linux_gcc_64;    QT_DIR=gcc_64 ;; \
        arm64) AQT_HOST=linux_arm64; AQT_ARCH=linux_gcc_arm64; QT_DIR=gcc_arm64 ;; \
        *) echo "unsupported TARGETARCH=$TARGETARCH" >&2; exit 1 ;; \
    esac \
    && python3 -m venv /opt/aqt \
    && /opt/aqt/bin/pip install --quiet --no-cache-dir aqtinstall \
    && /opt/aqt/bin/aqt install-qt "$AQT_HOST" desktop "$QT_VERSION" "$AQT_ARCH" \
        -m qthttpserver qtwebsockets qtmultimedia qtgrpc -O /opt/Qt \
    && ln -s "/opt/Qt/$QT_VERSION/$QT_DIR" /opt/qt

ENV CMAKE_PREFIX_PATH=/opt/qt
ENV PATH="/opt/qt/bin:${PATH}"

COPY build-linux-deps.sh /tmp/
RUN CC=gcc bash /tmp/build-linux-deps.sh /opt/linux-deps
