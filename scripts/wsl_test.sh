#!/usr/bin/env bash
# Configure, build, and test a WSL preset for market-data-engine.
# Usage: bash scripts/wsl_test.sh <preset>
#   e.g. bash scripts/wsl_test.sh wsl-gcc-release
#        bash scripts/wsl_test.sh wsl-gcc-tsan
#        bash scripts/wsl_test.sh wsl-gcc-asan
#
# Source can stay on /mnt/c. Build dir goes to the WSL-native filesystem at
# ~/build/market-data-engine/<preset> for speed and correct file locking.

set -euo pipefail

PRESET="${1:?Usage: wsl_test.sh <preset>}"

# Resolve source dir (this script lives in scripts/ under the project root)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SOURCE_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

BUILD_DIR="${HOME}/build/market-data-engine/${PRESET}"

echo "=== Preset:    ${PRESET}"
echo "=== Source:    ${SOURCE_DIR}"
echo "=== Build dir: ${BUILD_DIR}"
echo ""

# Clean and configure
rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}"

cmake -S "${SOURCE_DIR}" -B "${BUILD_DIR}" --preset "${PRESET}"

# Build (Unix Makefiles, use nproc for parallel)
JOBS="$(nproc 2>/dev/null || echo 4)"
cmake --build "${BUILD_DIR}" -j "${JOBS}"

# Run tests
echo ""
echo "=== Running tests ==="
if [ "${PRESET}" = "wsl-gcc-tsan" ]; then
    # TSan on this WSL2 kernel aborts with "unexpected memory mapping"
    # unless ASLR is disabled via setarch -R.
    ARCH="$(uname -m)"
    setarch "${ARCH}" -R ctest --test-dir "${BUILD_DIR}" --output-on-failure
else
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

echo ""
echo "=== ${PRESET}: all tests passed ==="
