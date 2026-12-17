#!/bin/zsh
# Write fw_alif to the SK-B1 MRAM over SWD only (onboard J-Link), then reset the whole chip with the
# reset pin. hub #300 T1b: works with SES v1.112.0 / DM state. SETOOLS makes the ATOC (app-gen-toc,
# no serial port); J-Link writes zephyr.bin @0x80000000 and AppTocPackage.bin @0x801c9200.
# usage: tools/swd_flash.sh [build dir]   (default ~/alif/build/fw_alif)
set -e
BUILD=${1:-$HOME/alif/build/fw_alif}
SE=${ALIF_SE_TOOLS_DIR:-$HOME/alif/setools/app-release-exec-macos}
SN=${JLINK_SN:-1219649579}
TMP=$(mktemp -d)
cp $BUILD/zephyr/zephyr.bin $SE/build/images/zephyr.bin
(cd $SE && ./app-gen-toc -f build/config/west-gen-flash-conf.json < /dev/null > $TMP/toc.log 2>&1)
python3 -c "import sys; d=open(sys.argv[1],'rb').read(); d+=b'\xff'*((-len(d))%16); open(sys.argv[2],'wb').write(d)" \
  $SE/build/images/zephyr.bin $TMP/app.bin
cp $SE/build/AppTocPackage.bin $TMP/toc.bin
cat > $TMP/w.jlink <<J
h
loadbin $TMP/app.bin 0x80000000
loadbin $TMP/toc.bin 0x801c9200
verifybin $TMP/app.bin 0x80000000
verifybin $TMP/toc.bin 0x801c9200
RSetType 2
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
