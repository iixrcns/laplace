# syntax=docker/dockerfile:1
# LaplaceDB engine (laplaced). Build context: repository root.
#   docker build -f deploy/docker/engine.Dockerfile -t laplacedb/engine .
# Arch's gcc is >= 16 (C++26), which Debian/Ubuntu do not ship yet.
FROM archlinux:base-devel AS build
RUN pacman -Syu --noconfirm --needed cmake ninja pkgconf grpc protobuf asio libsodium lz4 zstd \
      nlohmann-json gtest postgresql-libs curl && pacman -Scc --noconfirm
WORKDIR /src
COPY engine/ engine/
RUN cmake -S engine -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build /build --target laplaced \
 && strip /build/laplaced
# Collect shared libraries that are not part of the runtime base (everything but glibc).
RUN mkdir -p /out/lib && cp /build/laplaced /out/ \
 && ldd /build/laplaced | awk '/=> \//{print $3}' \
    | grep -vE '/(libc|libm|libdl|libpthread|librt|libresolv|libnss_[a-z]+)\.so' \
    | xargs -r -I{} cp -L {} /out/lib/

FROM archlinux:base AS runtime
COPY --from=build /out/lib/ /usr/local/lib/ldb/
COPY --from=build /out/laplaced /usr/local/bin/laplaced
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
