# Reproducible build of GaelcoLoader.AppImage.
#
#   # produce ./dist/GaelcoLoader.AppImage (x86_64) and
#   # ./dist/GaelcoLoader-aarch64.AppImage on the host:
#   docker buildx build --target artifact --output type=local,dest=dist .
#
#   # or build the full image and copy the artifacts out of it:
#   docker build -t gaelco-loader .
#   id=$(docker create gaelco-loader); docker cp "$id:/out/." .; docker rm "$id"

# box64 for the aarch64 AppImage, which runs the i386 loader with box64's
# 32-bit mode (box32). gcc-multilib and the aarch64 cross compiler cannot be
# installed together, so it is cross-built in a stage of its own.
FROM ubuntu:22.04 AS box64

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        ca-certificates \
        cmake \
        make \
        git \
        python3 \
        gcc-aarch64-linux-gnu \
        libc6-dev-arm64-cross \
    && rm -rf /var/lib/apt/lists/*

ARG BOX64_VERSION=v0.4.4
RUN git clone --depth 1 --branch "${BOX64_VERSION}" https://github.com/ptitSeb/box64.git /tmp/box64 && \
    cmake -S /tmp/box64 -B /tmp/box64/build \
        -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
        -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_ASM_COMPILER=aarch64-linux-gnu-gcc \
        -DCMAKE_BUILD_TYPE=Release -DNOGIT=1 \
        -DARM64=1 -DARM_DYNAREC=ON -DBOX32=ON && \
    cmake --build /tmp/box64/build --target box64 --parallel "$(nproc)" && \
    install -D -m 0755 /tmp/box64/build/box64 /out/box64

FROM ubuntu:22.04 AS build

ENV DEBIAN_FRONTEND=noninteractive

# gaelco + gaelco-preload.so are 32-bit (i386), so enable Ubuntu multiarch and
# pull the i386 toolchain and the -dev packages the loader links against.
RUN dpkg --add-architecture i386 && \
    apt-get update && \
    apt-get install -y --no-install-recommends \
        ca-certificates \
        cmake \
        build-essential \
        gcc-multilib \
        g++-multilib \
        pkg-config \
        file \
        wget \
        git \
        patchelf \
        squashfs-tools \
        desktop-file-utils \
        libsdl2-dev:i386 \
        libx11-dev:i386 \
        libxxf86vm-dev:i386 \
        libgl1-mesa-dev:i386 \
        libgl-dev:i386 \
        libglx-dev:i386 \
        libglu1-mesa-dev:i386 \
        zlib1g-dev:i386 \
        libzstd-dev:i386 \
        freeglut3:i386 \
        libxmu6:i386 \
    && rm -rf /var/lib/apt/lists/*

# Find the i386 zlib, zstd and libchdr.
ENV PKG_CONFIG_PATH=/usr/lib/i386-linux-gnu/pkgconfig

# libchdr reads the games' CHD images; Ubuntu does not package it, so build it
# for i386 from a pinned commit.
ARG LIBCHDR_COMMIT=72db197125ab29f1ef3bec4066884ec0e10851c8
RUN git clone https://github.com/rtissera/libchdr.git /tmp/libchdr && \
    git -C /tmp/libchdr checkout "${LIBCHDR_COMMIT}" && \
    cmake -S /tmp/libchdr -B /tmp/libchdr/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32 \
        -DCMAKE_LIBRARY_ARCHITECTURE=i386-linux-gnu \
        -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib/i386-linux-gnu \
        -DBUILD_SHARED_LIBS=ON -DWITH_SYSTEM_ZLIB=ON -DWITH_SYSTEM_ZSTD=ON \
        -DCHDR_WANT_TESTS=OFF && \
    cmake --build /tmp/libchdr/build --parallel "$(nproc)" && \
    cmake --install /tmp/libchdr/build && \
    rm -rf /tmp/libchdr

COPY --from=box64 /out/box64 /usr/local/bin/box64-aarch64

# linuxdeploy and the appimagetool it calls cannot use FUSE inside a container.
ENV APPIMAGE_EXTRACT_AND_RUN=1

WORKDIR /src
COPY . .

RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && \
    cmake --build build --parallel "$(nproc)"

RUN scripts/build-app-image && \
    BOX64=/usr/local/bin/box64-aarch64 scripts/build-app-image aarch64 && \
    mkdir -p /out && \
    cp GaelcoLoader.AppImage GaelcoLoader-aarch64.AppImage /out/ && \
    file /out/*.AppImage

# Thin final stage: `--output type=local` then yields just the AppImage.
FROM scratch AS artifact
COPY --from=build /out/ /
