#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENDORS_DIR="${ROOT_DIR}/vendors"

mkdir -p "${VENDORS_DIR}"

echo "============================================================================"
echo "Installing NoxLang dependencies into:"
echo "  ${VENDORS_DIR}"
echo "============================================================================"

# ----------------------------------------------------------------------------
# 1. Catch2 (v3.7.1 unit test framework)
# ----------------------------------------------------------------------------
CATCH2_VERSION="v3.7.1"
CATCH2_DIR="${VENDORS_DIR}/Catch2"

if [[ ! -f "${CATCH2_DIR}/CMakeLists.txt" ]]; then
    echo "[1/1] Cloning Catch2 ${CATCH2_VERSION} into \"${CATCH2_DIR}\"..."
    rm -rf "${CATCH2_DIR}"
    git clone --depth 1 --branch "${CATCH2_VERSION}" https://github.com/catchorg/Catch2.git "${CATCH2_DIR}"
else
    echo "[1/1] Catch2 already present in \"${CATCH2_DIR}\", skipping clone."
fi

echo
echo "All NoxLang dependencies are ready in \"${VENDORS_DIR}\"."
