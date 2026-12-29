# SPDX-License-Identifier: Apache-2.0
FROM mojito-darling-builder:trixie-arm64-cross AS cross
COPY . /tmp/kwin/debian
WORKDIR /tmp/kwin
RUN sed -i -e 's/Types: deb$/Types: deb deb-src/' -e 's|http://deb|https://deb|g' /etc/apt/sources.list.d/debian.sources \
    && apt-get -o APT::Update::Error-Mode=any -o Acquire::Retries=2 update \
    && DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::Retries=2 -qy --no-install-recommends build-dep -a arm64 --arch-only . \
    && DEBIAN_FRONTEND=noninteractive apt-get -qy --no-install-recommends install qt6-base-dev-tools:amd64 qt6-declarative-dev-tools:amd64 qt6-wayland-dev-tools:amd64 qt6-tools-dev-tools:amd64 ninja-build \
    && dpkg-query -W -f='${binary:Package}\t${Version}\n' > /usr/local/share/mojito-kwin-build-packages.tsv
WORKDIR /work

FROM cross AS native
RUN DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::Retries=2 -qy --no-install-recommends install qt6-base-dev:amd64 extra-cmake-modules
