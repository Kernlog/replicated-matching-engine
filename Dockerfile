FROM gcr.io/distroless/cc-debian13:nonroot@sha256:147226966a55b5d45e282d5c504872f2b0abcc2ef2a3a7eba44f8e175f872bdd AS runtime

# Everything the build runs on. Both the base and the package archive are frozen, so the same commit
# gets the same libraries years later. tools/llvm.py names the compiler and the packages it needs.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09 AS toolchain
ARG APT_SNAPSHOT=20261228T000000Z
COPY --from=runtime /etc/ssl/certs/ca-certificates.crt /etc/ssl/certs/
COPY tools/llvm.py /tmp/
RUN sed -i "s|^URIs: .*|URIs: https://snapshot.ubuntu.com/ubuntu/$APT_SNAPSHOT/|" /etc/apt/sources.list.d/ubuntu.sources \
    && export DEBIAN_FRONTEND=noninteractive && apt-get update -q \
    && apt-get install -y -q --no-install-recommends binutils curl git python3 zstd \
    && apt-get install -y -q --no-install-recommends $(python3 /tmp/llvm.py packages) \
    && python3 /tmp/llvm.py \
    && rm -rf /var/lib/apt/lists/*

FROM toolchain AS build
WORKDIR /src
COPY . .
ARG RME_VERSION=dev RME_COMMIT=unknown
RUN mkdir -p /out/bin /out/release /out/data \
    && RME_CACHE=off tools/buck2 build --target-platforms //buck2:lto --show-simple-output \
      -c "rme.version=$RME_VERSION" -c "rme.commit=$RME_COMMIT" \
      //node:rme_node //tools:audit //tools:chaos_client //tools:gen_log //tools:replay > /out/built \
    && xargs cp -t /out/bin < /out/built \
    && cd /out/release \
    && objcopy --only-keep-debug /out/bin/rme_node rme_node.debug \
    && objcopy --strip-all --add-gnu-debuglink=rme_node.debug /out/bin/rme_node rme_node

FROM build AS sbom
COPY --from=runtime /var/lib/dpkg/status.d /status.d
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
RUN RME_CACHE=off tools/buck2 cquery --target-platforms //buck2:lto "kind('^http_archive$', deps(//node:rme_node))" \
      --json --output-attribute "^(urls|sha256)$" \
    | python3 tools/sbom.py /out/release/rme_node /status.d > /out/release/rme_node.cdx.json \
    && RME_CACHE=off tools/licenses.sh > /out/release/LICENSES.txt

# What tools/release.sh takes out: the files to ship, and the tools that test them.
FROM scratch AS release
COPY --from=sbom /out/release /
COPY --from=build /out/bin/audit /out/bin/chaos_client /out/bin/gen_log /out/bin/replay /test-tools/

FROM runtime AS node
ARG RME_VERSION=dev RME_COMMIT=unknown
LABEL org.opencontainers.image.source=https://github.com/Kernlog/replicated-matching-engine \
      org.opencontainers.image.licenses=Apache-2.0 \
      org.opencontainers.image.version=$RME_VERSION \
      org.opencontainers.image.revision=$RME_COMMIT
# The uid that owns every data volume written so far.
COPY --from=build --chown=10001:10001 /out/data /data
COPY --from=build /out/release/rme_node /usr/local/bin/rme_node
COPY --from=sbom /out/release/LICENSES.txt /usr/share/doc/rme_node/LICENSES.txt
USER 10001:10001
EXPOSE 7000 7100
HEALTHCHECK --interval=10s --timeout=2s --start-period=30s --start-interval=1s \
  CMD ["/usr/local/bin/rme_node", "--healthcheck", "127.0.0.1:7000"]
ENTRYPOINT ["/usr/local/bin/rme_node"]
