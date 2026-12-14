#!/usr/bin/env bash
# Build Unicorn for Classic TTS: x86 guest only, interpreter (TCI) mode,
# static library + headers into engine-lib/.
#
# Why a fork: upstream Unicorn 2.x ships only JIT TCG backends — the QEMU
# tiny code interpreter was stripped — and iOS forbids JIT / executable
# anonymous memory in apps and (especially) speech extensions. A JIT build
# would compile, link, install, and then die the first time VoiceOver asked
# it to speak. So we build the pinned no-JIT fork instead:
#
#   1rhino2/unicorn-tci — Unicorn 2.1.4 + Naville's feature/tci commits
#   restoring QEMU's tcg/tci.c, with -DUNICORN_INTERPRETER=on mapping the
#   code buffer read+write only (no PROT_EXEC, no MAP_JIT). GPL-2.0.
#   https://github.com/1rhino2/unicorn-tci
#
# The C tree inside that repo is unicorn-engine-sys-tci/. We fetch a pinned
# commit tarball, verify its SHA-256, and never vendor the source.
# NOTE: GitHub archive tarballs are not guaranteed bit-stable forever; if
# the checksum ever mismatches, verify the commit by hand before re-pinning
# — do not just update the hash to whatever downloaded.
#
# Usage:
#   scripts/build-unicorn-ios.sh [out-dir]     # default: engine-lib
# Environment:
#   CLASSIC_UNICORN_TARGET=ios|host   host = native build, for local
#                                     validation/smoke tests only.
#   CLASSIC_UNICORN_FORCE=1           rebuild even if engine-lib is current.
#
# Output (out-dir):
#   libunicorn.a            all-in-one static archive (legacy archive mode)
#   include/unicorn/*.h     public headers
#   COPYING.unicorn         Unicorn's GPL-2.0 licence text
#   UNICORN-VERSION.txt     pinned commit + tarball SHA-256 + build mode
set -euo pipefail
# Surface failures as GitHub Actions annotations (job logs are not public).
trap 'echo "::error::build-unicorn-ios.sh failed at line $LINENO"; for f in unicorn-build/cmake-configure-*.log; do [ -f "$f" ] && tail -n 30 "$f" | while IFS= read -r l; do echo "::error::$l"; done; done' ERR
cd "$(dirname "$0")/.."
ROOT=$PWD
OUT=${1:-engine-lib}
TARGET=${CLASSIC_UNICORN_TARGET:-ios}

UNICORN_TCI_COMMIT="e3f075a62742913bb734a55a474aec65c9e5745e"
UNICORN_TCI_SHA256="eb8bad9a94fec1428bd5efb7a676d7c6687da03e4e6134fec149d192bfb4f6ac"
UNICORN_TCI_URL="https://github.com/1rhino2/unicorn-tci/archive/${UNICORN_TCI_COMMIT}.tar.gz"
# Upstream base of the fork, for the record: unicorn-engine/unicorn 2.1.4,
# tarball SHA-256 ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4.

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
STAMP="$OUT/UNICORN-VERSION.txt"
WANT="commit=$UNICORN_TCI_COMMIT sha256=$UNICORN_TCI_SHA256 target=$TARGET arch=x86 interpreter=on"

if [ "${CLASSIC_UNICORN_FORCE:-0}" != "1" ] && [ -f "$OUT/libunicorn.a" ] \
   && [ -f "$STAMP" ] && grep -qxF "$WANT" "$STAMP"; then
  echo "Unicorn already built in $OUT ($WANT). Set CLASSIC_UNICORN_FORCE=1 to rebuild."
  exit 0
fi

for tool in curl tar cmake; do
  command -v "$tool" >/dev/null 2>&1 || {
    echo "build-unicorn-ios.sh: '$tool' not found. Install it (CI: brew install cmake)." >&2
    exit 1
  }
done
if [ "$TARGET" = "ios" ]; then
  command -v xcrun >/dev/null 2>&1 || {
    echo "build-unicorn-ios.sh: xcrun not found; iOS builds need Xcode on macOS." >&2
    echo "For a native validation build instead: CLASSIC_UNICORN_TARGET=host $0" >&2
    exit 1
  }
fi

WORK="$ROOT/unicorn-build"
mkdir -p "$WORK"
TARBALL="$WORK/unicorn-tci-${UNICORN_TCI_COMMIT}.tar.gz"
if [ ! -f "$TARBALL" ]; then
  echo "Downloading pinned unicorn-tci commit $UNICORN_TCI_COMMIT"
  curl -fL --retry 3 --max-time 600 -o "$TARBALL.tmp" "$UNICORN_TCI_URL"
  mv "$TARBALL.tmp" "$TARBALL"
fi
echo "Verifying SHA-256"
if command -v shasum >/dev/null 2>&1; then
  echo "$UNICORN_TCI_SHA256  $TARBALL" | shasum -a 256 -c -
else
  echo "$UNICORN_TCI_SHA256  $TARBALL" | sha256sum -c -
