FROM ubuntu:24.04
RUN apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
      clang-18 libclang-rt-18-dev libstdc++-14-dev lld-18 llvm-18 python3-minimal \
    && rm -rf /var/lib/apt/lists/* \
    && printf '#!/bin/sh\nexec unshare --net -- "$@"\n' > /usr/local/bin/run_action \
    && chmod +x /usr/local/bin/run_action
