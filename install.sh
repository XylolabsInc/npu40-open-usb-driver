#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

set -euo pipefail

PKG_NAME="npu40-usb-open"
PKG_VER="1.0.0"
MOD_NAME="npu40_usb_open"
SRC_DIR="/usr/src/${PKG_NAME}-${PKG_VER}"
UDEV_DST="/etc/udev/rules.d/99-npu40-usb-open.rules"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$(id -u)" -ne 0 ]; then
	echo "error: this script must be run as root" >&2
	exit 1
fi

if ! command -v dkms >/dev/null 2>&1; then
	echo "error: dkms is not installed" >&2
	exit 1
fi

uninstall_driver() {
	if lsmod | awk '{print $1}' | grep -qx "${MOD_NAME}"; then
		modprobe -r "${MOD_NAME}" || true
	fi
	if dkms status "${PKG_NAME}/${PKG_VER}" | grep -q "${PKG_NAME}"; then
		dkms remove "${PKG_NAME}/${PKG_VER}" --all
	fi
	rm -rf "${SRC_DIR}"
	rm -f "${UDEV_DST}"
	if command -v udevadm >/dev/null 2>&1; then
		udevadm control --reload-rules || true
	fi
}

if [ "${1:-}" = "--uninstall" ]; then
	uninstall_driver
	echo "Uninstalled ${PKG_NAME}/${PKG_VER}."
	exit 0
fi

# Replace any existing registration for this package version.
if dkms status "${PKG_NAME}/${PKG_VER}" | grep -q "${PKG_NAME}"; then
	dkms remove "${PKG_NAME}/${PKG_VER}" --all
fi

rm -rf "${SRC_DIR}"
install -d "${SRC_DIR}/uapi"
install -m 0644 "${SCRIPT_DIR}/Makefile" "${SRC_DIR}/"
install -m 0644 "${SCRIPT_DIR}/dkms.conf" "${SRC_DIR}/"
install -m 0644 "${SCRIPT_DIR}/99-npu40-usb-open.rules" "${SRC_DIR}/"
install -m 0644 "${SCRIPT_DIR}"/npu40_*.c "${SRC_DIR}/"
install -m 0644 "${SCRIPT_DIR}"/npu40_*.h "${SRC_DIR}/"
install -m 0644 "${SCRIPT_DIR}/uapi/npu40_usb_open.h" "${SRC_DIR}/uapi/"

dkms add -m "${PKG_NAME}" -v "${PKG_VER}"
dkms build -m "${PKG_NAME}" -v "${PKG_VER}"
dkms install -m "${PKG_NAME}" -v "${PKG_VER}"

install -d "$(dirname "${UDEV_DST}")"
install -m 0644 "${SCRIPT_DIR}/99-npu40-usb-open.rules" "${UDEV_DST}"
if command -v udevadm >/dev/null 2>&1; then
	udevadm control --reload-rules || true
	udevadm trigger --subsystem-match=npu40_usb_open || true
fi

modprobe "${MOD_NAME}"
echo "Installed and loaded ${MOD_NAME} (${PKG_NAME}/${PKG_VER})."
