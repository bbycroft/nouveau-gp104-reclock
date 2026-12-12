#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Install or remove the nouveau-gp104 DKMS module.
#
# Usage:
#   sudo ./scripts/install-dkms.sh [--kver <kernel-release>] [--nouveau-src <dir>]
#   sudo ./scripts/install-dkms.sh --uninstall

set -euo pipefail

PKG_NAME="nouveau-gp104"
PKG_VER="0.1.0"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DKMS_SRC="/usr/src/${PKG_NAME}-${PKG_VER}"

KVER="$(uname -r)"
UNINSTALL=0
CUSTOM_NOUVEAU_SRC=""

usage() {
	cat <<EOF
Usage:
  sudo $0 [options]

Options:
  --kver <release>       Target kernel release (default: $(uname -r))
  --nouveau-src <dir>    Bundle an existing drivers/gpu/drm/nouveau directory
                         for offline DKMS builds
  --uninstall            Remove ${PKG_NAME}/${PKG_VER} from DKMS and /usr/src
  -h, --help             Show this help message
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
		--kver)
			KVER="${2:?missing value for --kver}"
			shift 2
			;;
		--nouveau-src)
			CUSTOM_NOUVEAU_SRC="${2:?missing value for --nouveau-src}"
			shift 2
			;;
		--uninstall)
			UNINSTALL=1
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			echo "Unknown option: $1" >&2
			usage >&2
			exit 2
			;;
	esac
done

if [ "$(id -u)" -ne 0 ]; then
	echo "ERROR: Please run as root (e.g. sudo $0 $*)" >&2
	exit 1
fi

if ! command -v dkms >/dev/null 2>&1; then
	echo "ERROR: 'dkms' is not installed. Install dkms and your kernel headers first." >&2
	exit 1
fi

if [ "$UNINSTALL" -eq 1 ]; then
	if dkms status -m "$PKG_NAME" -v "$PKG_VER" | grep -q "$PKG_NAME"; then
		dkms remove -m "$PKG_NAME" -v "$PKG_VER" --all
	fi
	rm -rf "$DKMS_SRC"
	depmod -a "$KVER" || true
	echo "[${PKG_NAME}] Uninstalled DKMS module. Rebuild initramfs if nouveau is loaded in early boot."
	exit 0
fi

if [ ! -d "/lib/modules/${KVER}/build" ]; then
	echo "ERROR: Kernel headers not found at /lib/modules/${KVER}/build" >&2
	echo "Install linux-headers-${KVER} (Debian/Ubuntu), linux-headers (Arch), or kernel-devel (Fedora)." >&2
	exit 1
fi

if dkms status -m "$PKG_NAME" -v "$PKG_VER" | grep -q "$PKG_NAME"; then
	echo "[${PKG_NAME}] Removing previous DKMS registration..."
	dkms remove -m "$PKG_NAME" -v "$PKG_VER" --all
fi

echo "[${PKG_NAME}] Installing package sources into ${DKMS_SRC}..."
rm -rf "$DKMS_SRC"
mkdir -p "$DKMS_SRC"
cp -a "${REPO_ROOT}/dkms.conf" "${REPO_ROOT}/LICENSE" "${REPO_ROOT}/README.md" \
      "${REPO_ROOT}/patches" "${REPO_ROOT}/scripts" "$DKMS_SRC/"
chmod +x "${DKMS_SRC}/scripts/"*.sh

if [ -n "$CUSTOM_NOUVEAU_SRC" ]; then
	if [ ! -f "${CUSTOM_NOUVEAU_SRC}/nouveau_drm.c" ]; then
		echo "ERROR: --nouveau-src '${CUSTOM_NOUVEAU_SRC}' does not contain nouveau_drm.c" >&2
		exit 1
	fi
	mkdir -p "${DKMS_SRC}/upstream-nouveau"
	cp -a "${CUSTOM_NOUVEAU_SRC}/." "${DKMS_SRC}/upstream-nouveau/"
fi

dkms add -m "$PKG_NAME" -v "$PKG_VER"
dkms build -m "$PKG_NAME" -v "$PKG_VER" -k "$KVER"
dkms install -m "$PKG_NAME" -v "$PKG_VER" -k "$KVER" --force

cat <<EOF

[${PKG_NAME}] Installed nouveau.ko for kernel ${KVER}!

Next steps:
  1. Ensure the versioned R580 firmware trio (*-580.bin) is installed:
       python3 tools/extract-gp104-pmu.py --check /lib/firmware/nvidia/gp104
  2. If your distro packs nouveau into initramfs, refresh it once:
       Debian/Ubuntu: sudo update-initramfs -u -k ${KVER}
       Arch (mkinitcpio): sudo mkinitcpio -P
       Fedora (dracut): sudo dracut --force --kver ${KVER}
  3. Reboot to load the new module (recommended; live reload requires stopping
     display managers and unbinding vtcon + PCI HDA audio first):
       sudo reboot
  4. Clocks remain at VBIOS boot defaults until you opt in via debugfs or
     nouveau.config=NvClkMode=auto (see README.md §3.3).
EOF
