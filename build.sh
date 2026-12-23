#!/bin/bash
set -e

ARCH="${1:-armv7hf}"
VERSION="12.10.0"   # oldest SDK that emits manifest schema 2.x (required for signing); install floor = this AXIS OS
UBUNTU_VERSION="24.04"

case "$ARCH" in
  # Content digests of axisecp/acap-native-sdk:${VERSION}-${ARCH}-ubuntu24.04
  # (resolved 2026-12).  Update together with VERSION.
  aarch64) SDK_DIGEST="sha256:908c63475de6274e8bb8889d11fe8068c16f6c18a73f3d17084acc5d1ec178a3" ;;
  armv7hf) SDK_DIGEST="sha256:c3cd0100b131b600d6f851602db6a5982f75688a21db28715ccf31d019a21075" ;;
  *) echo "Usage: $0 [armv7hf|aarch64]"; exit 1 ;;
esac

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# The manifest version, the C APP_VERSION, and the UI badge must agree.
APP_VER="$(grep -o '"version": *"[0-9.]*"' "${SCRIPT_DIR}/app/manifest.json" | grep -o '[0-9][0-9.]*')"
grep -q "APP_VERSION \"${APP_VER}\"" "${SCRIPT_DIR}/app/version.h" || {
  echo "ERROR: app/version.h APP_VERSION does not match manifest version ${APP_VER}" >&2; exit 1; }
grep -q "v${APP_VER}<" "${SCRIPT_DIR}/app/html/index.html" || {
  echo "ERROR: app/html/index.html version badge does not match ${APP_VER}" >&2; exit 1; }

# Signing identity.  The signing service requires the manifest's vendor and
# vendorId to match the signing account (vendor = its e-mail address), so they
# come from the git-ignored .env.signing instead of the committed manifest.
SIGN_VENDOR=""; SIGN_VENDOR_ID=""
if [[ -f "${SCRIPT_DIR}/.env.signing" ]]; then
  . "${SCRIPT_DIR}/.env.signing"
  [[ "$SIGN_VENDOR" =~ ^[A-Za-z0-9.@_+\ -]+$ && "$SIGN_VENDOR_ID" =~ ^[A-Fa-f0-9]{10}$ ]] || {
    echo "ERROR: .env.signing needs SIGN_VENDOR and a 10-hex-digit SIGN_VENDOR_ID" >&2; exit 1; }
else
  echo "NOTE: no .env.signing, so vendorId stays a placeholder and the signing" >&2
  echo "      service will reject this package.  Fine for lab builds." >&2
fi

# Download + integrity-check CivetWeb.  A git tag is mutable, so pin the
# content by sha256 (v1.16, verified 2026-10): tampering or a moved tag
# fails the build instead of compiling unknown code into the HTTP server.
CIVETWEB_VERSION="1.16"
BASE_URL="https://raw.githubusercontent.com/civetweb/civetweb/v${CIVETWEB_VERSION}"

# file  path-under-repo  remote-subpath  sha256
CIVETWEB_FILES=(
  "civetweb.c|src/civetweb.c|e572a29680c063b6202377131cee65f238fc801692a57ec7797fdad381fde786"
  "civetweb.h|include/civetweb.h|e3a12c0a659b3bc6f75aa67799232ca343572dcb3add8b2475666633fa4afad3"
  "md5.inl|src/md5.inl|0b9c95a45d00c4aa74c2ef0de24baad7f9961a95c3d5835a262a31173d0c3916"
  "sort.inl|src/sort.inl|2a371807ed7e4b6cf078251dd36df4ea3385becafdc4dd0c50d39f5258e59f6e"
  "match.inl|src/match.inl|1f575b361135b13c377fa84b6d5f9b6faf8b6c6416dfec476509d09a7eb743e3"
  "response.inl|src/response.inl|e6455d9739845593e18c3ae756b6791cb051f57fafd40806b65ba56e2ff7b20b"
  "sha1.inl|src/sha1.inl|8955644bf6aa8ffdae8a3ab61d09eac1d8bfe0abd160edf83fbe8e1a357151e8"
  "timer.inl|src/timer.inl|dfb39732ea7a105eaa385154a3a1ac4f5a71ae9c29401a5c9a388c3d9d06f012"
  "handle_form.inl|src/handle_form.inl|bddad9e1e9d0ec227cf3ad3ca6bd44ffacf44bd756f631527d2b5798c4e36fbf"
)

for entry in "${CIVETWEB_FILES[@]}"; do
  IFS='|' read -r name sub want <<< "$entry"
  dst="${SCRIPT_DIR}/app/${name}"
  if [[ ! -f "$dst" ]]; then
    echo "Downloading CivetWeb ${name}..."
    curl -fsSL "${BASE_URL}/${sub}" -o "$dst"
  fi
  got="$(sha256sum "$dst" | cut -d' ' -f1)"
  if [[ "$got" != "$want" ]]; then
    echo "ERROR: CivetWeb ${name} sha256 mismatch:" >&2
    echo "  expected $want" >&2
    echo "  got      $got" >&2
    echo "Refusing to build with unverified vendored sources. Delete app/${name} to re-download." >&2
    exit 1
  fi
done
echo "CivetWeb ${CIVETWEB_VERSION} verified."

IMAGE_TAG="aoa-entryverify:${ARCH}"
EAP_NAME="AOA_Entry_Verify_${APP_VER//./_}_${ARCH}.eap"

echo "Building for ${ARCH}..."
# --no-cache: BuildKit on WSL2 can serve a stale COPY layer when source files
# change, silently shipping an old manifest.json. The whole rebuild is a few
# seconds; not worth the diagnostic cost of cache poisoning.
docker build \
  --no-cache \
  --build-arg ARCH="${ARCH}" \
  --build-arg VERSION="${VERSION}" \
  --build-arg SDK_DIGEST="${SDK_DIGEST}" \
  --build-arg SIGN_VENDOR="${SIGN_VENDOR}" \
  --build-arg SIGN_VENDOR_ID="${SIGN_VENDOR_ID}" \
  --build-arg UBUNTU_VERSION="${UBUNTU_VERSION}" \
  -t "${IMAGE_TAG}" \
  "${SCRIPT_DIR}"

echo "Extracting .eap file..."
CID=$(docker create "${IMAGE_TAG}")
docker cp "${CID}:/opt/app/${EAP_NAME}" "${SCRIPT_DIR}/app/"
docker rm "${CID}"

EAP_PATH="${SCRIPT_DIR}/app/${EAP_NAME}"
echo ""
echo "Build complete: ${EAP_PATH}"
echo "Size: $(du -h "${EAP_PATH}" | cut -f1)"
echo ""
echo "To install (set CAMERA_IP / CAMERA_USER / CAMERA_PASS from .env.devices):"
echo "  curl -k --anyauth -u \"\$CAMERA_USER:\$CAMERA_PASS\" \\"
echo "    -F \"packfil=@${EAP_PATH}\" \\"
echo "    \"https://\$CAMERA_IP/axis-cgi/applications/upload.cgi\""
echo ""
echo "This build is UNSIGNED.  Sign it via the ACAP Signing Service"
echo "(https://www.axis.com/support/acap-signing) and install the signed file."
echo "Only for lab testing of an unsigned build: temporarily set AllowUnsigned=true"
echo "(applications/config.cgi), and set it back to false afterwards."
