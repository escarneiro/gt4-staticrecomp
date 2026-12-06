# TASK-074 L4: the build machine for the Linux release that runs on older distributions (docs/history/linux/L4-COMPAT.md).
#
# Ubuntu 24.04 (glibc 2.39): programs linked here run on 24.04 and on every newer distribution. The compilers and the
# libraries whose version decides what the game computes or links are the ones of the Tumbleweed builds, built from
# source or taken from their upstream packages:
#   clang/lld/llvm 23   apt.llvm.org (the PGO profiles are LLVM 23 profiles)
#   glslang 16.6.0      the shader compiler of the Tumbleweed builds (the CoreGS shaders are compared byte for byte)
#   Vulkan-Headers 1.4.363
#   SDL 3.4.20          bundled in the AppImage (24.04 has no SDL3 package); its audio and video back ends are loaded
#                       at run time, so it links only glibc
# WebKitGTK 4.1 and GTK 3 come from Ubuntu: the launcher bundles them (linuxdeploy).
FROM ubuntu:24.04

ARG LLVM_MAJOR=23
ARG GLSLANG_VERSION=16.6.0
ARG VULKAN_HEADERS_VERSION=1.4.363
ARG SDL3_VERSION=3.4.20

ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gnupg git file xz-utils patchelf desktop-file-utils squashfs-tools \
        build-essential pkg-config cmake ninja-build python3 python3-venv \
        libvulkan-dev mesa-vulkan-drivers \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev libxfixes-dev \
        libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libegl-dev libdrm-dev libgbm-dev \
        libpipewire-0.3-dev libpulse-dev libasound2-dev libudev-dev libdbus-1-dev libibus-1.0-dev \
        libfreetype-dev libfontconfig-dev \
        libwebkit2gtk-4.1-dev libgtk-3-dev libayatana-appindicator3-dev librsvg2-dev libssl-dev libsoup-3.0-dev \
    && rm -rf /var/lib/apt/lists/*

RUN curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --dearmor -o /usr/share/keyrings/llvm.gpg \
    && echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] http://apt.llvm.org/noble/ llvm-toolchain-noble-${LLVM_MAJOR} main" \
        > /etc/apt/sources.list.d/llvm.list \
    && apt-get update && apt-get install -y --no-install-recommends \
        clang-${LLVM_MAJOR} lld-${LLVM_MAJOR} llvm-${LLVM_MAJOR} \
    && rm -rf /var/lib/apt/lists/* \
    && ln -s /usr/bin/clang-${LLVM_MAJOR} /usr/local/bin/clang \
    && ln -s /usr/bin/clang++-${LLVM_MAJOR} /usr/local/bin/clang++

WORKDIR /src
RUN git clone --depth 1 --branch v${VULKAN_HEADERS_VERSION} https://github.com/KhronosGroup/Vulkan-Headers.git \
    && cmake -S Vulkan-Headers -B Vulkan-Headers/build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr/local \
    && cmake --install Vulkan-Headers/build && rm -rf Vulkan-Headers
RUN git clone --depth 1 --branch ${GLSLANG_VERSION} https://github.com/KhronosGroup/glslang.git \
    && cd glslang && python3 update_glslang_sources.py \
    && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
        -DENABLE_OPT=ON -DGLSLANG_TESTS=OFF -DBUILD_SHARED_LIBS=OFF \
    && cmake --build build && cmake --install build && cd .. && rm -rf glslang
RUN git clone --depth 1 --branch release-${SDL3_VERSION} https://github.com/libsdl-org/SDL.git \
    && cmake -S SDL -B SDL/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
        -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
    && cmake --build SDL/build && cmake --install SDL/build && rm -rf SDL && ldconfig

# The derivation scripts' Python (pycdlib, as private/tooling-venv).
RUN python3 -m venv /opt/gt4-venv && /opt/gt4-venv/bin/pip install --no-cache-dir pycdlib==1.20.0

# Rust for the launcher; cargo's caches live in the mounted tree (CARGO_HOME), the toolchain stays in the image.
ENV RUSTUP_HOME=/opt/rustup
RUN curl -fsSL https://sh.rustup.rs | CARGO_HOME=/opt/cargo sh -s -- -y --profile minimal --default-toolchain stable \
    && chmod -R a+rwX /opt/rustup /opt/cargo
ENV PATH=/opt/cargo/bin:$PATH
WORKDIR /
