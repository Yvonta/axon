#!/usr/bin/env bash
set -euo pipefail

PKG_NAME="yvonta-axon"
VERSION="1.0.0"
ARCH="$(dpkg --print-architecture)"
CMAKE_TARGET="axon"
BIN_NAME="axon"

SRC_DIR="$(pwd)"
CONFIG_SRC="${SRC_DIR}/config/axon.conf"
WORK_DIR="$(mktemp -d /tmp/deb-axon.XXXXXX)"
BUILD_DIR="${WORK_DIR}/build"
PKG_ROOT="${WORK_DIR}/${PKG_NAME}_${VERSION}_${ARCH}"

cleanup() {
    rm -rf "${WORK_DIR}"
}
trap cleanup EXIT

if [ ! -f "${CONFIG_SRC}" ]; then
    echo "Error: config file not found at ${CONFIG_SRC}" >&2
    exit 1
fi

echo "==> Preparing temporary build tree (stripping AddressSanitizer for service build)..."
mkdir -p "${BUILD_DIR}"
cp -a "${SRC_DIR}/." "${BUILD_DIR}/"
sed -i '/-fsanitize=address/d' "${BUILD_DIR}/CMakeLists.txt"

echo "==> Building ${CMAKE_TARGET}..."
cmake -S "${BUILD_DIR}" -B "${BUILD_DIR}/out" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}/out" -j"$(nproc)"

echo "==> Staging package filesystem..."
mkdir -p \
    "${PKG_ROOT}/DEBIAN" \
    "${PKG_ROOT}/usr/local/bin" \
    "${PKG_ROOT}/etc/yvonta" \
    "${PKG_ROOT}/lib/systemd/system"

install -m 0755 "${BUILD_DIR}/out/${CMAKE_TARGET}" "${PKG_ROOT}/usr/local/bin/${BIN_NAME}"

# Copy .env-style configuration file from ./config/axon.conf
install -m 0640 "${CONFIG_SRC}" "${PKG_ROOT}/etc/yvonta/axon.conf"

# systemd unit file loading /etc/yvonta/axon.conf into the process environment
cat <<'EOF' > "${PKG_ROOT}/lib/systemd/system/axon.service"
[Unit]
Description=Yvonta Axon Persona Service
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
EnvironmentFile=-/etc/yvonta/axon.conf
ExecStart=/usr/local/bin/axon
Restart=on-failure
RestartSec=3

# Hardening / runtime defaults (adjust if root or specific device access is required)
DynamicUser=yes
NoNewPrivileges=true

[Install]
WantedBy=multi-user.target
EOF
chmod 0644 "${PKG_ROOT}/lib/systemd/system/axon.service"

# Control metadata
cat <<EOF > "${PKG_ROOT}/DEBIAN/control"
Package: ${PKG_NAME}
Version: ${VERSION}
Section: net
Priority: optional
Architecture: ${ARCH}
Depends: libc6, libwebsockets-dev | libwebsockets17 | libwebsockets19, libcurl4 | libcurl3-gnutls, libcjson1
Maintainer: Yvonta <info@yvonta.com>
Description: Yvonta Axon real-time persona service
 Installs the axon binary, /etc/yvonta/axon.conf environment config,
 and systemd service unit.
EOF

# Preserve existing /etc/yvonta/axon.conf across upgrades
cat <<'EOF' > "${PKG_ROOT}/DEBIAN/conffiles"
/etc/yvonta/axon.conf
EOF

# Post-install: reload systemd, enable and start service
cat <<'EOF' > "${PKG_ROOT}/DEBIAN/postinst"
#!/usr/bin/env bash
set -e

if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    systemctl daemon-reload
    systemctl enable axon.service
    systemctl restart axon.service || true
fi
EOF
chmod 0755 "${PKG_ROOT}/DEBIAN/postinst"

# Pre-remove: stop and disable service cleanly before removal
cat <<'EOF' > "${PKG_ROOT}/DEBIAN/prerm"
#!/usr/bin/env bash
set -e

if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    systemctl stop axon.service || true
    systemctl disable axon.service || true
fi
EOF
chmod 0755 "${PKG_ROOT}/DEBIAN/prerm"

# Post-remove: reload systemd after unit removal
cat <<'EOF' > "${PKG_ROOT}/DEBIAN/postrm"
#!/usr/bin/env bash
set -e

if [ "$1" = "remove" ] || [ "$1" = "purge" ]; then
    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        systemctl daemon-reload || true
    fi
fi
EOF
chmod 0755 "${PKG_ROOT}/DEBIAN/postrm"

echo "==> Building .deb package..."
dpkg-deb --build --root-owner-group "${PKG_ROOT}" "${SRC_DIR}/${PKG_NAME}_${VERSION}_${ARCH}.deb"
echo "Done: ${SRC_DIR}/${PKG_NAME}_${VERSION}_${ARCH}.deb"
