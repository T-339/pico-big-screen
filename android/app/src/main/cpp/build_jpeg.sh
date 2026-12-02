#!/usr/bin/env bash
# Builds libjpeg-turbo (TurboJPEG API, static, arm64 with NEON) with the Android NDK into third_party/ljt-install.
# libjpeg-turbo doesn't support being built inside another CMake project, so it's built on its own first.
set -euo pipefail
cd "$(dirname "$0")/third_party"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-}}"
[ -n "$NDK" ] || { echo "Set ANDROID_NDK_HOME"; exit 1; }
if [ ! -d libjpeg-turbo ]; then
  git clone --depth 1 --branch 3.0.4 https://github.com/libjpeg-turbo/libjpeg-turbo.git
fi
cmake -S libjpeg-turbo -B ljt-build \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_SHARED=OFF -DENABLE_STATIC=ON \
  -DWITH_TURBOJPEG=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="$PWD/ljt-install"
cmake --build ljt-build -j4 --target turbojpeg-static
cmake --install ljt-build --component lib 2>/dev/null || true
mkdir -p ljt-install/lib ljt-install/include
cp ljt-build/libturbojpeg.a ljt-install/lib/
cp libjpeg-turbo/turbojpeg.h ljt-install/include/
echo "libjpeg-turbo ready"
