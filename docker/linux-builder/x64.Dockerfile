# ---------------------------------------------------------------------------
# emuleqt-linux-builder:x64: like the linux.yml build container (Ubuntu 22.04, gcc 12)
#
# Build (from project root), emulated on Apple silicon:
#   docker build --platform linux/amd64 -f docker/linux-builder/x64.Dockerfile \
#       -t emuleqt-linux-builder:x64 scripts
#
# Holds tools only, the source is mounted. Use: docs/qt-upgrade.md
# ---------------------------------------------------------------------------

FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive CC=gcc-12 CXX=g++-12 CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER=gcc-12

# Same packages as linux.yml
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl file git squashfs-tools binutils \
        gcc-12 g++-12 make perl ninja-build pkg-config \
        python3 python3-pip python3-venv protobuf-compiler zlib1g-dev liblzma-dev libbz2-dev \
        libgl1-mesa-dev libegl1-mesa-dev libvulkan-dev \
        libdbus-1-dev libglib2.0-dev libpulse-dev libva-dev \
        libfontconfig1-dev libfreetype6-dev \
        libxkbcommon-dev libxkbcommon-x11-dev libwayland-dev \
        libx11-dev libx11-xcb-dev libxext-dev libxrandr-dev libxrender-dev libxfixes-dev libxi-dev \
        libxcb1-dev libxcb-cursor-dev libxcb-icccm4-dev libxcb-image0-dev libxcb-keysyms1-dev \
        libxcb-render-util0-dev libxcb-shape0-dev libxcb-xinerama0-dev libxcb-xkb-dev libxcb-randr0-dev \
    && rm -rf /var/lib/apt/lists/*

# 22.04 ships CMake 3.22; the project needs 3.25+
RUN python3 -m venv /opt/tools \
    && /opt/tools/bin/pip install --quiet --no-cache-dir 'cmake~=3.31' aqtinstall

RUN curl -fsSL --retry 8 --retry-all-errors -o /tmp/rustup-init.sh https://sh.rustup.rs \
    && sh /tmp/rustup-init.sh -y --profile minimal --default-toolchain stable \
    && rm /tmp/rustup-init.sh

ENV PATH="/opt/qt/bin:/opt/tools/bin:/root/.cargo/bin:${PATH}"

COPY build-linux-deps.sh /tmp/
RUN bash /tmp/build-linux-deps.sh /opt/linux-deps

# Last: a Qt bump rebuilds only this. /opt/qt: version-free path
ARG QT_VERSION=6.12.1
RUN /opt/tools/bin/aqt install-qt linux desktop "$QT_VERSION" linux_gcc_64 \
        -m qthttpserver qtwebsockets qtmultimedia qtgrpc -O /opt/Qt \
    && ln -s "/opt/Qt/$QT_VERSION/gcc_64" /opt/qt

ENV CMAKE_PREFIX_PATH=/opt/qt
