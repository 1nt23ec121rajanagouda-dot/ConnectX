# Multi-stage Linux build for ConnectX Server, CLI, Tests, and Benchmark
FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    ninja-build \
    pkg-config \
    libboost-dev \
    libssl-dev \
    libsqlite3-dev \
    libsodium-dev \
    nlohmann-json3-dev \
    libgtest-dev \
    openssl \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake --preset cli-only && cmake --build --preset cli-only -j "$(nproc)"
RUN ctest --test-dir build/cli-only --output-on-failure

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    libssl3 \
    libsqlite3-0 \
    libsodium23 \
    openssl \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && useradd -m -u 10001 connectx

WORKDIR /app
COPY --from=builder /src/build/cli-only/connectx_server /usr/local/bin/connectx_server
COPY --from=builder /src/build/cli-only/connectx_cli /usr/local/bin/connectx_cli
COPY --from=builder /src/build/cli-only/connectx_bench /usr/local/bin/connectx_bench
COPY --from=builder /src/scripts/gen_certs.sh /app/scripts/gen_certs.sh
COPY --from=builder /src/config/server.example.json /app/config/server.example.json

RUN mkdir -p /app/data /app/certs && chown -R connectx:connectx /app
USER connectx

EXPOSE 8443

ENTRYPOINT ["/bin/sh", "-c", "/app/scripts/gen_certs.sh /app/certs && exec connectx_server --host 0.0.0.0 --port 8443 --db /app/data/connectx.db --cert /app/certs/server.crt --key /app/certs/server.key"]
