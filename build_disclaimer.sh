#!/bin/bash
# build_disclaimer.sh — removes the Audi connect "use only when the traffic
# situation permits" screen (PatchConnectDisclaimer, HMI class RemoteHMIService).
#
# The class comes from a jxe2jar conversion of the car's own /ifs/lsd.jxe and
# ships in its own jar, put first on the HMI's -Xbootclasspath in lsd.sh (the
# same mechanism as the car's nav_kombi_patch.jar / carplay_hook.jar).
#
# Toolchain: Zulu 8 JDK (javac/java/jar/javap) as for nav_kombi_patch.jar and
# carplay_hook.jar; class version stays 46 (Java 1.2) for the car's J9 (CDC 1.1).
#
# Usage:
#   ./build_disclaimer.sh            # build build_hmi/connect_disclaimer.jar + verify
#   CHECK=1  ./build_disclaimer.sh   # + load/verify it in a separate J9 on the car
#                                    #   (patched vs stock; the HMI keeps running)
#   DEPLOY=1 ./build_disclaimer.sh   # + check, install the jar, add it to lsd.sh,
#                                    #   create the flag; then restart the MMI
#   REMOVE=1 ./build_disclaimer.sh   # take it out of lsd.sh again + drop the flag
#
# Runtime toggle (takes effect at the next MMI restart):
#   ssh mhi2w 'rm -f  /mnt/persist/no_connect_disclaimer'   # stock disclaimer
#   ssh mhi2w 'touch /mnt/persist/no_connect_disclaimer'    # no disclaimer
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Shared MHI2 workspace (see ~/Documents/mhi2-firmware/lsd/README.md). RemoteHMIService is
# shipped whole, so it comes from the car-proven rubiks jxe-to-jar 0.0.7 conversion.
FW_HOME="${MHI2_FW_HOME:-$HOME/Documents/mhi2-firmware}"
LSD_JAR="${LSD_JAR:-$FW_HOME/lsd/lsd-rks.jar}"
LSD_JXE="${LSD_JXE:-$FW_HOME/lsd/lsd.jxe}"   # the jxe LSD_JAR came from (= car, sha256 6a2197b7…)
SSH_HOST="${SSH_HOST:-mhi2w}"
FLAG_FILE="${FLAG_FILE:-/mnt/persist/no_connect_disclaimer}"
DEVICE_JAR="/mnt/app/eso/hmi/lsd/jars/connect_disclaimer.jar"
LSD_SH="/mnt/app/eso/hmi/lsd/lsd.sh"
CLASS="de.audi.tghu.online.app.remotehmi.RemoteHMIService"
ENTRY="de/audi/tghu/online/app/remotehmi/RemoteHMIService.class"

# Zulu 8 — the JDK the car's working HMI patches (nav_kombi_patch.jar, carplay_hook.jar)
# are built with; it handles class version 46 natively and its `jar` gives the same layout.
ZULU8="${ZULU8:-$FW_HOME/jdk/zulu8}"
[ -x "${ZULU8}/bin/javac" ] || { echo "ERROR: Zulu 8 JDK not found (set ZULU8=<jdk home>)"; exit 1; }
JH="$ZULU8"
JAVASSIST="${JAVASSIST:-/tmp/patchlib/javassist.jar}"
if [ ! -f "$JAVASSIST" ]; then
    echo "Fetching javassist..."
    mkdir -p "$(dirname "$JAVASSIST")"
    curl -sSL -o "$JAVASSIST" \
      https://repo1.maven.org/maven2/org/javassist/javassist/3.29.2-GA/javassist-3.29.2-GA.jar
fi
[ -f "$LSD_JAR" ] || { echo "ERROR: HMI jar not found: $LSD_JAR (jxe2jar of the car's /ifs/lsd.jxe)"; exit 1; }

BUILD_DIR="${SCRIPT_DIR}/build_hmi"
OUT_JAR="${BUILD_DIR}/connect_disclaimer.jar"
CHECK_JAR="${BUILD_DIR}/hmi_check.jar"

if [ "${REMOVE:-0}" = "1" ]; then
    echo "Removing ${DEVICE_JAR} from ${LSD_SH} and the flag..."
    TMP_SH="$(mktemp)"
    scp -O -q "${SSH_HOST}:${LSD_SH}" "$TMP_SH"
    python3 -I - "$TMP_SH" "$DEVICE_JAR" <<'EOF'
