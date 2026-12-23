############################################################
# pico-agent — standalone general-purpose agent
#
# Multi-stage build:
#   1. deps-build: clone + statically build csilk / cmod / csilk-ai / llhttp
#   2. runtime:    minimal Ubuntu image with only runtime libraries
############################################################

ARG UBUNTU_VERSION=24.04

############################################################
# Stage 1: build dependencies + pico-agent
############################################################
FROM ubuntu:${UBUNTU_VERSION} AS deps-build

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        git \
        pkg-config \
        libuv1-dev \
        libyaml-dev \
        libsqlite3-dev \
        libssl-dev \
        libcurl4-openssl-dev \
        libnghttp2-dev \
        zlib1g-dev \
        ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# ── Clone pinned dependency sources ─────────────────────────────────────
RUN mkdir -p /deps \
    && git clone --depth 1 --branch v2.0.3      https://github.com/csilk-dev/csilk.git   /deps/csilk \
    && git clone --depth 1 --branch v2.1.1      https://github.com/csilk-dev/csilk-ai.git /deps/csilk-ai \
    && git clone https://github.com/csilk-dev/cmod.git /deps/cmod \
    && git -C /deps/cmod checkout --detach 4a4f28b727b6b36460e973342e9cfe82c58c27c6 \
    && git clone --depth 1 --branch release/v9.4.1 https://github.com/nodejs/llhttp.git   /deps/llhttp \
    && git clone --depth 1 --branch 0.12.0      https://github.com/ibireme/yyjson.git     /deps/yyjson

# ── llhttp (shared): pico-agent links -lllhttp explicitly ───────────────
RUN cmake -S /deps/llhttp -B /deps/llhttp/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DLLHTTP_BUILD_SHARED_LIBS=ON \
        -DLLHTTP_BUILD_STATIC_LIBS=OFF \
        -DCMAKE_INSTALL_PREFIX=/usr/local \
    && cmake --build /deps/llhttp/build --parallel "$(nproc)" \
    && cmake --install /deps/llhttp/build \
    && ldconfig

# ── yyjson: cmodel's installed CMake package calls find_dependency(yyjson CONFIG)
RUN cmake -S /deps/yyjson -B /deps/yyjson/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/opt/pico-prefix \
    && cmake --build /deps/yyjson/build --parallel "$(nproc)" \
    && cmake --install /deps/yyjson/build

# ── csilk (static): libs stay in /deps/csilk/build; CMake package installed
#    to /opt/pico-prefix so csilk-ai's find_package(csilk) can locate it.
RUN cmake -S /deps/csilk -B /deps/csilk/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/opt/pico-prefix \
        -DBUILD_SHARED_LIBS=OFF \
        -DCSILK_BUILD_SHARED=OFF \
        -DCSILK_ENABLE_DB=ON \
        -DCSILK_ENABLE_MIDDLEWARE=ON \
        -DCSILK_ENABLE_MQ=ON \
        -DCSILK_ENABLE_OBSERVABILITY=OFF \
        -DCSILK_ENABLE_OPENAPI=OFF \
        -DCSILK_BUILD_TESTS=OFF \
        -DCSILK_BUILD_EXAMPLES=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DFETCHCONTENT_SOURCE_DIR_YYJSON=/deps/yyjson \
    && cmake --build /deps/csilk/build --parallel "$(nproc)" \
    && cmake --install /deps/csilk/build

# ── cmod (static) ──────────────────────────────────────────────────────────
RUN cmake -S /deps/cmod -B /deps/cmod/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/opt/pico-prefix \
        -DCMAKE_PREFIX_PATH=/opt/pico-prefix \
        -DCMODEL_BUILD_SHARED=OFF \
        -DCMODEL_BUILD_STATIC=ON \
        -DCMODEL_WITH_LIBUV=OFF \
        -DCMODEL_BUILD_TESTS=OFF \
        -DCMODEL_BUILD_EXAMPLES=OFF \
        -DCMODEL_BUILD_BENCHMARKS=OFF \
        -DCMODEL_ENABLE_FUZZ=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    && cmake --build /deps/cmod/build --parallel "$(nproc)" \
    && cmake --install /deps/cmod/build

# ── csilk-ai AI package (static) → libcsilk_ai.a in build-ai ──────────────
RUN cmake -S /deps/csilk-ai/packages/ai -B /deps/csilk-ai/build-ai \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH=/opt/pico-prefix \
        -DCSILK_BUILD_SHARED=OFF \
        -DCSILK_BUILD_TESTS=OFF \
        -DCSILK_BUILD_EXAMPLES=OFF \
        -DCSILK_BUILD_BENCHMARKS=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    && cmake --build /deps/csilk-ai/build-ai --parallel "$(nproc)"

# ── pico-agent ─────────────────────────────────────────────────────────────
WORKDIR /src
COPY . /src

RUN cmake -S /src -B /src/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCSILK_ROOT=/deps/csilk \
        -DCSILK_BUILD_DIR=/deps/csilk/build \
        -DCSILK_AI_ROOT=/deps/csilk-ai \
        -DCSILK_AI_BUILD_DIR=/deps/csilk-ai/build-ai \
        -DCMODEL_ROOT=/deps/cmod \
        -DCMODEL_BUILD_DIR=/deps/cmod/build/lib \
    && cmake --build /src/build --parallel "$(nproc)" \
    && strip /src/build/pico-agent

############################################################
# Stage 2: runtime
############################################################
FROM ubuntu:${UBUNTU_VERSION} AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        tzdata \
        libuv1 \
        libyaml-0-2 \
        libsqlite3-0 \
        libssl3 \
        libcurl4 \
        libnghttp2-14 \
        zlib1g \
        ca-certificates \
        tini \
        curl \
        python3 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY --from=deps-build /src/build/pico-agent /app/pico-agent
COPY --from=deps-build /src/config            /app/config
COPY --from=deps-build /src/sql               /app/sql

# llhttp is linked as a shared library; carry it over from the build stage.
COPY --from=deps-build /usr/local/lib/libllhttp.so* /usr/local/lib/
RUN ldconfig

RUN mkdir -p /app/data \
    && useradd --system --uid 10001 --create-home pico-agent \
    && chown -R pico-agent:pico-agent /app

USER pico-agent

ENV PICO_AGENT_DB_DSN=/app/data/pico-agent.db

EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=15s \
    CMD curl -f http://127.0.0.1:8080/healthz || exit 1

ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["/app/pico-agent"]
