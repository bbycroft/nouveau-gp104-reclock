#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# DKMS PRE_BUILD / standalone source staging helper for nouveau-gp104.
# Populates the current build directory with matching upstream
# drivers/gpu/drm/nouveau sources and applies the 41-patch GP104 series.
#
# Usage (invoked automatically by DKMS in $dkms_tree/.../build):
#   sh scripts/dkms-pre-build.sh <kernelver> <kernel_source_dir>

set -euo pipefail

KVER="${1:-$(uname -r)}"
KSRC="${2:-/lib/modules/${KVER}/build}"
BUILD_DIR="$(pwd)"

if [ ! -d "${BUILD_DIR}/patches/6.12" ]; then
	echo "ERROR: scripts/dkms-pre-build.sh must be run from the package root (missing patches/6.12)" >&2
	exit 1
fi

# Parse X.Y.Z from kernel release string (e.g. "6.12.118+deb13-amd64" or "7.3.0-rc2")
KBASE="${KVER%%[-+]*}"
MAJ="$(printf '%s' "$KBASE" | cut -d. -f1)"
MIN="$(printf '%s' "$KBASE" | cut -d. -f2)"
SUB="$(printf '%s' "$KBASE" | cut -d. -f3)"
SUB="${SUB:-0}"

CACHE_DIR="${NOUVEAU_GP104_CACHE:-/var/cache/nouveau-gp104}"
CACHED_TAR="${CACHE_DIR}/nouveau-${MAJ}.${MIN}.${SUB}.tar.gz"
CACHED_MIN_TAR="${CACHE_DIR}/nouveau-${MAJ}.${MIN}.tar.gz"

log() {
	printf '[nouveau-gp104] %s\n' "$*"
}

extract_nouveau_from_tar() {
	local tarball="$1"
	log "Extracting drivers/gpu/drm/nouveau from ${tarball}..."
	tar -xf "$tarball" -C "$BUILD_DIR" --strip-components=5 --wildcards '*/drivers/gpu/drm/nouveau/*'
}

stage_nouveau_source() {
	# Clean any previous staged source files while preserving our package files
	rm -rf "${BUILD_DIR}/dispnv04" "${BUILD_DIR}/dispnv50" "${BUILD_DIR}/include" \
	       "${BUILD_DIR}/nvif" "${BUILD_DIR}/nvkm" "${BUILD_DIR}/Kbuild" \
	       "${BUILD_DIR}"/nouveau_*.c "${BUILD_DIR}"/nouveau_*.h \
	       "${BUILD_DIR}"/nv*_fence.c "${BUILD_DIR}"/gv100_fence.c

	# 1. Explicit override directory (NOUVEAU_SRC_DIR or bundled ./upstream-nouveau)
	if [ -n "${NOUVEAU_SRC_DIR:-}" ] && [ -f "${NOUVEAU_SRC_DIR}/nouveau_drm.c" ]; then
		log "Copying nouveau source from NOUVEAU_SRC_DIR=${NOUVEAU_SRC_DIR}"
		cp -a "${NOUVEAU_SRC_DIR}/." "$BUILD_DIR/"
		return 0
	fi
	if [ -f "${BUILD_DIR}/upstream-nouveau/nouveau_drm.c" ]; then
		log "Copying bundled upstream-nouveau/ source"
		cp -a "${BUILD_DIR}/upstream-nouveau/." "$BUILD_DIR/"
		return 0
	fi

	# 2. Full kernel source tree in /lib/modules/$KVER/source or /usr/src/linux-source-$MAJ.$MIN
	if [ -f "/lib/modules/${KVER}/source/drivers/gpu/drm/nouveau/nouveau_drm.c" ]; then
		log "Copying nouveau source from /lib/modules/${KVER}/source"
		cp -a "/lib/modules/${KVER}/source/drivers/gpu/drm/nouveau/." "$BUILD_DIR/"
		return 0
	fi
	if [ -f "/usr/src/linux-source-${MAJ}.${MIN}/drivers/gpu/drm/nouveau/nouveau_drm.c" ]; then
		log "Copying nouveau source from /usr/src/linux-source-${MAJ}.${MIN}"
		cp -a "/usr/src/linux-source-${MAJ}.${MIN}/drivers/gpu/drm/nouveau/." "$BUILD_DIR/"
		return 0
	fi

	# 3. Distro linux-source tarball in /usr/src (e.g. Debian/Ubuntu linux-source-6.12.tar.xz)
	for ext in tar.xz tar.bz2 tar.gz; do
		for cand in "/usr/src/linux-source-${MAJ}.${MIN}.${ext}" \
		            "/usr/src/linux-source-${MAJ}.${MIN}/${MAJ}.${MIN}.${ext}"; do
			if [ -f "$cand" ]; then
				extract_nouveau_from_tar "$cand"
				return 0
			fi
		done
	done

	# 4. Cached extracted nouveau tarball
	for ctar in "$CACHED_TAR" "$CACHED_MIN_TAR"; do
		if [ -f "$ctar" ]; then
			log "Using cached nouveau source ${ctar}"
			tar -xzf "$ctar" -C "$BUILD_DIR"
			return 0
		fi
	done

	# 5. Stream matching drivers/gpu/drm/nouveau subtree from cdn.kernel.org
	if ! command -v curl >/dev/null 2>&1 || ! command -v xz >/dev/null 2>&1; then
		echo "ERROR: No local kernel source found and curl/xz unavailable for download." >&2
		echo "Install your distro's linux-source-${MAJ}.${MIN} package or pass NOUVEAU_SRC_DIR=/path/to/drivers/gpu/drm/nouveau." >&2
		exit 1
	fi

	local urls=()
	if [ "$SUB" != "0" ]; then
		urls+=("https://cdn.kernel.org/pub/linux/kernel/v${MAJ}.x/linux-${MAJ}.${MIN}.${SUB}.tar.xz")
	fi
	urls+=("https://cdn.kernel.org/pub/linux/kernel/v${MAJ}.x/linux-${MAJ}.${MIN}.tar.xz")

	local fetched=0
	for url in "${urls[@]}"; do
		log "Fetching drivers/gpu/drm/nouveau from ${url}..."
		if curl -fsSL "$url" | xz -dc | tar -xf - -C "$BUILD_DIR" --strip-components=5 --wildcards '*/drivers/gpu/drm/nouveau/*' 2>/dev/null; then
			fetched=1
			break
		fi
	done

	if [ "$fetched" -ne 1 ] || [ ! -f "${BUILD_DIR}/nouveau_drm.c" ]; then
		echo "ERROR: Could not download matching Linux ${MAJ}.${MIN} source from kernel.org." >&2
		echo "Install linux-source-${MAJ}.${MIN} or set NOUVEAU_SRC_DIR=/path/to/drivers/gpu/drm/nouveau." >&2
		exit 1
	fi

	# Cache extracted nouveau subtree if cache dir is writable
	if mkdir -p "$CACHE_DIR" 2>/dev/null && [ -w "$CACHE_DIR" ]; then
		tar -czf "$CACHED_TAR" -C "$BUILD_DIR" \
			Kbuild dispnv04 dispnv50 include nvif nvkm \
			$(cd "$BUILD_DIR" && ls nouveau_*.c nouveau_*.h nv*_fence.c gv100_fence.c 2>/dev/null) \
			2>/dev/null || true
	fi
}

