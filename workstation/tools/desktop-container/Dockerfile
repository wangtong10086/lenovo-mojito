# SPDX-License-Identifier: Apache-2.0
# Use the package-only ARM64 root from the authenticated sources profile.
FROM scratch
ADD base.tar /
SHELL ["/bin/bash", "-euo", "pipefail", "-c"]
RUN test "$(dpkg --print-architecture)" = arm64 \
    && test -f /usr/lib/aarch64-linux-gnu/cmake/KWin/KWinConfig.cmake \
    && mkdir -p /opt/mojito-build \
    && chown 1000:1000 /opt/mojito-build \
    && chmod 1777 /tmp \
    && printf '#!/bin/sh\nexit 101\n' >/usr/sbin/policy-rc.d \
    && chmod +x /usr/sbin/policy-rc.d \
    && export DEBIAN_FRONTEND=noninteractive \
    && apt-get -o APT::Update::Error-Mode=any -o Acquire::Retries=3 update \
    && apt-get -y --no-install-recommends --no-remove install \
       llvm-19-dev libclang-19-dev rustc rustfmt bindgen libllvmspirvlib-19-dev \
       libclang-cpp19-dev libclang-rt-19-dev libclc-19-dev clang-19 libclc-19 \
       libclang-cpp19 spirv-tools libelf-dev libzstd-dev libdrm-dev libva-dev \
       libdecor-0-dev libfontenc-dev libgpg-error-dev libgcrypt20-dev libpixman-1-dev \
       libtirpc-dev libxcvt-dev libxfont-dev libxkbfile-dev libxv-dev mesa-common-dev \
    && apt-get clean
WORKDIR /opt/mojito-build
USER 1000:1000
CMD ["sleep", "infinity"]
