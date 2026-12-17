#!/bin/zsh
# Read the RTT log buffer of the SK-B1 once over SWD (onboard J-Link; JLINK_SN picks the board, default the left
# one). usage: tools/rtt_dump.sh <out.txt> <zephyr.elf>. Finds _SEGGER_RTT in the ELF and reads buffer 0's
# pointer/size from the control block (buffer size can differ between builds).
D=$(mktemp -d)
SN=${JLINK_SN:-1219649579}
J=${JLINK_DIR:-/Applications/SEGGER/JLink}/JLinkExe
source ~/alif/env.sh >/dev/null 2>&1
CB=$(arm-zephyr-eabi-nm "$2" | awk '$3=="_SEGGER_RTT"{print $1}')
cat > $D/_cb2.jlink <<X
mem32 0x$CB 12
qc
X
perl -e 'alarm 40; exec @ARGV' $J -USB $SN -device AB1C1F4M51820PH -if SWD -speed 4000 -autoconnect 1 -CommandFile $D/_cb2.jlink < /dev/null > $D/_cb2.log 2>&1
read P S W R <<< $(python3 - "$CB" <<P
import sys,re
cb=int(sys.argv[1],16); words={}
for l in open('$D/_cb2.log'):
    m=re.match(r'^([0-9A-F]{8}) = (.*)',l)
    if m:
        a=int(m.group(1),16)
        for i,x in enumerate(m.group(2).split()): words[a+4*i]=int(x,16)
b=cb+24  # aUp[0]: sName, pBuffer, SizeOfBuffer, WrOff, RdOff, Flags
print(hex(words[b+4]), hex(words[b+8]), hex(words[b+12]), hex(words[b+16]))
P
)
cat > $D/_dump2.jlink <<X
savebin $D/_rtt2.bin, $P, $S
w4 $(printf '0x%x' $((0x$CB + 24 + 16))) $W
qc
X
perl -e 'alarm 60; exec @ARGV' $J -USB $SN -device AB1C1F4M51820PH -if SWD -speed 4000 -autoconnect 1 -CommandFile $D/_dump2.jlink < /dev/null > /dev/null 2>&1
python3 - "$W" "$R" "$1" <<P
import sys,re
w=int(sys.argv[1],16); r=int(sys.argv[2],16); d=open('$D/_rtt2.bin','rb').read()
t=d[r:w] if r<=w else d[r:]+d[:w]
s=re.sub(r'\x1b\[[0-9;]*m','',t.decode('latin1'))
open(sys.argv[3],'w').write(s); print(s)
P
