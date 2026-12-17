# ClusterFuzzLite builds crocket's fuzz targets in this image (build.sh).
#
# crocket is C++26 with static reflection, which only GCC 16.2 compiles, so the
# image is ClusterFuzzLite's builder (for libFuzzer and the compile script) plus
# GCC 16.2 from crocket's toolchain image. GCC 16.2 runs on the builder's
# Ubuntu 24.04.
FROM ghcr.io/sean3z/crocket-toolchain:gcc-16.2@sha256:01a67483c60a94ea58bee7f7a65e9c9739b0b7f86e56a2610fc5bdf6292fcf7e AS toolchain

FROM gcr.io/oss-fuzz-base/base-builder:v1@sha256:2c4bb830ab74f9ade2249dbd79755d9fe9558f3f8c384b61b78bfc3f63561349
COPY --from=toolchain /opt/gcc-16.2 /opt/gcc-16.2
# GCC 16.2's assembler output uses directives (.base64) that the builder's
# binutils 2.42 does not know, so binutils 2.46 comes from the toolchain image
# too, found first on PATH under the names GCC looks for.
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-as /opt/binutils/as
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-ld.bfd /opt/binutils/ld
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-ld.bfd /opt/binutils/ld.bfd
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-ar /opt/binutils/ar
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-nm /opt/binutils/nm
COPY --from=toolchain /usr/bin/x86_64-linux-gnu-ranlib /opt/binutils/ranlib
COPY --from=toolchain /usr/lib/x86_64-linux-gnu/libbfd-2.46-system.so /usr/lib/x86_64-linux-gnu/libsframe.so.3.0.0 /usr/lib/x86_64-linux-gnu/
RUN ln -sfn libsframe.so.3.0.0 /usr/lib/x86_64-linux-gnu/libsframe.so.3 && ldconfig
ENV PATH=/opt/binutils:$PATH
# The builder has no zlib headers, which h2o looks for, and no Ninja. Its
# CMake 3.29 does not know the CXX26 dialect that crocket's linker check asks
# for, so a newer CMake is installed from PyPI.
RUN apt-get update -q \
 && apt-get install -y -q --no-install-recommends zlib1g-dev ninja-build \
 && rm -rf /var/lib/apt/lists/* \
 && pip3 install --no-cache-dir cmake==4.2.3
COPY . $SRC/crocket
WORKDIR $SRC/crocket
COPY .clusterfuzzlite/build.sh $SRC/build.sh
