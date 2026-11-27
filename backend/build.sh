#!/usr/bin/env bash
#
# build.sh — cross-compile + deploy the native on-device traffic backend.
#
# Mirrors the mmi-webradio flow:
#   - compile  : upload traffic_backend.cpp to the QNX SDP 6.5 QEMU VM
#                (localhost:2222), build with ntoarmv7-g++, download ARM ELF.
#   - deploy   : scp the binary to the car (mhi2w) /mnt/app/armle/bin/.
#   - autostart-install / autostart-remove : lsd.sh boot hook (starts ~10s
#                after HMI boot, restarts on exit). Idempotent + backed up.
#   - start / stop / restart / log / status : run-time control on the car.
#
# Requires: QNX QEMU VM running (make qemu in mmi-webradio), sshpass, ssh alias
# `mhi2w` -> car (10.173.189.1 over uap0).
#
# Usage: ./build.sh <compile|deploy|all|autostart-install|autostart-remove|
#                    start|stop|restart|log|status>
set -euo pipefail

# ── config ────────────────────────────────────────────────────────────────────
SRC="traffic_backend.cpp"
BIN_NAME="traffic_backend"
BUILD_DIR="build"

# All translation units that make up the backend (compiled on the QNX VM).
SRCS=(traffic_backend.cpp here_fetch.cpp https_client.cpp http_util.cpp log.cpp tls_mbedtls.cpp google_auth.cpp google_places.cpp poi_service.cpp mbb_relay.cpp mbb_local.cpp web_util.cpp rhmi_news.cpp rhmi_weather.cpp here_source.c tpeg_encode.c traffic_focus.c poi_search.c json_util.c util.c)
HDRS=(here_source.h here_fetch.h https_client.h http_util.h log.h tls_stream.h tpeg_encode.h traffic_focus.h poi_search.h json_util.h util.h google_auth.h google_places.h poi_service.h mbb_relay.h mbb_local.h mutex_lock.h web_util.h rhmi_news.h rhmi_weather.h jsmn.h)
# Everything but main(): linked into the host tests that need the full stack.
LIB_SRCS=()
for s in "${SRCS[@]}"; do [ "$s" = traffic_backend.cpp ] || LIB_SRCS+=("$s"); done

# mbedTLS on the QNX VM (built once for mmi-webradio). Reused verbatim.
MBED_INC="${MBED_INC:-/tmp/mbedtls/include}"
MBED_LIB="${MBED_LIB:-/tmp/libmbedcrypto.a}"

MHI2="${MHI2:-mhi2w}"
MHI2_BIN="/mnt/app/armle/bin/${BIN_NAME}"
MHI2_LIB="/mnt/app/armle/lib"
BIND_IP="${BIND_IP:-0.0.0.0}"
PORT="${PORT:-8099}"

LSD_SH="/mnt/app/eso/hmi/lsd/lsd.sh"
LSD_MARK="traffic-backend-autostart"

# QNX ARMv7 cross-toolchain Docker image (GCC 8.5.0, C++17) — preferred over the
# QEMU VM below. mbedTLS is vendored under thirdparty/ (same toolchain/flags).
QNX_IMAGE="${QNX_IMAGE:-qnx65-armv7-toolchain:8.5}"

# QNX SDP QEMU VM (same params as mmi-webradio Makefile)
QNX_SSH=(sshpass -p "root" ssh -o StrictHostKeyChecking=no \
    -o HostKeyAlgorithms=+ssh-rsa \
    -o PubkeyAcceptedAlgorithms=+ssh-rsa \
    -o KexAlgorithms=+diffie-hellman-group1-sha1 \
    -p 2222 root@localhost)
QNX_SCP=(sshpass -p "root" scp -O -o StrictHostKeyChecking=no \
    -o HostKeyAlgorithms=+ssh-rsa \
    -o PubkeyAcceptedAlgorithms=+ssh-rsa \
    -o KexAlgorithms=+diffie-hellman-group1-sha1 \
    -P 2222)

here="$(cd "$(dirname "$0")" && pwd)"
cd "$here"

