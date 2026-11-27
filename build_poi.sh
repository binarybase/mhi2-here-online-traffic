#!/bin/bash
# build_poi.sh — builds the patched online-POI-search bundle (service.dsi.poi).
#
# Audi's serviceList host (ER-mib2high-mbbservices.audi-connect.de) is gone, so
# the MMI's online search fails with ERRORCODE_CONNECTIVITY_ERROR before any
# request is sent. PatchPoiSearch rewires PoiDownloadImpl (text/categories) and
# PoiVoiceDownloadImpl (voice) to our on-device backend (traffic_backend's /poi/
# route: HERE Search, voice via Google Speech-to-Text) whenever the flag file
# exists. Flag absent => stock behaviour.
#
# Usage:
#   ./build_poi.sh                 # builds build_poi/<bundle>.jar + verifies it
#   DEPLOY=1 ./build_poi.sh        # also backs up .orig on the car, deploys,
#                                  # creates the flag file, then REBOOT
#   BACKEND_URL=http://127.0.0.1:8099/poi/ ./build_poi.sh
#
# Runtime toggle (no reboot needed once the patched jar is loaded):
#   ssh mhi2w 'touch /mnt/persist/poi_backend_here'   # -> our HERE backend
#   ssh mhi2w 'rm -f  /mnt/persist/poi_backend_here'  # -> stock Audi path
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

BUNDLE_NAME="service.dsi.poi_1.0.0.20181126-1131.jar"
FW="${SCRIPT_DIR}/firmware"
ORIG_BUNDLE="${ORIG_BUNDLE:-${FW}/${BUNDLE_NAME}}"
DEVICE_BUNDLE="/mnt/app/eso/bundles/${BUNDLE_NAME}"
SSH_HOST="${SSH_HOST:-mhi2w}"
BACKEND_URL="${BACKEND_URL:-http://10.173.189.1:8099/poi/}"
FLAG_FILE="${FLAG_FILE:-/mnt/persist/poi_backend_here}"
# Bundles that define the patched call site's types (copy them off the car
# from /mnt/app/eso/bundles/ into ./firmware/).
DEPS="${DEPS:-${FW}/service.core.registration_1.0.0.20181126-1131.jar:${FW}/service.http_1.0.0.20181126-1131.jar:${FW}/service.lib.util_2.7.4.20181126-1130.jar}"

JH="${JH:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}"
JAVAC="${JH}/bin/javac"
JAVA="${JH}/bin/java"
[ -x "$JAVAC" ] || { echo "ERROR: javac not found at $JAVAC"; exit 1; }

JAVASSIST="${JAVASSIST:-/tmp/patchlib/javassist.jar}"
if [ ! -f "$JAVASSIST" ]; then
    echo "Fetching javassist..."
    mkdir -p "$(dirname "$JAVASSIST")"
    curl -sSL -o "$JAVASSIST" \
      https://repo1.maven.org/maven2/org/javassist/javassist/3.29.2-GA/javassist-3.29.2-GA.jar
fi

[ -f "$ORIG_BUNDLE" ] || { echo "ERROR: original bundle not found: $ORIG_BUNDLE"; exit 1; }
for d in ${DEPS//:/ }; do
    [ -f "$d" ] || { echo "ERROR: dependency bundle not found: $d"; exit 1; }
done

BUILD_DIR="${SCRIPT_DIR}/build_poi"
OUT_JAR="${BUILD_DIR}/${BUNDLE_NAME}"
rm -rf "$BUILD_DIR"; mkdir -p "$BUILD_DIR"

echo "Compiling patcher..."
"$JAVAC" -cp "$JAVASSIST" -d "$BUILD_DIR" "${SCRIPT_DIR}/PatchPoiSearch.java"

echo "Patching bundle (backend -> ${BACKEND_URL}; toggle-flag -> ${FLAG_FILE})..."
"$JAVA" -cp "${JAVASSIST}:${BUILD_DIR}" PatchPoiSearch "$ORIG_BUNDLE" "$OUT_JAR" "$DEPS" "$BACKEND_URL" "$FLAG_FILE"

# ── Pre-flight: structural verification of the patched class ──────────────────
echo ""
echo "Verifying patched classes (structural)..."
VERIFY_DIR="${BUILD_DIR}/verify"
mkdir -p "$VERIFY_DIR"
for CLASS_ENTRY in de/eso/mib/online/poi/listener/PoiDownloadImpl.class \
                   de/eso/mib/online/poi/listener/PoiVoiceDownloadImpl.class; do
    (cd "$VERIFY_DIR" && "${JH}/bin/jar" xf "$OUT_JAR" "$CLASS_ENTRY")
    CLASS_FILE="${VERIFY_DIR}/${CLASS_ENTRY}"
    if ! "${JH}/bin/javap" -v -p "$CLASS_FILE" >/dev/null 2>&1; then
        echo "ERROR: $CLASS_ENTRY failed structural verification — aborting (jar NOT usable)."
        exit 1
    fi
    VER=$("${JH}/bin/javap" -v -p "$CLASS_FILE" 2>/dev/null | awk '/major version/{print $3}')
    if [ "$VER" != "46" ]; then
        echo "ERROR: $CLASS_ENTRY class version changed to $VER (expected 46) — aborting."
        exit 1
    fi
    echo "  OK: $(basename "$CLASS_ENTRY" .class) structural parse passed, class version = $VER."
done
# Same entries in the same order as stock (MANIFEST stays up front for OSGi).
if ! diff -q <("${JH}/bin/jar" tf "$ORIG_BUNDLE") <("${JH}/bin/jar" tf "$OUT_JAR") >/dev/null; then
    echo "ERROR: jar entry list/order differs from the original — aborting."
    exit 1
fi
echo "  OK: jar entry order unchanged."
echo ""

# ── Deploy ────────────────────────────────────────────────────────────────────
if [ "${DEPLOY:-0}" = "1" ]; then
    echo "Backing up original on device (once), deploying, enabling flag..."
    ssh "$SSH_HOST" "mount -uw /mnt/app; \
        [ -f ${DEVICE_BUNDLE}.orig ] || cp ${DEVICE_BUNDLE} ${DEVICE_BUNDLE}.orig; \
        ls -la ${DEVICE_BUNDLE}.orig"
    scp -O "$OUT_JAR" "${SSH_HOST}:${DEVICE_BUNDLE}"
    ssh "$SSH_HOST" "touch ${FLAG_FILE}; ls -la ${FLAG_FILE}"
    echo ""
    echo "Deployed. The backend must have the /poi/ route (cd backend && ./build.sh all-docker)."
    echo "Reboot the unit to load the bundle:"
    echo "  ssh $SSH_HOST 'reboot'    # or power-cycle"
    echo ""
    echo "Rollback:"
    echo "  ssh $SSH_HOST 'mount -uw /mnt/app; cp ${DEVICE_BUNDLE}.orig ${DEVICE_BUNDLE}; rm -f ${FLAG_FILE}'"
else
    echo "Deploy with:  DEPLOY=1 ./build_poi.sh"
    echo "(backs up ${DEVICE_BUNDLE}.orig, copies patched jar, touches ${FLAG_FILE}, then reboot)"
fi
