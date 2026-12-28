# Toolchain image for the Linux package that runs on glibc 2.27 and newer
# (Ubuntu 18.04 and later). See scripts/clarion/glibc227/build.sh.
#
# QEMU needs GCC >= 10.4, glib >= 2.66 and Python >= 3.12, newer than
# Ubuntu 18.04 ships, so the image takes gcc-11 from the
# ubuntu-toolchain-r/test PPA and builds Python, glib, pixman, libpng, SDL2
# and libslirp from source into /opt/deps. libslirp must come from there:
# QEMU's own slirp subproject stays in the build tree, where package.sh
# cannot bundle it.
FROM ubuntu:18.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        software-properties-common gnupg ca-certificates curl xz-utils \
    && add-apt-repository -y ppa:ubuntu-toolchain-r/test \
    && apt-get update && apt-get install -y --no-install-recommends \
        gcc-11 g++-11 make pkg-config flex bison patchelf git file \
        binutils libffi-dev zlib1g-dev libbz2-dev liblzma-dev libssl-dev \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev \
        libxss-dev libxfixes-dev libxinerama-dev \
    && rm -rf /var/lib/apt/lists/* \
    && git config --system --add safe.directory '*'
ENV CC=gcc-11 CXX=g++-11
WORKDIR /tmp/src
RUN curl -fsSL https://www.python.org/ftp/python/3.12.7/Python-3.12.7.tar.xz | tar xJ \
    && cd Python-3.12.7 && ./configure --prefix=/opt/py312 -q \
    && make -j"$(nproc)" -s && make -s install && cd .. && rm -rf Python-3.12.7 \
    && /opt/py312/bin/python3.12 -m pip install -q meson==1.6.1 ninja==1.11.1.1 setuptools
# gdbus-codegen in glib 2.76 imports distutils, which Python 3.12 dropped;
# setuptools above provides it.
ENV PATH=/opt/py312/bin:$PATH \
    PKG_CONFIG_PATH=/opt/deps/lib/pkgconfig \
    LD_LIBRARY_PATH=/opt/deps/lib
RUN curl -fsSL https://download.gnome.org/sources/glib/2.76/glib-2.76.6.tar.xz | tar xJ \
    && cd glib-2.76.6 && meson setup _b --prefix=/opt/deps --libdir=lib \
        --buildtype=release -Dtests=false -Dlibmount=disabled \
        -Dselinux=disabled -Dnls=disabled -Dman=false -Dgtk_doc=false \
    && { ninja -C _b install > /tmp/l 2>&1 || { tail -60 /tmp/l; false; }; } \
    && cd .. && rm -rf glib-2.76.6
RUN curl -fsSL https://www.cairographics.org/releases/pixman-0.42.2.tar.gz | tar xz \
    && cd pixman-0.42.2 && meson setup _b --prefix=/opt/deps --libdir=lib \
        --buildtype=release -Dtests=disabled -Dgtk=disabled -Dlibpng=disabled \
    && { ninja -C _b install > /tmp/l 2>&1 || { tail -60 /tmp/l; false; }; } \
    && cd .. && rm -rf pixman-0.42.2
RUN curl -fsSL https://download.sourceforge.net/libpng/libpng-1.6.43.tar.xz | tar xJ \
    && cd libpng-1.6.43 && ./configure --prefix=/opt/deps -q \
    && make -j"$(nproc)" -s install && cd .. && rm -rf libpng-1.6.43
RUN curl -fsSL https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-2.30.9.tar.gz | tar xz \
    && cd SDL2-2.30.9 && ./configure --prefix=/opt/deps -q --disable-static \
        --disable-video-wayland --disable-video-opengles --disable-pulseaudio \
    && make -j"$(nproc)" -s install && cd .. && rm -rf SDL2-2.30.9
RUN curl -fsSL https://deb.debian.org/debian/pool/main/libs/libslirp/libslirp_4.8.0.orig.tar.bz2 \
        -o libslirp_4.8.0.orig.tar.bz2 \
    && { echo "1c2e3d30e41a055ed41f9d0b3234d0d143bc28f5ad84bb101413f830844df757  libslirp_4.8.0.orig.tar.bz2" \
        | sha256sum -c - || { echo "libslirp 4.8.0 archive checksum mismatch" >&2; exit 1; }; } \
    && tar xjf libslirp_4.8.0.orig.tar.bz2 \
    && rm libslirp_4.8.0.orig.tar.bz2 \
    && cd libslirp-v4.8.0 && meson setup _b --prefix=/opt/deps --libdir=lib \
        --buildtype=release \
    && { ninja -C _b install > /tmp/l 2>&1 || { tail -60 /tmp/l; false; }; } \
    && cd .. && rm -rf libslirp-v4.8.0
WORKDIR /src
