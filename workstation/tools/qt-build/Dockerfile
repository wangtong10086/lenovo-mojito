# SPDX-License-Identifier: Apache-2.0
# Use the same native tools and arm64 target packages as the KWin build.
FROM mojito-kwin-builder:k27-native
RUN DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::Retries=2 -yq --no-install-recommends install \
    qt6-shadertools-dev:arm64 qt6-shader-baker:amd64 qt6-languageserver-private-dev:arm64 \
    qt6-svg-private-dev:arm64 liblttng-ust-dev:arm64 qt6-declarative-dev:amd64 \
    && dpkg-query -W > /usr/local/share/qt-quick-build.tsv
