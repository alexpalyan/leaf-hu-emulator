#!/bin/bash
# Build the Linux package for glibc 2.27 and newer (Ubuntu 18.04 and later).
# Runs inside the image from scripts/clarion/glibc227/Dockerfile, with the
# source tree mounted at the current directory:
#
#   docker run --rm -v "$PWD:/src" IMAGE scripts/clarion/glibc227/build.sh OUT TAG
#
# The archive lands in OUT as qemu-clarion-TAG-glibc2.27-linux-x86_64.tar.gz.
# The build fails if anything in it needs a glibc symbol newer than 2.27.
set -euo pipefail

out=${1:?usage: build.sh OUT TAG}
tag=${2:?usage: build.sh OUT TAG}
max=2.27

mkdir -p "$out" build-glibc227
cd build-glibc227
../configure --cc=gcc-11 --cxx=g++-11 --python=/opt/py312/bin/python3.12 \
    --target-list=arm-softmmu,sh4-softmmu --disable-werror --enable-plugins \
    --disable-docs --enable-slirp --enable-sdl --enable-png --disable-gtk
ninja qemu-system-arm qemu-system-sh4 qemu-img qemu-clarion contrib-plugins
cd ..
archive=$(scripts/clarion/package.sh -b build-glibc227 -o "$out" "$tag-glibc$max")

# The newest glibc symbol version anything in the package requires.
chk=$(mktemp -d)
tar -C "$chk" -xzf "$archive"
# objdump fails on the scripts in the package, which are not ELF files.
need=$( { find "$chk" -type f \( -name '*.so*' -o -perm -u+x \) \
              -exec objdump -T {} + 2> /dev/null || true; } |
       grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
rm -rf "$chk"
echo "$archive requires $need" >&2
if [ "$(printf '%s\n' "GLIBC_$max" "$need" | sort -V | tail -1)" != "GLIBC_$max" ]; then
    echo "$need is newer than GLIBC_$max" >&2
    exit 1
fi
echo "$archive"
