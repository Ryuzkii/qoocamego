FROM ubuntu:22.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        ca-certificates \
        cpio \
        gcc-arm-linux-gnueabihf \
        binutils-arm-linux-gnueabihf \
        libc6-dev-armhf-cross \
        mtd-utils \
        python3 \
        python3-pip \
        qemu-user \
        gzip && \
    python3 -m pip install --no-cache-dir "ubi_reader==0.8.16" && \
    rm -rf /var/lib/apt/lists/*
ENTRYPOINT []
