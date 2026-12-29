# What the nemesis needs inside a node's network or volume, kept out of the image that ships.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
RUN apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
      iproute2 iptables \
    && rm -rf /var/lib/apt/lists/*
