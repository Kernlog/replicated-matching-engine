FROM ubuntu:24.04
# What tools/llvm.py lists and nothing more. The compiler itself is mounted when the container starts.
ARG PACKAGES
RUN apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends $PACKAGES \
    && rm -rf /var/lib/apt/lists/* \
    && printf '#!/bin/sh\nexec unshare --net -- "$@"\n' > /usr/local/bin/run_action \
    && chmod +x /usr/local/bin/run_action
