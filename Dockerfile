# Global defaults (inherited by stages):
ARG MONGODB_SUPPORT=1

# Sensor builder image (build tools + development dependencies):
FROM ubuntu:26.04@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd AS sensor-builder

ARG MONGODB_SUPPORT

RUN set -eux; \
    export DEBIAN_FRONTEND="noninteractive"; \
    apt-get update; \
    apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        pkg-config \
        libczmq-dev \
        libpfm4-dev \
        libjson-c-dev \
        libsystemd-dev \
        uuid-dev \
        libcap2-bin \
        $( [ "${MONGODB_SUPPORT}" = "1" ] && echo "libmongoc-dev" ) \
    ; \
    apt-get dist-clean

COPY . /usr/src/hwpc-sensor
ARG GIT_TAG GIT_REV
RUN set -eux; \
    cmake -B /build -S /usr/src/hwpc-sensor \
        -DCMAKE_BUILD_TYPE="Release" \
        -DWITH_MONGODB="${MONGODB_SUPPORT}" \
    ; \
    cmake --build /build --parallel $(getconf _NPROCESSORS_ONLN); \
    setcap "cap_perfmon=p" /build/hwpc-sensor


# Sensor runner image (only runtime depedencies):
FROM ubuntu:26.04@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd AS sensor-runner

ARG MONGODB_SUPPORT

RUN set -eux; \
    useradd -d /opt/powerapi -m powerapi; \
    export DEBIAN_FRONTEND="noninteractive"; \
    apt-get update; \
    apt-get install -y --no-install-recommends \
        libczmq4 \
        libpfm4 \
        libjson-c5 \
        $( [ "${MONGODB_SUPPORT}" = "1" ] && echo "libmongoc2-2" ) \
    ; \
    apt-get dist-clean

COPY --from=sensor-builder /build/hwpc-sensor /usr/local/bin/hwpc-sensor
COPY docker/entrypoint.sh /entrypoint.sh

ENTRYPOINT ["/entrypoint.sh"]
CMD ["--help"]