compile() {
    echo "== packaging sources =="
    tar --disable-copyfile --format=ustar -czf /tmp/tb_src.tar.gz \
        "${SRCS[@]}" "${HDRS[@]}"

    echo "== uploading sources to QNX VM =="
    "${QNX_SCP[@]}" /tmp/tb_src.tar.gz root@localhost:/tmp/tb_src.tar.gz

    echo "== compiling with ntoarmv7-g++ (reusing mbedTLS ${MBED_LIB}) =="
    "${QNX_SSH[@]}" "
        export QNX_HOST=/usr/qnx650/host/qnx6/x86;
        export QNX_TARGET=/usr/qnx650/target/qnx6;
        export PATH=\$QNX_HOST/usr/bin:\$PATH;
        rm -rf /tmp/tb_build && mkdir -p /tmp/tb_build;
        cd /tmp/tb_build && tar xzf /tmp/tb_src.tar.gz;
        if [ ! -f ${MBED_LIB} ]; then echo 'ERROR: ${MBED_LIB} missing — build mbedTLS (see mmi-webradio) first'; exit 3; fi;
        ntoarmv7-g++ -O2 -std=gnu++0x -D__QNX__ -march=armv7-a \
            -I. -I${MBED_INC} \
            ${SRCS[*]} \
            ${MBED_LIB} \
            -lsocket -lz -lm \
            -o /tmp/tb_build/${BIN_NAME} 2>&1; echo EXIT:\$?"

    echo "== downloading binary =="
    mkdir -p "${BUILD_DIR}"
    "${QNX_SSH[@]}" "cat /tmp/tb_build/${BIN_NAME}" > "${BUILD_DIR}/${BIN_NAME}"
    chmod +x "${BUILD_DIR}/${BIN_NAME}"
    ls -lh "${BUILD_DIR}/${BIN_NAME}"
    file "${BUILD_DIR}/${BIN_NAME}" 2>/dev/null || true
}

# Cross-compile with the GCC 8.5 QNX Docker toolchain (no QEMU VM). Mounts this
# backend/ dir at /src and runs build_qnx_docker.sh inside the container.
compile_docker() {
    echo "== cross-compiling ${BIN_NAME} with ${QNX_IMAGE} (GCC 8.5) =="
    command -v docker >/dev/null 2>&1 || { echo "ERROR: docker not found"; exit 3; }
    docker run --rm --platform=linux/amd64 -v "${here}":/src "${QNX_IMAGE}" \
        sh build_qnx_docker.sh "${1:-}"
    echo "-- result --"
    ls -lh "${BUILD_DIR}/${BIN_NAME}"
    file "${BUILD_DIR}/${BIN_NAME}" 2>/dev/null || true
}

deploy() {
    echo "== deploying ${BIN_NAME} to car (${MHI2}) =="
    ssh "${MHI2}" "mount -uw /mnt/app && mkdir -p $(dirname ${MHI2_BIN}) /mnt/app/armle/etc"
    stop || true
    scp -O "${BUILD_DIR}/${BIN_NAME}" "${MHI2}:${MHI2_BIN}"
    ssh "${MHI2}" "chmod 755 ${MHI2_BIN}"
    # Push the HERE apiKey (repo-root here.key, gitignored) to the device.
    if [ -f "${here}/../here.key" ]; then
        scp -O "${here}/../here.key" "${MHI2}:/mnt/app/armle/etc/here.key"
        ssh "${MHI2}" "chmod 600 /mnt/app/armle/etc/here.key && echo key_ok"
    else
        echo "WARN: ../here.key not found — backend will serve empty TPEG only"
    fi
    # Google credentials (POI search, voice search, place names): a
    # service-account JSON (google_auth_load accepts nothing else).
    # GOOGLE_STT_CRED=<file> overrides ../google_stt.json / ../google_stt.key.
    local stt_cred="${GOOGLE_STT_CRED:-}"
    [ -n "${stt_cred}" ] || for c in "${here}/../google_stt.json" "${here}/../google_stt.key"; do
        [ -f "$c" ] && { stt_cred="$c"; break; }
    done
    if [ -n "${stt_cred}" ] && [ -f "${stt_cred}" ]; then
        scp -O "${stt_cred}" "${MHI2}:/mnt/app/armle/etc/google_stt.key"
        ssh "${MHI2}" "chmod 600 /mnt/app/armle/etc/google_stt.key && echo stt_cred_ok"
    else
        echo "WARN: no Google STT credentials (GOOGLE_STT_CRED, ../google_stt.json or ../google_stt.key)"
        echo "      — POI voice search will report recognition failed"
    fi
    ssh "${MHI2}" "echo deploy_ok"
}

