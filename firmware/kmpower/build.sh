#!/bin/sh
# Compile kmpower pour la caméra (ARM926, uClibc, statique) et lance l'auto-test sur l'hôte.
set -e
cd "$(dirname "$0")"
TC="$(cd ../.. && pwd)/arm-anykav200-crosstool/usr/bin"
export LD_LIBRARY_PATH="$TC/../host-lib32${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"   # libz i386 pour as/ld
gcc -Wall -Wextra -O2 -o /tmp/kmpower-host kmpower.c -lm && /tmp/kmpower-host selftest && rm -f /tmp/kmpower-host
nice "$TC/arm-anykav200-linux-uclibcgnueabi-gcc" -std=gnu99 -Wall -Os -static -o kmpower kmpower.c -lm
"$TC/arm-anykav200-linux-uclibcgnueabi-strip" kmpower 2>/dev/null || arm-linux-gnueabi-strip kmpower
file kmpower
