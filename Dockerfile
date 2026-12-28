# syntax=docker/dockerfile:1.7

# ------------------------------------------------------------------------------
# Stage 1: Pure-CPU Linux C++23 Builder (GCC 12 + Ninja + libgit2/zstd/re2)
# ------------------------------------------------------------------------------
FROM debian:bookworm-slim AS builder

ARG HTTPLIB_VERSION=0.70.0

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential \
      g++ \
      cmake \
      ninja-build \
      pkg-config \
      curl \
      ca-certificates \
      git \
      libgit2-dev \
      libzstd-dev \
      libre2-dev \
      nlohmann-json3-dev \
      doctest-dev \
 && rm -rf /var/lib/apt/lists/* \
 && curl -fsSL "https://raw.githubusercontent.com/yhirose/cpp-httplib/v${HTTPLIB_VERSION}/httplib.h" \
      -o /usr/local/include/httplib.h

WORKDIR /src

COPY CMakeLists.txt ./
COPY packages ./packages

RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build --target sup sup-mcp supd sup_agent_tests sup_server_tests -j"$(nproc)"

# ------------------------------------------------------------------------------
# Optional Test Stage: docker build --target test .
# ------------------------------------------------------------------------------
FROM builder AS test

RUN ctest --test-dir build --output-on-failure

# ------------------------------------------------------------------------------
# Stage 2: Minimal Non-Root Runtime
# ------------------------------------------------------------------------------
FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
      libgit2-1.5 \
      libzstd1 \
      libre2-9 \
      ca-certificates \
 && rm -rf /var/lib/apt/lists/* \
 && groupadd --gid 10001 sup \
 && useradd --uid 10001 --gid 10001 --home-dir /data \
      --shell /usr/sbin/nologin --no-create-home sup \
 && mkdir -p /data \
 && chown 10001:10001 /data

COPY --from=builder /src/build/supd /usr/local/bin/supd
COPY --from=builder /src/build/sup /usr/local/bin/sup
COPY --from=builder /src/build/sup-mcp /usr/local/bin/sup-mcp

USER 10001:10001

EXPOSE 6070
VOLUME ["/data"]

ENTRYPOINT ["/usr/local/bin/supd", "--listen", "0.0.0.0:6070", "--data-dir", "/data"]