fi

SRC="$WORK/src"
rm -rf "$SRC"
mkdir -p "$SRC"
tar xzf "$TARBALL" -C "$SRC" --strip-components=1
C_SRC="$SRC/unicorn-engine-sys-tci"
[ -f "$C_SRC/CMakeLists.txt" ] || {
  echo "build-unicorn-ios.sh: $C_SRC/CMakeLists.txt missing; tarball layout changed." >&2
  exit 1
}
grep -q "option(UNICORN_INTERPRETER" "$C_SRC/CMakeLists.txt" || {
  echo "build-unicorn-ios.sh: this source has no UNICORN_INTERPRETER option." >&2
  echo "Refusing to build a JIT Unicorn: it cannot run in an iOS speech extension." >&2
  exit 1
}

BUILD="$WORK/build-$TARGET"
rm -rf "$BUILD"

CMAKE_ARGS=(
  -DCMAKE_BUILD_TYPE=Release
  -DBUILD_SHARED_LIBS=OFF
  -DUNICORN_LEGACY_STATIC_ARCHIVE=ON
  -DUNICORN_ARCH=x86
  -DUNICORN_INTERPRETER=ON
  -DUNICORN_BUILD_TESTS=OFF
  -DUNICORN_INSTALL=OFF
  -DUNICORN_LOGGING=OFF
  -DUNICORN_FUZZ=OFF
  -DZIG_BUILD=OFF
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
)

if [ "$TARGET" = "ios" ]; then
  SDK=$(xcrun --sdk iphoneos --show-sdk-path)
  CLANG=$(xcrun --sdk iphoneos -f clang)
  echo "Building Unicorn for iOS arm64 (SDK: $SDK)"
  # The fork's CMake runs QEMU's configure with --cc=${CMAKE_C_COMPILER};
  # the -target/-isysroot flags ride along in CMAKE_C_FLAGS so configure
  # probes and the real compile both cross-compile for the device.
  CMAKE_ARGS+=(
    -DCMAKE_SYSTEM_NAME=iOS
    -DCMAKE_OSX_SYSROOT=iphoneos
    -DCMAKE_OSX_ARCHITECTURES=arm64
    -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0
    -DCMAKE_C_COMPILER="$CLANG"
    -DCMAKE_C_FLAGS="-target arm64-apple-ios16.0 -isysroot $SDK -DCONFIG_TCG_INTERPRETER=1"
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
  )
else
  echo "Building Unicorn for the host (validation only; not for the IPA)"
fi

cmake -S "$C_SRC" -B "$BUILD" "${CMAKE_ARGS[@]}" 2>&1 | tee "$WORK/cmake-configure-$TARGET.log"
grep -qi "interpreter.*yes" "$WORK/cmake-configure-$TARGET.log" || {
  echo "build-unicorn-ios.sh: QEMU configure did not report 'interpreter yes'." >&2
  echo "Refusing to ship a possible JIT build. See $WORK/cmake-configure-$TARGET.log" >&2
  exit 1
}
cmake --build "$BUILD" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

[ -f "$BUILD/libunicorn.a" ] || {
  echo "build-unicorn-ios.sh: libunicorn.a was not produced." >&2
  exit 1
}

# Prove the archive really is the interpreter build with the x86 guest:
# it must export uc_open and contain TCI interpreter symbols.
NM=nm
[ "$TARGET" = "ios" ] && NM=$(xcrun --sdk iphoneos -f nm)
"$NM" "$BUILD/libunicorn.a" > "$WORK/nm-$TARGET.txt" 2>/dev/null || true
grep -q "uc_open" "$WORK/nm-$TARGET.txt" || {
  echo "build-unicorn-ios.sh: libunicorn.a does not export uc_open." >&2
  exit 1
}
grep -qi "tci" "$WORK/nm-$TARGET.txt" || {
  echo "build-unicorn-ios.sh: no TCI interpreter symbols in libunicorn.a." >&2
  echo "This looks like a JIT build, which cannot run on iOS. Refusing." >&2
  exit 1
}
if [ "$TARGET" = "ios" ]; then
  lipo -info "$BUILD/libunicorn.a" | tee "$WORK/lipo.txt"
  grep -q "arm64" "$WORK/lipo.txt" || {
    echo "build-unicorn-ios.sh: libunicorn.a is not arm64." >&2
    exit 1
  }
fi

mkdir -p "$OUT/include/unicorn"
cp "$BUILD/libunicorn.a" "$OUT/libunicorn.a"
cp "$C_SRC"/include/unicorn/*.h "$OUT/include/unicorn/"
cp "$C_SRC/COPYING" "$OUT/COPYING.unicorn"
printf '%s\n' "$WANT" > "$STAMP"
echo "Unicorn (x86 guest, TCI interpreter, no JIT) built:"
ls -lh "$OUT/libunicorn.a"
echo "Headers: $OUT/include/unicorn/"