start() {
    echo "== starting ${BIN_NAME} on car =="
    ssh "${MHI2}" "LD_LIBRARY_PATH=${MHI2_LIB}:/usr/lib ${MHI2_BIN} -b ${BIND_IP} -p ${PORT} >/dev/null 2>&1 &" \
        && echo "started on ${BIND_IP}:${PORT}"
}

stop() {
    ssh "${MHI2}" "slay ${BIN_NAME} 2>/dev/null && echo stopped || echo 'not running'"
}

restart() { stop || true; sleep 1; start; }

logtail() { ssh "${MHI2}" "tail -60 /tmp/traffic_backend.log 2>/dev/null || echo 'no log'"; }

status() {
    echo "=== process ==="
    ssh "${MHI2}" "pidin -f n | grep ${BIN_NAME} || echo 'not running'"
    echo "=== last log ==="
    ssh "${MHI2}" "tail -15 /tmp/traffic_backend.log 2>/dev/null || echo 'no log'"
}

autostart_install() {
    echo "== installing lsd.sh autostart hook =="
    ssh "${MHI2}" "mount -uw /mnt/app; \
        if grep -q ${LSD_MARK} ${LSD_SH}; then echo 'already installed'; exit 0; fi; \
        cp ${LSD_SH} ${LSD_SH}.traffic.bak; \
        echo '' >> ${LSD_SH}; \
        echo '# ${LSD_MARK}' >> ${LSD_SH}; \
        echo '( sleep 10 && while true; do export LD_LIBRARY_PATH=${MHI2_LIB}:/usr/lib; ${MHI2_BIN} -b ${BIND_IP} -p ${PORT} >/dev/null 2>&1; sleep 5; done ) &' >> ${LSD_SH}; \
        echo 'lsd.sh updated - reboot to activate'"
}

autostart_remove() {
    echo "== removing lsd.sh autostart hook =="
    ssh "${MHI2}" "mount -uw /mnt/app; \
        if cp ${LSD_SH}.traffic.bak ${LSD_SH} 2>/dev/null; then echo 'restored from backup'; \
        else echo 'no backup found'; fi"
}

# Host-side unit test of the HERE JSON parser against captured samples.
here_test() {
    echo "== building + running HERE parser test (host) =="
    cc -O2 -Wall -o /tmp/here_test here_test.c here_source.c json_util.c util.c -lm
    /tmp/here_test samples/flow.json samples/incidents.json
}

# Host-side round-trip test of the HERE -> TPEG encoder. Emits a stream from
# real HERE OpenLR fixtures and validates it back through the Python parser.
enc_test() {
    echo "== building + running TPEG encoder test (host) =="
    cc -std=c99 -O2 -Wall -Wextra -I. tpeg_encode_test.c tpeg_encode.c traffic_focus.c util.c -lm -o /tmp/tpeg_enc_test
    /tmp/tpeg_enc_test /tmp/out.tpg
    echo "== validating with tpeg_parse.py =="
    python3 tools/tpeg_parse.py /tmp/out.tpg
}

# Host-side test of the heading/route focus (request parsing, ranking, polyline).
focus_test() {
    echo "== building + running heading/route focus test (host) =="
    cc -std=c99 -O2 -Wall -Wextra -I. focus_test.c traffic_focus.c tpeg_encode.c util.c -lm -o /tmp/focus_test
    /tmp/focus_test
}
# Host-side test of the online POI search: Google Places reply (built in) -> bundle XML,
# then (if the firmware jars are available) through the head unit's OWN parser
# (service.dsi.poi XmlManagerNanoParser) via tools/poi_oracle.
# LSD_JAR = a jar/dir with the org.dsi.ifc.online.* classes (extracted lsd.jxe).
poi_test() {
    echo "== building + running POI search test (host) =="
    cc -std=c99 -O2 -Wall -Wextra -I. poi_search_test.c poi_search.c json_util.c util.c -lm -o /tmp/poi_test
    /tmp/poi_test /tmp/poi_test.xml /tmp/poi_test_voice.xml

    local fw="../firmware" jh="${JH:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}"
    local poi_jar="${fw}/service.dsi.poi_1.0.0.20181126-1131.jar"
    local util_jar="${fw}/service.lib.util_2.7.4.20181126-1130.jar"
    local lsd="${LSD_JAR:-/tmp/lsd_all}"
    if [ ! -f "${poi_jar}" ] || [ ! -f "${util_jar}" ] || [ ! -e "${lsd}" ]; then
        echo "== SKIP oracle: need ${poi_jar}, ${util_jar} and LSD_JAR (${lsd}) =="
        return 0
    fi
    echo "== validating with the bundle's XmlManagerNanoParser =="
    local cp="${poi_jar}:${util_jar}:${lsd}" out=/tmp/poi_oracle
    rm -rf "${out}"; mkdir -p "${out}"
    "${jh}/bin/javac" -nowarn -d "${out}" -cp "${cp}" \
        tools/poi_oracle/stubs/de/eso/util/logging/Logger.java \
        tools/poi_oracle/stubs/arc/Plugin.java tools/poi_oracle/PoiXmlCheck.java
    "${jh}/bin/java" -cp "${out}:${cp}" PoiXmlCheck /tmp/poi_test.xml
    "${jh}/bin/java" -cp "${out}:${cp}" PoiXmlCheck /tmp/poi_test_voice.xml
}

