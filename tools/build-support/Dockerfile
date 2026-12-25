# SPDX-License-Identifier: GPL-2.0-only
# Cloud/Linux x86_64 cross-build container for UniXNU-liuqin (Xiaomi Pad 6 Pro, SM8475):
#   - Ubuntu 24.04 LTS + host LLVM/Clang 18 + libclang-18 + GCC 13 + EDK II tools
#   - AArch64-only Apple/XNU cross-Clang with __builtin_xnu_type_* (llvm-xnu-builtin-type.patch)
#   - cctools-port 1030.6.3-ld64-956.6 + swift-corelibs-libdispatch + bootstrap_cmds mig + iig-port
#   - xnu-host-cc + lzfse + rcodesign + openstep_parser + xcrun/plutil/codesign/clang shims
# Zero proprietary Apple SDK or Xcode required to compile XNU 12377.121.6 and liuqin drivers.

FROM ubuntu:24.04 AS base

RUN set -eu; \
    apt-get update -qq; \
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
      acpica-tools autoconf automake bison build-essential bzip2 ca-certificates ccache \
      clang-18 cmake cpio curl device-tree-compiler file flex \
      gcc-13 g++-13 gcc-13-aarch64-linux-gnu gcc-aarch64-linux-gnu \
      git glslang-tools libbsd-dev libclang-18-dev libelf1t64 libfdt-dev libfdt1 \
      liblzfse1 libssl-dev libtool llvm-18 llvm-18-dev lld-18 m4 meson mtools nasm \
      ninja-build patch pax pkg-config python3 python3-cryptography python3-dev \
      python3-mako python3-packaging python3-pip python3-venv python3-yaml rsync \
      tcsh unifdef uuid-dev wget xz-utils zlib1g-dev zstd 7zip >/dev/null; \
    rm -rf /var/lib/apt/lists/*; \
    for t in clang:clang-18 clang++:clang++-18 ld.lld:ld.lld-18 lld:lld-18 \
             llvm-ar:llvm-ar-18 llvm-config:llvm-config-18 llvm-nm:llvm-nm-18 \
             llvm-objcopy:llvm-objcopy-18 llvm-objdump:llvm-objdump-18 \
             llvm-ranlib:llvm-ranlib-18 llvm-strip:llvm-strip-18; do \
      ln -sf "/usr/bin/${t#*:}" "/usr/local/bin/${t%%:*}"; \
    done

FROM base AS toolchain-builder
ARG JOBS=4
ARG RCODESIGN_URL=https://github.com/indygreg/apple-platform-rs/releases/download/apple-codesign%2F0.29.0/apple-codesign-0.29.0-x86_64-unknown-linux-musl.tar.gz
ARG RCODESIGN_SHA256=dbe85cedd8ee4217b64e9a0e4c2aef92ab8bcaaa41f20bde99781ff02e600002
ARG OPENSTEP_URL=https://files.pythonhosted.org/packages/b5/29/c8212e5b3f7e0f164b425e19f0b58780751d744773805dc35c5b16487a30/openstep_parser-2.0.3-py3-none-any.whl
ARG OPENSTEP_SHA256=f219954501e92ced2d3589781201786a930e9a8738128f193b4a425bbee517be

COPY tools/linux /tmp/linux-tools

# Build the complete open-source XNU cross-toolchain (patched AArch64 clang with
# __builtin_xnu_type_*, cctools-port ld64-956.6, swift-corelibs-libdispatch,
# bootstrap_cmds mig, iig-port, xnu-host-cc, lzfse, and xcrun/plutil/codesign shims).
RUN set -eu; \
    TMPDIR=/var/tmp python3 /tmp/linux-tools/setup-toolchain.py \
      --package-manager none \
      --llvm-config /usr/bin/llvm-config-18 \
      --no-assertions \
      -j "${JOBS}" \
      /opt/apple-toolchain; \
    rm -rf /tmp/linux-tools /var/tmp/unixnu-toolchain-*

RUN set -eu; \
    mkdir -p /opt/apple-toolchain/bin /opt/apple-toolchain/python-deps; \
    curl -sSfL -o /tmp/rcodesign.tar.gz "${RCODESIGN_URL}"; \
    echo "${RCODESIGN_SHA256}  /tmp/rcodesign.tar.gz" | sha256sum -c -; \
    tar -xzf /tmp/rcodesign.tar.gz --wildcards --strip-components=1 -C /opt/apple-toolchain/bin '*/rcodesign'; \
    chmod 755 /opt/apple-toolchain/bin/rcodesign; \
    curl -sSfL -o /tmp/openstep_parser.whl "${OPENSTEP_URL}"; \
    echo "${OPENSTEP_SHA256}  /tmp/openstep_parser.whl" | sha256sum -c -; \
    python3 -c 'import zipfile; zipfile.ZipFile("/tmp/openstep_parser.whl").extractall("/opt/apple-toolchain/python-deps")'; \
    rm -f /tmp/rcodesign.tar.gz /tmp/openstep_parser.whl

FROM base
COPY --from=toolchain-builder /opt/apple-toolchain /opt/apple-toolchain
COPY --from=toolchain-builder /usr/bin/xcrun /usr/bin/plutil /usr/bin/codesign /usr/bin/

RUN set -eu; \
    ln -sf /opt/apple-toolchain/bin/rcodesign /usr/local/bin/rcodesign; \
    printf '%s\n' \
      /opt/apple-toolchain/CommandLineTools/usr/lib \
      /opt/apple-toolchain/CommandLineTools/usr/libdispatch/lib \
      /usr/lib/llvm-18/lib \
      >/etc/ld.so.conf.d/apple-toolchain.conf; \
    ldconfig; \
    XNU_TOOLCHAIN_BIN="/opt/apple-toolchain/CommandLineTools/usr/bin /opt/apple-toolchain/XcodeDefault.xctoolchain/usr/bin" \
    CROSS_CLANG=/opt/apple-toolchain/llvm/bin/clang \
    sh -c ' \
      set -eu; \
      test "$(xcrun -find clang)" = "/opt/apple-toolchain/CommandLineTools/usr/bin/clang"; \
      test "$(xcrun -find ld)" = "/opt/apple-toolchain/CommandLineTools/usr/bin/ld"; \
      test "$(xcrun -find mig)" = "/opt/apple-toolchain/CommandLineTools/usr/bin/mig"; \
      test "$(xcrun -find iig)" = "/opt/apple-toolchain/XcodeDefault.xctoolchain/usr/bin/iig"; \
      printf "#if __has_builtin(__builtin_xnu_type_summary)\nXNU_BUILTIN_OK\n#endif\n" \
        | xcrun clang -E - | grep -q XNU_BUILTIN_OK; \
      /opt/apple-toolchain/CommandLineTools/usr/bin/ld -v >/dev/null 2>&1 || true; \
      /opt/apple-toolchain/bin/lzfse -h >/dev/null 2>&1 || true; \
      rcodesign --version >/dev/null; \
      echo "PASS: XNU arm64e cross-toolchain container self-test" \
    '

ENV UNIXNU_TOOLCHAIN=/opt/apple-toolchain
ENV PATH=/opt/apple-toolchain/bin:/usr/lib/llvm-18/bin:$PATH
ENV PYTHONPATH=/opt/apple-toolchain/python-deps
