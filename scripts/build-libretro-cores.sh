#!/bin/sh
# Builds the three libretro cores listed in modules/libretro-native/android/src/main/jniLibs/SOURCE for every vendored ABI
# and copies lib<core>_libretro_android.so into jniLibs/<abi>/.
# Any change to SOURCE (a re-pinned commit) requires re-running spike S4 (save round trip with the web player) before release.
# Usage: scripts/build-libretro-cores.sh [core ...]   (default: all of mgba gambatte fceumm mesens; building one core leaves
# the other binaries untouched). Needs ANDROID_HOME or ANDROID_NDK_HOME, cmake, make, git.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
JNI="$ROOT/modules/libretro-native/android/src/main/jniLibs"
NDK="${ANDROID_NDK_HOME:-$(ls -d "${ANDROID_HOME:-$HOME/Library/Android/sdk}"/ndk/27.* | tail -1)}"
ABIS="${ABIS:-arm64-v8a armeabi-v7a x86_64}"
OUT="${LIBRETRO_OUT:-$JNI}" # where the binaries go (default: the module); set it to try a build without touching the repo
CORES="${*:-mgba gambatte fceumm mesens}"
want() { case " $CORES " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
case "$(uname -s)" in Darwin) HOST=darwin-x86_64 ;; *) HOST=linux-x86_64 ;; esac
TOOLS="$NDK/toolchains/llvm/prebuilt/$HOST/bin"
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

fetch() { # name -> $WORK/name checked out at the pinned commit
  line="$(grep "^$1 " "$JNI/SOURCE")"
  repo="$(echo "$line" | awk '{print $2}')"; commit="$(echo "$line" | awk '{print $3}')"
  git clone --quiet --filter=blob:none "$repo" "$WORK/$1"
  git -C "$WORK/$1" checkout --quiet "$commit"
}
triple() { case "$1" in arm64-v8a) echo aarch64-linux-android ;; armeabi-v7a) echo armv7a-linux-androideabi ;; x86_64) echo x86_64-linux-android ;; esac; }
API=26
# Linker flags for every core: 16 KB ELF alignment for Android 15+ devices, and no build-id. The build-id is a hash taken before
# stripping, so it changed with the temporary build directory and made every rebuild a different 20 bytes; without it a rebuild
# of the same pins gives byte-identical files.
PAGE="-Wl,-z,max-page-size=16384 -Wl,--build-id=none"

for c in $CORES; do fetch $c; done
for abi in $ABIS; do
  mkdir -p "$OUT/$abi"
  t="$(triple "$abi")"

  if want mgba; then
  # mGBA: CMake libretro target. Its libretro target omits the fd-backed VFS (Android's linker rejects the undefined
  # VFileOpenFD that Linux tolerates), so add vfs-fd.c to it.
  sed -i.bak 's#add_library(${BINARY_NAME}_libretro SHARED ${CORE_SRC} ${RETRO_SRC} ${CORE_VFS_SRC})#add_library(${BINARY_NAME}_libretro SHARED ${CORE_SRC} ${RETRO_SRC} ${CORE_VFS_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/src/util/vfs/vfs-fd.c)#' "$WORK/mgba/CMakeLists.txt"
  cmake -S "$WORK/mgba" -B "$WORK/mgba-$abi" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-$API -DCMAKE_BUILD_TYPE=Release -DCMAKE_SHARED_LINKER_FLAGS="$PAGE" -DBUILD_LIBRETRO=ON \
    -DBUILD_QT=OFF -DBUILD_SDL=OFF -DBUILD_GL=OFF -DBUILD_GLES2=OFF -DBUILD_GLES3=OFF -DUSE_EPOXY=OFF -DBUILD_SHARED=OFF \
    -DBUILD_STATIC=OFF -DBUILD_TEST=OFF -DBUILD_SUITE=OFF -DBUILD_PERF=OFF -DBUILD_EXAMPLE=OFF -DUSE_FFMPEG=OFF -DUSE_ZLIB=ON \
    -DUSE_MINIZIP=ON -DUSE_PNG=OFF -DUSE_LIBZIP=OFF -DUSE_SQLITE3=OFF -DUSE_ELF=OFF -DUSE_EDITLINE=OFF -DUSE_LZMA=OFF \
    -DUSE_DISCORD_RPC=OFF -DENABLE_SCRIPTING=OFF -DM_CORE_GBA=ON -DM_CORE_GB=ON -DSKIP_LIBRARY=OFF >/dev/null
  cmake --build "$WORK/mgba-$abi" --target mgba_libretro -j "$JOBS"
  cp "$(find "$WORK/mgba-$abi" -name 'mgba_libretro*.so' | head -1)" "$OUT/$abi/libmgba_libretro_android.so"
  fi

  if want gambatte; then
  # gambatte: Makefile.libretro, unix platform with the NDK compiler
  make -C "$WORK/gambatte" -f Makefile.libretro -j "$JOBS" platform=unix clean >/dev/null 2>&1 || true
  make -C "$WORK/gambatte" -f Makefile.libretro -j "$JOBS" platform=unix \
    CC="$TOOLS/$t$API-clang" CXX="$TOOLS/$t$API-clang++" AR="$TOOLS/llvm-ar" STRIP="$TOOLS/llvm-strip" LDFLAGS="$PAGE"
  cp "$WORK/gambatte/gambatte_libretro.so" "$OUT/$abi/libgambatte_libretro_android.so"
  fi

  if want fceumm; then
  # fceumm: upstream jni/Android.mk through ndk-build
  "$NDK/ndk-build" -C "$WORK/fceumm" -j "$JOBS" NDK_PROJECT_PATH="$WORK/fceumm" APP_BUILD_SCRIPT="$WORK/fceumm/jni/Android.mk" NDK_APPLICATION_MK="$WORK/fceumm/jni/Application.mk" APP_ABI="$abi" APP_PLATFORM=android-$API APP_LDFLAGS="$PAGE" \
    NDK_OUT="$WORK/fceumm-out" NDK_LIBS_OUT="$WORK/fceumm-libs"
  cp "$WORK/fceumm-libs/$abi/libretro.so" "$OUT/$abi/libfceumm_libretro_android.so"
  fi

  if want mesens; then
  # Mesen-S (SNES): its own Libretro/jni/Android.mk through ndk-build
  "$NDK/ndk-build" -C "$WORK/mesens" -j "$JOBS" NDK_PROJECT_PATH="$WORK/mesens" APP_BUILD_SCRIPT="$WORK/mesens/Libretro/jni/Android.mk" NDK_APPLICATION_MK="$WORK/mesens/Libretro/jni/Application.mk" APP_ABI="$abi" APP_PLATFORM=android-$API APP_LDFLAGS="$PAGE" \
    NDK_OUT="$WORK/mesens-out" NDK_LIBS_OUT="$WORK/mesens-libs"
  cp "$WORK/mesens-libs/$abi/libretro.so" "$OUT/$abi/libmesens_libretro_android.so"
  fi
done
for c in $CORES; do # only what this run built: rewriting the other binaries would show them as changed
  for abi in $ABIS; do "$TOOLS/llvm-strip" --strip-unneeded "$OUT/$abi/lib${c}_libretro_android.so"; done
done
for c in $CORES; do for abi in $ABIS; do ls -l "$OUT/$abi/lib${c}_libretro_android.so"; done; done
