FROM debian:trixie@sha256:3cda3ca472ce45507a5109c6a3907093e24d9ae67d55954c9a07a45665dafba2

ENV DEBIAN_FRONTEND=noninteractive

RUN unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY && \
    apt-get update && \
    apt-get install -y --no-install-recommends \
        ca-certificates curl git git-lfs file rsync xz-utils zstd \
        build-essential cmake ninja-build ccache pkg-config \
        libc6-dev-i386 gcc-multilib \
        clang llvm-dev lld \
        bison flex gperf unifdef ruby perl python3 python3-fonttools \
        libfuse-dev libudev-dev libbsd-dev libcap-dev libcap2-bin \
        libelf-dev libxml2-dev libssl-dev libedit-dev libcurl4-openssl-dev \
        libdbus-1-dev \
        libgl-dev libegl-dev libglu1-mesa-dev libgbm-dev libdrm-dev libvulkan-dev \
        libcairo2-dev librsvg2-dev libfreetype-dev libfontconfig-dev libharfbuzz-dev \
        libpng-dev libjpeg-dev libtiff-dev libgif-dev libwebp-dev libheif-dev \
        libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxkbfile-dev \
        libwayland-dev libwayland-bin wayland-protocols libxkbcommon-dev \
        libavcodec-dev libavformat-dev libswresample-dev libswscale-dev libavutil-dev \
        libpulse-dev && \
    ruby -e "require 'erb'" && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /work
