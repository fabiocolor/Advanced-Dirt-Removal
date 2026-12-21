#!/bin/sh
# Build the Linux release tarball inside a manylinux_2_28 container (AlmaLinux 8,
# glibc 2.28), so the plugin loads on Rocky/Alma Linux 8 and later and on
# Ubuntu 20.04 and later. Needs Docker. CUDA 13 kernels are compiled with the
# NVIDIA nvcc Python wheels inside the container.
#   sh installers/linux/build_portable.sh [version]
# The packed dirt detection model is taken from build/models/figue-model.bin
# (tools/convert_figue_models.py); with it the command-line tool archive is built too.
# The Ringo recovery model is bundled when build/models/ringo-r23m.bin exists (its
# metadata is ofx/resources/ringo-r23m.json); otherwise the repository weights are.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
VERSION=${1:-2.0.0}
IMAGE=quay.io/pypa/manylinux_2_28_x86_64
# The container cannot read the checkout's git data, so the revision is passed in.
REVISION=$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)
docker run --rm -v "$ROOT:/src" -w /src -e VERSION="$VERSION" -e REVISION="$REVISION" -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" "$IMAGE" bash -c '
  set -e
  PY=/opt/python/cp312-cp312/bin/python
  $PY -m pip install -q cmake ninja "nvidia-cuda-nvcc>=13,<14" "nvidia-cuda-runtime>=13,<14" "nvidia-cuda-crt>=13,<14"
  export CUDA_PATH=$($PY -c "import nvidia.cu13; print(list(nvidia.cu13.__path__)[0])")
  export PATH=/opt/python/cp312-cp312/bin:$CUDA_PATH/bin:$PATH CMAKE_GENERATOR=Ninja
  FIGUE=""; [ -f build/models/figue-model.bin ] && FIGUE=-DADR_FIGUE_MODEL_FILE=/src/build/models/figue-model.bin
  RINGO=""; [ -f build/models/ringo-r23m.bin ] && RINGO="-DADR_RECOVERY_MODEL_FILE=/src/build/models/ringo-r23m.bin -DADR_RECOVERY_MODEL_JSON=/src/ofx/resources/ringo-r23m.json"
  rpm -q zlib-devel >/dev/null || dnf -y -q install zlib-devel
  sh installers/linux/build_tarball.sh "$VERSION" -DADR_WITH_CUDA=ON -DADR_WITH_OPENCL=ON -DADR_SOURCE_REVISION="$REVISION" $FIGUE $RINGO
  chown -R "$HOST_UID:$HOST_GID" build installers/linux/build'
