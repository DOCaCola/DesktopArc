# SPDX-License-Identifier: MPL-2.0
# Context is the staged runtime tree from native/tools/broker-image.sh.
FROM scratch
COPY . /
USER 10001:10001
WORKDIR /data
ENTRYPOINT ["/usr/bin/arc-broker", "--config", "/config/broker.toml"]
CMD ["serve"]