# Host test of the Audi connect relay's URL rewriting + header filtering.
relay_test() {
    echo "== building + running MBB relay test (host) =="
    local mbed
    mbed=$(brew --prefix mbedtls@3 2>/dev/null || brew --prefix mbedtls 2>/dev/null)
    c++ -std=gnu++11 -O2 -Wall -I. -I"${mbed}/include" \
        mbb_relay_test.cpp "${LIB_SRCS[@]}" \
        -L"${mbed}/lib" -lmbedtls -lmbedx509 -lmbedcrypto -lz -o /tmp/mbb_relay_test
    DYLD_LIBRARY_PATH="${mbed}/lib" /tmp/mbb_relay_test samples/mbb_servicelist_2026.xml
}

# Point the head unit's Audi connect core at the relay (mbb_relay.h): a
# corepath override /mnt/ols/core_services/backend.json, generated from the
# core bundle's own META-INF/config/backend.json with only the Live profile's
# ServiceList/VehicleRegistration host changed. Takes effect after an MMI
# restart; relay-remove (and a restart) returns to the stock file.
CORE_JAR="${here}/../firmware/service.core.registration_1.0.0.20181126-1131.jar"
RELAY_FROM='https://$(REGION)-mib2high-mbbservices.audi-connect.de'
RELAY_TO="http://${RELAY_PUBLIC:-10.173.189.1}:8100"
relay_install() {
    echo "== installing Audi connect relay override (backend.json) =="
    [ -f "${CORE_JAR}" ] || { echo "ERROR: ${CORE_JAR} missing (copy it from the car)"; return 1; }
    mkdir -p "${BUILD_DIR}"
    # Contains Audi's built-in T0 credentials: build/ only, never committed.
    unzip -p "${CORE_JAR}" META-INF/config/backend.json > "${BUILD_DIR}/backend.json.stock"
    local n
    n=$(grep -c -F "${RELAY_FROM}" "${BUILD_DIR}/backend.json.stock" || true)
    [ "${n}" = "2" ] || { echo "ERROR: expected 2 Live-profile URLs, found ${n}"; return 1; }
    python3 -I -c 'import sys; s=open(sys.argv[1]).read(); open(sys.argv[2],"w").write(s.replace(sys.argv[3], sys.argv[4]))' \
        "${BUILD_DIR}/backend.json.stock" "${BUILD_DIR}/backend.json" "${RELAY_FROM}" "${RELAY_TO}"
    diff "${BUILD_DIR}/backend.json.stock" "${BUILD_DIR}/backend.json" || true
    ssh "${MHI2}" "mkdir -p /mnt/ols/core_services"
    scp -O "${BUILD_DIR}/backend.json" "${MHI2}:/mnt/ols/core_services/backend.json"
    ssh "${MHI2}" "ls -la /mnt/ols/core_services/backend.json && echo relay_override_ok"
    echo "Restart the MMI to load it (the backend must be the relay build: ./build.sh all-docker)."
}

# Host test of the local Audi connect apps (Czech news, weather): offline
# checks against samples/news, or `./build.sh rhmi-test live '<target>'` to run
# one request against the real sites.
rhmi_test() {
    echo "== building + running local app test (host) ==" >&2
    local mbed
    mbed=$(brew --prefix mbedtls@3 2>/dev/null || brew --prefix mbedtls 2>/dev/null)
    c++ -std=gnu++11 -O2 -Wall -I. -I"${mbed}/include" \
        rhmi_test.cpp "${LIB_SRCS[@]}" \
        -L"${mbed}/lib" -lmbedtls -lmbedx509 -lmbedcrypto -lz -o /tmp/rhmi_test
    DYLD_LIBRARY_PATH="${mbed}/lib" /tmp/rhmi_test "$@"
}

