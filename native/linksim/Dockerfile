# SPDX-License-Identifier: MPL-2.0
FROM ubuntu:20.04@sha256:8feb4d8ca5354def3d8fce243717141ce31e2c428701f6682bd2fafe15388214 AS emulator
RUN apt-get update && apt-get download mahimahi=0.98-1.1 && dpkg-deb -x mahimahi_*.deb /emulator
RUN mkdir /firewall && cd /firewall && apt-get download iptables=1.8.4-3ubuntu2.1 libxtables12=1.8.4-3ubuntu2.1 libip4tc2=1.8.4-3ubuntu2.1 libip6tc2=1.8.4-3ubuntu2.1

FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
COPY --from=emulator /firewall /firewall
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates git patch build-essential cmake ninja-build pkg-config libssl-dev libprotobuf-dev \
    protobuf-compiler nlohmann-json3-dev libopus-dev libsqlite3-dev libargon2-dev \
    iperf3 iproute2 /firewall/*.deb procps tcpdump iputils-ping libxcb-present0 libpangocairo-1.0-0 \
    python3 coturn openssl && useradd --create-home linksim
COPY --from=emulator /emulator/usr/bin/mm-link /emulator/usr/bin/mm-delay /emulator/usr/bin/mm-loss /emulator/usr/bin/mm-onoff /usr/bin/
COPY --from=emulator /emulator/usr/share/doc/mahimahi/copyright /usr/share/doc/mahimahi/copyright
RUN update-alternatives --set iptables /usr/sbin/iptables-legacy
RUN chmod 4755 /usr/bin/mm-* && ! ldd /usr/bin/mm-link | grep 'not found' && \
    ! command -v rustc && ! command -v cargo && ! command -v rustup
RUN DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends dnsmasq-base
