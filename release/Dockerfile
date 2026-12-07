# Builder for SM64 Saturn: the SH-2 toolchain, libyaul and the port's source, no game data.
# The user's ROM is mounted at run time (release/build-disc.sh); nothing from it stays in the image.
# Build it with release/docker-build.sh (a clean git export as the context).
FROM debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential git curl ca-certificates python3 bzip2 xz-utils patch gawk \
        texinfo bison flex libelf-dev libpng-dev zlib1g-dev pkg-config cmake file xorriso \
    && ln -s /usr/bin/make /usr/local/bin/gmake \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/sm64-saturn

# 1. The SH-2 toolchain (the slow part; cached while the scripts don't change)
COPY toolchain/build-sh2.sh toolchain/fetch-sources.sh toolchain/
RUN toolchain/fetch-sources.sh \
    && (JOBS=4 toolchain/build-sh2.sh > /tmp/toolchain.log 2>&1 || (tail -60 /tmp/toolchain.log; exit 1)) \
    && rm -rf toolchain/src toolchain/build /tmp/toolchain.log

# 2. The port, the decomp and libyaul (with the port's patch), libyaul's tools, the decomp's tools
COPY . .
RUN patch -p1 -d libyaul < saturn/patches/libyaul-exception-stackdump.patch \
    && bash -c 'set +u; source yaul.env; set -u; \
        (cd libyaul && make install-release) && \
        (cd libyaul/tools && make STRIP=true && make install STRIP=true)' \
    # On Linux, ld 2.43 crashes when it loads GCC's LTO plugin while writing a raw binary
    # (make-ip links IP.BIN with OUTPUT_FORMAT binary); IP.BIN has no LTO code, so skip it
    && sed -i 's/^SH_CC_ARGS="/SH_CC_ARGS="-fno-use-linker-plugin /' toolchain/sh2/bin/make-ip \
    && grep -q '^SH_CC_ARGS="-fno-use-linker-plugin ' toolchain/sh2/bin/make-ip \
    && make -C sm64/tools -j4 \
    && chmod +x release/*.sh release/*.py

ENTRYPOINT ["/opt/sm64-saturn/release/container-build.sh"]
