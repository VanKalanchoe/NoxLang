#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXT_SRC="${ROOT_DIR}/editors/vscode"
EXT_DST="${HOME}/.vscode/extensions/noxiouse.noxlang-0.1.0"

echo "============================================================================"
echo "Installing NoxLang VS Code Extension"
echo "  From: ${EXT_SRC}"
echo "  To:   ${EXT_DST}"
echo "============================================================================"

if [[ ! -f "${EXT_SRC}/package.json" ]]; then
    echo "ERROR: Could not find VS Code extension source at \"${EXT_SRC}\"."
    exit 1
fi

NOXLANG_BIN="${ROOT_DIR}/build/noxlang"
if [[ -x "${ROOT_DIR}/build/Release/noxlang" ]]; then
    NOXLANG_BIN="${ROOT_DIR}/build/Release/noxlang"
elif [[ -x "${ROOT_DIR}/build/Debug/noxlang" ]]; then
    NOXLANG_BIN="${ROOT_DIR}/build/Debug/noxlang"
elif [[ ! -x "${NOXLANG_BIN}" ]]; then
    echo "NOTE: \"${NOXLANG_BIN}\" is not built yet. Build NoxLang so the live LSP can start."
fi

rm -rf "${EXT_DST}"
mkdir -p "${EXT_DST}"
cp -R "${EXT_SRC}/." "${EXT_DST}/"
printf '%s\n' "${NOXLANG_BIN}" > "${EXT_DST}/noxlang_path.txt"

echo
echo "Installed NoxLang VS Code extension!"
echo "  Compiler / LSP path configured automatically:"
echo "    ${NOXLANG_BIN}"
echo
echo "Next step: Reload VS Code and open any .noxl file."
