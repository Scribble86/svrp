#!/usr/bin/env bash
# build_rm.sh — RESTORER.EXE via Open Watcom 1.9 (16-bit real mode).
# Activate the Watcom environment first: either `source /path/to/owsetenv.sh`
# or set OWSETENV=/path/to/owsetenv.sh before running.
set -e
cd "$(dirname "$0")"
if [ -n "${OWSETENV:-}" ]; then . "$OWSETENV"; fi
OUT=${1:-RESTORER.EXE}
mkdir -p build_rm
rm -f build_rm/*.o
for src in restorer_dos.c restorer_core.c vendor/miniz_tinfl.c vendor/miniz_shim.c; do
  b=$(basename "$src" .c)
  wcc -bt=dos -ml -3 -ox -zq -zc -zt1024 -DRT_STATS -I. -Ivendor "$src" -fo=build_rm/$b.o
done
cat > build_rm/link.lnk <<LNK
system dos
option stack=24k
option quiet
name build_dos/$OUT
file build_rm/restorer_dos.o
file build_rm/restorer_core.o
file build_rm/miniz_tinfl.o
file build_rm/miniz_shim.o
LNK
wlink @build_rm/link.lnk
