#!/bin/zsh
# Write fw_alif to the SK-B1 MRAM over SWD only (onboard J-Link), then reset the whole chip with the
# reset pin. hub #300 T1b: works with SES v1.112.0 / DM state. SETOOLS makes the ATOC (app-gen-toc,
# no serial port); J-Link writes zephyr.bin @0x80000000 and AppTocPackage.bin at the package start
# address app-gen-toc reports (the package ends at a fixed address, so the start moves with its size).
# ATOC (hub #307 A2): alif-b1-flash-conf.json next to this script = the Balletto B1 device config
# (SETOOLS app-device-config-1c.json) and our HE image only. hub #300 used SETOOLS' west-gen-flash-conf.json:
# the Ensemble E7 device config plus A32 / M55-HP stubs for cores the B1 does not have
# (ALIF_TOC_CONF=west-gen-flash-conf.json builds that one again).
# JLINK_SN picks the board (default the left SK-B1, 1219649579). ALIF_RESET=sys restarts with the core's system
# reset request (J-Link reset type 0, AIRCR.SYSRESETREQ) instead of the reset pin (hub #307: SWD without NSRST).
# usage: tools/swd_flash.sh [build dir]   (default ~/alif/build/fw_alif)
set -e
BUILD=${1:-$HOME/alif/build/fw_alif}
SE=${ALIF_SE_TOOLS_DIR:-$HOME/alif/setools/app-release-exec-macos}
SN=${JLINK_SN:-1219649579}
CONF=${ALIF_TOC_CONF:-vuebuds-b1-flash-conf.json}
TMP=$(mktemp -d)
RTYPE=2; [ "${ALIF_RESET:-pin}" = sys ] && RTYPE=0
cp $BUILD/zephyr/zephyr.bin $SE/build/images/zephyr.bin
[ "$CONF" = vuebuds-b1-flash-conf.json ] && cp ${0:A:h}/alif-b1-flash-conf.json $SE/build/config/$CONF
(cd $SE && ./app-gen-toc -f build/config/$CONF < /dev/null > $TMP/toc.log 2>&1)
TOC_ADDR=$(awk '/APP Package Start Address/{f=1} f && /^0x8/{print $1; exit}' $SE/build/app-package-map.txt)
echo "ATOC from $CONF at $TOC_ADDR ($(stat -f %z $SE/build/AppTocPackage.bin) B)"
[ -n "$TOC_ADDR" ]
python3 -c "import sys; d=open(sys.argv[1],'rb').read(); d+=b'\xff'*((-len(d))%16); open(sys.argv[2],'wb').write(d)" \
  $SE/build/images/zephyr.bin $TMP/app.bin
cp $SE/build/AppTocPackage.bin $TMP/toc.bin
cat > $TMP/w.jlink <<J
h
loadbin $TMP/app.bin 0x80000000
loadbin $TMP/toc.bin $TOC_ADDR
verifybin $TMP/app.bin 0x80000000
verifybin $TMP/toc.bin $TOC_ADDR
RSetType $RTYPE
r
g
qc
J
JLINK=${JLINK_DIR:-/Applications/SEGGER/JLink}/JLinkExe
perl -e 'alarm 90; exec @ARGV' $JLINK -USB $SN -device AB1C1F4M51820PH -if SWD -speed 4000 -autoconnect 1 \
  -CommandFile $TMP/w.jlink < /dev/null > $TMP/w.log 2>&1
n=$(grep -c "Verify successful" $TMP/w.log || true)
echo "verify ok: $n / 2 (log $TMP/w.log)"
[ "$n" = 2 ]
