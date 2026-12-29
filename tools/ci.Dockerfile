# SPDX-License-Identifier: Apache-2.0
# Build with the Dockerfile on stdin. No source or private inputs enter any layer.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
RUN apt-get -o Acquire::Retries=3 update && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential git python3 openssl openjdk-21-jdk-headless zstd \
        e2fsprogs libssl-dev libzstd-dev util-linux junit4 libhamcrest-java && apt-get clean
USER ubuntu
WORKDIR /code
ENTRYPOINT ["/bin/bash", "tools/ci"]