import sys
p, jar = sys.argv[1], sys.argv[2]
s = open(p).read()
s2 = s.replace(jar + ":", "")
open(p, "w").write(s2)
print("  lsd.sh: %s" % ("entry removed" if s2 != s else "entry not present"))
EOF
    ssh "$SSH_HOST" "mount -uw /mnt/app"
    scp -O -q "$TMP_SH" "${SSH_HOST}:${LSD_SH}"
    ssh "$SSH_HOST" "rm -f ${FLAG_FILE}; grep -c connect_disclaimer ${LSD_SH} || true"
    rm -f "$TMP_SH"
    echo "Done — restart the MMI to load the stock class."
    exit 0
fi

rm -rf "$BUILD_DIR"; mkdir -p "$BUILD_DIR/tool" "$BUILD_DIR/classes" "$BUILD_DIR/check" "$BUILD_DIR/verify"
echo "javac: $("${JH}/bin/javac" -version 2>&1)"
echo "Compiling patcher..."
"${JH}/bin/javac" -cp "$JAVASSIST" -d "$BUILD_DIR/tool" "${SCRIPT_DIR}/PatchConnectDisclaimer.java"
echo "Patching ${CLASS} (flag ${FLAG_FILE})..."
"${JH}/bin/java" -cp "${JAVASSIST}:${BUILD_DIR}/tool" PatchConnectDisclaimer "$LSD_JAR" "$BUILD_DIR/classes" "$FLAG_FILE"
"${JH}/bin/java" -cp "${JAVASSIST}:${BUILD_DIR}/tool" PatchConnectDisclaimer --harness "$BUILD_DIR/check"
# Same packaging as the car's working patch jars: Zulu `jar cf` (manifest + class tree).
"${JH}/bin/jar" cf "$OUT_JAR" -C "$BUILD_DIR/classes" .
"${JH}/bin/jar" cf "$CHECK_JAR" -C "$BUILD_DIR/check" .

# ── Structural verification ─────────────────────────────────────────────────
echo ""
echo "Verifying..."
(cd "$BUILD_DIR/verify" && mkdir -p orig patched \
    && (cd orig && "${JH}/bin/jar" xf "$LSD_JAR" "$ENTRY") \
    && (cd patched && "${JH}/bin/jar" xf "$OUT_JAR" "$ENTRY"))
for v in orig patched; do
    F="$BUILD_DIR/verify/$v/$ENTRY"
    "${JH}/bin/javap" -v -p "$F" >/dev/null 2>&1 || { echo "ERROR: $v class does not parse"; exit 1; }
    VER=$("${JH}/bin/javap" -v -p "$F" 2>/dev/null | awk '/major version/{print $3}')
    [ "$VER" = "46" ] || { echo "ERROR: $v class version $VER (expected 46)"; exit 1; }
done
echo "  OK: class parses, version 46."
# Every method except the constructors must be byte-for-byte the same code.
python3 -I - "$JH/bin/javap" "$BUILD_DIR/verify/orig/$ENTRY" "$BUILD_DIR/verify/patched/$ENTRY" <<'EOF'
import re, subprocess, sys
javap, a, b = sys.argv[1:4]
def methods(path):
    out = subprocess.run([javap, "-c", "-p", path], capture_output=True, text=True, check=True).stdout
    blocks, name = {}, None
    for line in out.splitlines():
        if re.match(r"^  \S", line) and line.rstrip().endswith(";"):
            name = line.strip(); blocks[name] = []
        elif name:
            # constant-pool indices may shift; compare opcodes + operands' symbolic comments
            blocks[name].append(re.sub(r"#\d+", "#", line))
    return blocks
ma, mb = methods(a), methods(b)
if set(ma) != set(mb):
    sys.exit("ERROR: method set differs: %s" % (set(ma) ^ set(mb)))
changed = [m for m in ma if ma[m] != mb[m]]
bad = [m for m in changed if "RemoteHMIService(" not in m]
if bad:
    sys.exit("ERROR: non-constructor methods changed: %s" % bad)
print("  OK: %d methods; only the constructor changed (%d)." % (len(ma), len(changed)))
EOF
if [ -f "$LSD_JXE" ]; then
    echo "  reference jxe: $(stat -f %z "$LSD_JXE") bytes ($(basename "$LSD_JXE"))"
fi

