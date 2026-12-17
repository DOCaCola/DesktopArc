# Image for arc-linksim runs: the build toolchain, the Mahimahi link
# emulator, and iperf3 for cross traffic, packaged for Ubuntu 20.04.
FROM ubuntu:20.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends mahimahi iperf3 iproute2 iptables procps ca-certificates curl \
        build-essential cmake clang pkg-config git \
    && rm -rf /var/lib/apt/lists/*
RUN curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable
ENV PATH=/root/.cargo/bin:$PATH
# Mahimahi refuses to run as root.
RUN useradd --create-home linksim
