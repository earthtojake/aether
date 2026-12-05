#!/bin/bash
# Configure, build, install and package aether inside the Linux x64 build container.
#
# Usage: build.sh <package-name>
#
# Expects these mounts (see .github/workflows/build-linux-x64.yml):
#   /home/blender/git/blender-v520/blender.git   source, with lib/linux_x64 populated
#   /home/blender/git/blender-v520/build_release build directory
#   /opt/optix                                   OptiX SDK headers
#   /ccache                                      compiler cache
#   /install                                     install directory
#   /out                                         package output
#
# The source and build directories are the paths used for official Blender builds: nvcc derives
# symbol names in the OptiX kernels from the source path, so this keeps kernels built from unchanged
# sources identical to official ones.

set -euo pipefail

NAME=$1
JOBS=${JOBS:-$(nproc)}
SRC=/home/blender/git/blender-v520/blender.git
BUILD=/home/blender/git/blender-v520/build_release
INSTALL=/install
OUT=/out

export CCACHE_DIR=/ccache CCACHE_MAXSIZE=5G CCACHE_COMPRESS=1
export HOME=${HOME:-/tmp}

echo "::group::Toolchain"
gcc --version | head -n 1
/usr/bin/gcc --version | head -n 1
nvcc --version | tail -n 2
/usr/local/cuda-11.4/bin/nvcc --version | tail -n 2
cmake --version | head -n 1
echo "ninja $(ninja --version)"
ccache --version | head -n 1
git -C "$SRC" log -1 --format='%H %s'
git -C "$SRC" rev-parse --abbrev-ref HEAD
echo "::endgroup::"

echo "::group::Configure"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
  -C "$SRC/build_files/buildbot/config/blender_linux.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$INSTALL" \
  -DWITH_INSTALL_COPYRIGHT=ON \
  -DWITH_COMPILER_CCACHE=ON \
  -DWITH_GTESTS=OFF \
  -DWITH_LINUX_OFFICIAL_RELEASE_TESTS=OFF \
  -DWITH_SYSTEM_PYTHON_TESTS=OFF \
  -DWITH_CYCLES_CUDA_BINARIES=ON \
  -DWITH_CYCLES_DEVICE_OPTIX=ON \
  -DOPTIX_ROOT_DIR=/opt/optix \
  -DCUDA_TOOLKIT_ROOT_DIR=/usr/local/cuda-12.9 \
  -DCUDA11_TOOLKIT_ROOT_DIR=/usr/local/cuda-11.4 \
  -DCUDA11_NVCC_EXECUTABLE=/usr/local/cuda-11.4/bin/nvcc \
  -DCUDA_HOST_COMPILER=/usr/bin/gcc \
  -DWITH_CYCLES_HIP_BINARIES=OFF \
  -DWITH_CYCLES_ONEAPI_BINARIES=OFF \
  -DWITH_CYCLES_DEVICE_ONEAPI=OFF
echo "::endgroup::"

ccache -z > /dev/null
start=$(date +%s)
ninja -C "$BUILD" -j "$JOBS" install
echo "Build and install took $(( $(date +%s) - start )) s"
ccache -s

echo "::group::Compile Python modules"
# Official packages include the bytecode Blender writes on its first start.
"$INSTALL/blender" -b --factory-startup --python-expr pass
echo "$(find "$INSTALL" -name '*.pyc' | wc -l) .pyc files"
echo "::endgroup::"

echo "::group::Package"
VERSION_DIR=$(basename "$(find "$INSTALL" -mindepth 1 -maxdepth 1 -type d -name '[0-9]*.[0-9]*')")
strip --strip-all "$INSTALL/blender"
find "$INSTALL/$VERSION_DIR" -type f -name '*.so' -exec strip -s {} +
mkdir -p "$OUT/stage"
rm -rf "$OUT/stage/$NAME"
cp -a "$INSTALL" "$OUT/stage/$NAME"
tar -C "$OUT/stage" --owner=0 --group=0 -cf - "$NAME" | xz -6 -T "$JOBS" > "$OUT/$NAME.tar.xz"
rm -rf "$OUT/stage"
(cd "$OUT" && sha256sum "$NAME.tar.xz" > "$NAME.tar.xz.sha256")
ls -l "$OUT"
cat "$OUT/$NAME.tar.xz.sha256"
echo "::endgroup::"