car_check() {
    echo ""
    echo "Load/verify check in a separate J9 on the car (patched vs stock)..."
    LOCAL_SIZE=$(stat -f %z "$LSD_JXE")
    CAR_SIZE=$(ssh "$SSH_HOST" "ls -l /ifs/lsd.jxe" | awk '{print $5}')
    if [ "$LOCAL_SIZE" != "$CAR_SIZE" ]; then
        echo "ERROR: /ifs/lsd.jxe on the car is $CAR_SIZE bytes, the converted one $LOCAL_SIZE —"
        echo "       firmware differs; re-convert the car's lsd.jxe before patching."
        exit 1
    fi
    echo "  /ifs/lsd.jxe matches the converted HMI ($CAR_SIZE bytes)."
    scp -O -q "$OUT_JAR" "${SSH_HOST}:/tmp/connect_disclaimer.jar"
    scp -O -q "$CHECK_JAR" "${SSH_HOST}:/tmp/hmi_check.jar"
    ssh "$SSH_HOST" "sh -s" <<EOF | tee "$BUILD_DIR/car_check.txt"
run() {
  echo "===== \$1"
  /ifs/jre/bin/j9 -Dcom.ibm.oti.vm.bootstrap.library.path=/ifs/jre/bin -Djava.library.path=/ifs/jre/bin \\
      -Xmx16m -Xmn1m -Xbootclasspath:\$2/ifs/lsd.jxe -cp /tmp/hmi_check.jar HmiJ9Check ${CLASS} \\
      > /tmp/hmi_check.txt 2>&1 &
  pid=\$!
  i=0; while [ \$i -lt 60 ] && kill -0 \$pid 2>/dev/null; do sleep 1; i=\$((i+1)); done
  kill -0 \$pid 2>/dev/null && { kill -9 \$pid; echo "(killed after 60 s)"; }
  cat /tmp/hmi_check.txt
}
run PATCHED /tmp/connect_disclaimer.jar:
run STOCK ""
rm -f /tmp/hmi_check.txt
EOF
    grep -A1 '===== PATCHED' "$BUILD_DIR/car_check.txt" | grep -q '^OK' \
        || { echo "ERROR: patched class did not load cleanly on the car — not deploying."; exit 1; }
    echo "  OK: patched class loads and verifies on the car's J9."
}

if [ "${CHECK:-0}" = "1" ] || [ "${DEPLOY:-0}" = "1" ]; then
    car_check
fi

if [ "${DEPLOY:-0}" = "1" ]; then
    echo ""
    echo "Installing ${DEVICE_JAR} and adding it to ${LSD_SH}..."
    TMP_SH="$(mktemp)"
    scp -O -q "${SSH_HOST}:${LSD_SH}" "$TMP_SH"
    python3 -I - "$TMP_SH" "$DEVICE_JAR" <<'EOF'
import re, sys
p, jar = sys.argv[1], sys.argv[2]
s = open(p).read()
if jar in s:
    print("  lsd.sh: already present"); sys.exit(0)
m = re.search(r'^BOOTCLASSPATH="', s, re.M)
if not m:
    sys.exit("ERROR: no BOOTCLASSPATH= line in lsd.sh — not touching it")
s = s[:m.end()] + jar + ":" + s[m.end():]
open(p, "w").write(s)
print("  lsd.sh: %s prepended to BOOTCLASSPATH" % jar)
EOF
    ssh "$SSH_HOST" "mount -uw /mnt/app; [ -f ${LSD_SH}.pre_disclaimer ] || cp ${LSD_SH} ${LSD_SH}.pre_disclaimer"
    scp -O -q "$OUT_JAR" "${SSH_HOST}:${DEVICE_JAR}"
    scp -O -q "$TMP_SH" "${SSH_HOST}:${LSD_SH}"
    rm -f "$TMP_SH"
    ssh "$SSH_HOST" "touch ${FLAG_FILE}; ls -la ${DEVICE_JAR} ${FLAG_FILE}; grep -n '^BOOTCLASSPATH=\"' ${LSD_SH} | head -1"
    echo ""
    echo "Installed. Restart the MMI to load it. Rollback: REMOVE=1 ./build_disclaimer.sh"
    echo "(or restore ${LSD_SH}.pre_disclaimer)."
else
    echo ""
    echo "Check on the car:  CHECK=1 ./build_disclaimer.sh     Install:  DEPLOY=1 ./build_disclaimer.sh"
fi