can_apply_series() {
	local dir="$1"
	local tmp
	tmp="$(mktemp -d)"
	cp -a "$BUILD_DIR/." "$tmp/"
	for p in "$dir"/*.patch; do
		if ! patch -d "$tmp" -p5 --batch --silent --forward < "$p" >/dev/null 2>&1; then
			rm -rf "$tmp"
			return 1
		fi
	done
	rm -rf "$tmp"
	return 0
}

find_gpu_scheduler_hdr() {
	local cands=(
		"${KSRC}/include/drm/gpu_scheduler.h"
		"${KSRC}/source/include/drm/gpu_scheduler.h"
		"$(dirname "$KSRC")/$(basename "$KSRC" | sed 's/-[^-]*$/-common/')/include/drm/gpu_scheduler.h"
		"/lib/modules/${KVER}/source/include/drm/gpu_scheduler.h"
	)
	for h in "${cands[@]}"; do
		if [ -f "$h" ]; then
			printf '%s\n' "$h"
			return 0
		fi
	done
	return 1
}

stage_nouveau_source

if [ ! -f "${BUILD_DIR}/nouveau_drm.c" ]; then
	echo "ERROR: Failed to stage drivers/gpu/drm/nouveau into ${BUILD_DIR}" >&2
	exit 1
fi

if [ -d "${BUILD_DIR}/patches/7.x" ] && { [ "$MAJ" -ge 7 ] || { [ "$MAJ" -eq 6 ] && [ "$MIN" -ge 15 ]; }; }; then
	PRIMARY_SERIES="${BUILD_DIR}/patches/7.x"
	FALLBACK_SERIES="${BUILD_DIR}/patches/6.12"
else
	PRIMARY_SERIES="${BUILD_DIR}/patches/6.12"
	FALLBACK_SERIES=""
fi

SELECTED_SERIES=""
if can_apply_series "$PRIMARY_SERIES"; then
	SELECTED_SERIES="$PRIMARY_SERIES"
elif [ -n "$FALLBACK_SERIES" ] && [ -d "$FALLBACK_SERIES" ] && can_apply_series "$FALLBACK_SERIES"; then
	SELECTED_SERIES="$FALLBACK_SERIES"
else
	echo "ERROR: Patch series did not apply cleanly to Linux ${KVER} nouveau source." >&2
	exit 1
fi

log "Applying patch series $(basename "$SELECTED_SERIES") for kernel ${KVER}..."
for p in "$SELECTED_SERIES"/*.patch; do
	log "  -> $(basename "$p")"
	patch -d "$BUILD_DIR" -p5 --no-backup-if-mismatch --batch --silent --forward < "$p"
done

# Auto-detect distro backports of struct drm_sched_init_args (e.g. when building
# vanilla 6.12 sources against Debian 6.12.118+ headers; skipped on Debian linux-source-6.12)
if [ -f "${BUILD_DIR}/patches/compat/debian-drm-sched-init-args.patch" ] && \
   SCHED_HDR="$(find_gpu_scheduler_hdr)"; then
	if grep -q 'struct drm_sched_init_args' "$SCHED_HDR" && \
	   ! grep -q 'drm_sched_init_args' "${BUILD_DIR}/nouveau_sched.c"; then
		log "Detected backported struct drm_sched_init_args in ${SCHED_HDR}; applying compat patch"
		patch -d "$BUILD_DIR" -p5 --no-backup-if-mismatch --batch --silent --forward \
			< "${BUILD_DIR}/patches/compat/debian-drm-sched-init-args.patch"
	fi
fi

log "Source ready in ${BUILD_DIR}"
