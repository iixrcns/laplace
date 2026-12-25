# syntax=docker/dockerfile:1
# Fallback when you do not want to compile in Docker: package a locally built Release binary.
#   cmake -S engine -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-release --target laplaced
#   deploy/docker/pack-local.sh            # stages binary + shared libs (via ldd) into deploy/docker/.local-pack
#   docker build -f deploy/docker/engine.local.Dockerfile -t laplacedb/engine:local deploy/docker/.local-pack
# The host libc must be compatible with the base image (Arch, rolling): build on an up-to-date Arch host.
FROM archlinux:base
COPY lib/ /usr/local/lib/ldb/
COPY laplaced /usr/local/bin/laplaced
ENV LD_LIBRARY_PATH=/usr/local/lib/ldb \
    LDB_DATA_DIR=/data LDB_PG_HOST=0.0.0.0 LDB_PG_PORT=5433 \
    LDB_GRPC_ADDR=0.0.0.0:50051 LDB_METRICS_PORT=9187
RUN useradd --uid 10001 --no-create-home --shell /usr/bin/nologin ldb \
 && mkdir -p /data && chown ldb:ldb /data
USER 10001
VOLUME /data
EXPOSE 5433 50051 9187
HEALTHCHECK --interval=10s --timeout=3s --start-period=10s --retries=5 \
  CMD bash -c 'exec 3<>/dev/tcp/127.0.0.1/${LDB_METRICS_PORT:-9187}; printf "GET /healthz HTTP/1.0\r\n\r\n" >&3; head -1 <&3 | grep -q " 200"'
ENTRYPOINT ["/usr/local/bin/laplaced"]