# Static PNGs for the weather page (icons, radar background, legend):
# generated on the host (Pillow + rsvg-convert), copied to the car.
WEATHER_DIR=/mnt/app/armle/etc/weather
weather_assets() {
    echo "== generating + deploying weather assets =="
    python3 assets/make_weather_assets.py "${BUILD_DIR}/weather"
    ssh "${MHI2}" "mount -uw /mnt/app && mkdir -p ${WEATHER_DIR}"
    scp -O "${BUILD_DIR}"/weather/*.png "${MHI2}:${WEATHER_DIR}/"
    ssh "${MHI2}" "ls ${WEATHER_DIR} | grep -c png"
}

# Serve Audi connect news / weather data locally (flags read per request).
apps_on() {
    ssh "${MHI2}" "touch /mnt/persist/mbb_news_cz /mnt/persist/mbb_weather_cz && ls -la /mnt/persist/mbb_*"
}
apps_off() {
    ssh "${MHI2}" "rm -f /mnt/persist/mbb_news_cz /mnt/persist/mbb_weather_cz && echo 'Audi news/weather data restored'"
}

# Google Earth (satellite map) licence: while the flag exists the relay adds the
# licensed satellitemaps_v1 service to the service list (checked per request, no
# backend restart). The imagery needs the patched libearthmobile.so
# (mhi2-ui-redesign). MMI restart afterwards so the HMI reloads the list.
ge_on() {
    ssh "${MHI2}" "touch /mnt/persist/ge_bridge && echo 'satellite map licence on'"
    echo "Now restart the MMI so the service list is reloaded."
}
ge_off() {
    ssh "${MHI2}" "rm -f /mnt/persist/ge_bridge && echo 'satellite map licence off'"
    echo "Restart the MMI to drop the satellite map service again."
}

relay_remove() {
    echo "== removing Audi connect relay override =="
    ssh "${MHI2}" "rm -f /mnt/ols/core_services/backend.json && echo removed"
    echo "Restart the MMI to return to the stock backend.json."
}

# Host build of the full backend against Homebrew mbedTLS (for local testing).
host_build() {
    echo "== host-building ${BIN_NAME} against Homebrew mbedTLS =="
    local mbed
    mbed=$(brew --prefix mbedtls@3 2>/dev/null || brew --prefix mbedtls 2>/dev/null)
    [ -n "${mbed}" ] || { echo "ERROR: install mbedtls (brew install mbedtls)"; return 1; }
    c++ -std=gnu++11 -O2 -Wall -I. -I"${mbed}/include" \
        "${SRCS[@]}" \
        -L"${mbed}/lib" -lmbedtls -lmbedx509 -lmbedcrypto -lz \
        -o /tmp/${BIN_NAME}
    echo "built /tmp/${BIN_NAME} — run: DYLD_LIBRARY_PATH=${mbed}/lib /tmp/${BIN_NAME} -b 127.0.0.1 -p 8099 -k ../here.key"
}

cmd="${1:-all}"
case "${cmd}" in
    compile)            compile ;;
    compile-docker)     compile_docker ;;
    compile-docker-clean) compile_docker clean ;;
    deploy)             deploy ;;
    all)                compile; deploy ;;
    all-docker)         compile_docker; deploy ;;
    start)              start ;;
    stop)               stop ;;
    restart)            restart ;;
    log)                logtail ;;
    status)             status ;;
    here-test)          here_test ;;
    enc-test)           enc_test ;;
    focus-test)         focus_test ;;
    poi-test)           poi_test ;;
    relay-test)         relay_test ;;
    relay-install)      relay_install ;;
    relay-remove)       relay_remove ;;
    rhmi-test)          shift; rhmi_test "$@" ;;
    weather-assets)     weather_assets ;;
    apps-on)            apps_on ;;
    ge-on)              ge_on ;;
    ge-off)             ge_off ;;
    apps-off)           apps_off ;;
    host-build)         host_build ;;
    autostart-install)  autostart_install ;;
    autostart-remove)   autostart_remove ;;
    *) echo "Usage: $0 <compile|compile-docker|compile-docker-clean|deploy|all|all-docker|start|stop|restart|log|status|here-test|enc-test|focus-test|poi-test|relay-test|relay-install|relay-remove|rhmi-test|weather-assets|apps-on|apps-off|ge-on|ge-off|host-build|autostart-install|autostart-remove>"; exit 2 ;;
esac
