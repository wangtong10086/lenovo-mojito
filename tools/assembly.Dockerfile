# SPDX-License-Identifier: Apache-2.0
# Optional isolated host. No source tree, ROM inputs or keys enter an image layer.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
RUN apt-get -o Acquire::Retries=3 update && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates python3 openjdk-21-jdk-headless openssl 7zip e2fsprogs \
      lz4 patchelf zstd unzip zip file libstdc++6 zlib1g && \
    apt-get clean
USER ubuntu
WORKDIR /home/ubuntu
