#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Standalone (non-root, non-DKMS) out-of-tree builder for nouveau.ko.
# Stages matching upstream drivers/gpu/drm/nouveau sources into ./build,
# applies the 41-patch series, and compiles ./build/nouveau.ko.
#
# Usage:
#   ./scripts/build-kmod.sh [--kver <release>] [--nouveau-src <dir>]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KVER="$(uname -r)"
OUT_DIR="${REPO_ROOT}/build"
NOUVEAU_SRC="${NOUVEAU_SRC_DIR:-}"

while [ $# -gt 0 ]; do
	case "$1" in
		--kver)
			KVER="${2:?missing value for --kver}"
			shift 2
			;;
		--nouveau-src)
			NOUVEAU_SRC="${2:?missing value for --nouveau-src}"
			shift 2
			;;
		--out-dir)
			OUT_DIR="${2:?missing value for --out-dir}"
			shift 2
			;;
		-h|--help)
			echo "Usage: $0 [--kver <release>] [--nouveau-src <dir>] [--out-dir <dir>]"
			exit 0
			;;
		*)
			echo "Unknown option: $1" >&2
			exit 2
			;;
	esac
done

KSRC="/lib/modules/${KVER}/build"
if [ ! -d "$KSRC" ]; then
	echo "ERROR: Kernel build headers not found at ${KSRC}" >&2
	exit 1
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cp -a "${REPO_ROOT}/patches" "${REPO_ROOT}/scripts" "$OUT_DIR/"

(
	cd "$OUT_DIR"
	NOUVEAU_SRC_DIR="$NOUVEAU_SRC" NOUVEAU_GP104_CACHE="${OUT_DIR}/.cache" \
		bash scripts/dkms-pre-build.sh "$KVER" "$KSRC"
)

make -C "$KSRC" M="$OUT_DIR" -j"$(nproc)" modules
echo "[nouveau-gp104] Built ${OUT_DIR}/nouveau.ko for kernel ${KVER}"
