#!/usr/bin/env bash
# build_cd.sh — assemble RESTORCD.ISO: FreeDOS El-Torito boot floppy + CD payload.
# Milestone 1: bootable command interface with FDISK / FORMAT / RESTORER + ATAPI CD stack.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")            # restor/
SRX7=$ROOT/restorer
STAGE=$HERE/stage
VENDOR=$HERE/vendor
BOOTIMG=$HERE/boot/FLOPPY.IMG
CDROOT=$HERE/cdroot
OUT=$ROOT/out

# 1. restorer binary (build from srx7 real-mode source if missing/stale)
if [ ! -f "$STAGE/RESTORER.EXE" ] || [ "$SRX7/restorer_core.c" -nt "$STAGE/RESTORER.EXE" ] \
   || [ "$SRX7/restorer_dos.c" -nt "$STAGE/RESTORER.EXE" ] \
   || [ "$SRX7/restorer.h" -nt "$STAGE/RESTORER.EXE" ] \
   || [ "$SRX7/logo_art.h" -nt "$STAGE/RESTORER.EXE" ]; then
  echo "== building RESTORER.EXE (Open Watcom, real mode)"
  . "$HOME/open-watcom-1.9/owsetenv.sh"
  mkdir -p "$SRX7/build_rm"
  for s in restorer_dos.c restorer_core.c vendor/miniz_tinfl.c vendor/miniz_shim.c; do
    (cd "$SRX7" && wcc -bt=dos -ml -3 -ox -zq -zc -zt1024 -DRT_STATS -I. -Ivendor "$s" \
        -fo=build_rm/$(basename "$s" .c).o)
  done
  (cd "$SRX7" && cat > build_rm/link.lnk <<'LNK'
system dos
option stack=24k
option quiet
name build_rm/RESTORER.EXE
file build_rm/restorer_dos.o
file build_rm/restorer_core.o
file build_rm/miniz_tinfl.o
file build_rm/miniz_shim.o
LNK
  wlink @build_rm/link.lnk)
  cp "$SRX7/build_rm/RESTORER.EXE" "$STAGE/RESTORER.EXE"
fi

# 1b. mkentfs (NTFS formatter) from restor/mkentfs source
MKENTFS_SRC=$ROOT/mkentfs/mkentfs.c
if [ ! -f "$STAGE/MKENTFS.EXE" ] || [ "$MKENTFS_SRC" -nt "$STAGE/MKENTFS.EXE" ] \
   || [ "$ROOT/mkentfs/secure_gen.h" -nt "$STAGE/MKENTFS.EXE" ] \
   || [ "$ROOT/mkentfs/boot_gen.h" -nt "$STAGE/MKENTFS.EXE" ] \
   || [ "$ROOT/mkentfs/attrdef_gen.h" -nt "$STAGE/MKENTFS.EXE" ] \
   || [ "$SRX7/mbr_gen.h" -nt "$STAGE/MKENTFS.EXE" ]; then
  echo "== building MKENTFS.EXE (Open Watcom, real mode)"
  . "$HOME/open-watcom-1.9/owsetenv.sh"
  mkdir -p "$ROOT/mkentfs/build_dos"
  (cd "$ROOT/mkentfs" && wcc -bt=dos -3 -ml -ox -zq -zc -zt1024 -I. mkentfs.c \
      -fo=build_dos/mkentfs.o)
  (cd "$ROOT/mkentfs" && cat > build_dos/link.lnk <<'LNK'
system dos
option stack=24k
option quiet
name build_dos/MKENTFS.EXE
file build_dos/mkentfs.o
LNK
  wlink @build_dos/link.lnk)
  cp "$ROOT/mkentfs/build_dos/MKENTFS.EXE" "$STAGE/MKENTFS.EXE"
fi

# 2. boot floppy: vendor base (bootable FAT12 FreeDOS w/ kernel+command+fdisk+format),
#    strip installer, add config/autoexec + CD stack + restorer.
echo "== assembling boot floppy"
mkdir -p "$HERE/boot"
cp "$VENDOR/FD14BOOT.IMG" "$BOOTIMG"
for f in SETUP.BAT FDAUTO.BAT FDCONFIG.SYS; do
  mdel -i "$BOOTIMG" "::/$f" 2>/dev/null || true
done
# DOS needs CRLF line endings
sed 's/$/\r/' "$HERE/config.sys"   > "$HERE/build_config.sys"
sed 's/$/\r/' "$HERE/autoexec.bat" > "$HERE/build_autoexec.bat"
mcopy -i "$BOOTIMG" "$HERE/build_config.sys" ::/CONFIG.SYS
mcopy -i "$BOOTIMG" "$HERE/build_autoexec.bat" ::/AUTOEXEC.BAT
mcopy -i "$BOOTIMG" \
      "$VENDOR/HIMEMX.EXE" "$VENDOR/UDVD2.SYS" "$VENDOR/SHSUCDX.COM" \
      "$VENDOR/COMMAND.COM" "$STAGE/RESTORER.EXE" "$STAGE/MKENTFS.EXE" ::/
mlabel -i "$BOOTIMG" ::RESTOR_BOOT

# 3. CD tree
echo "== assembling CD root"
rm -rf "$CDROOT"; mkdir -p "$CDROOT/DOCS" "$CDROOT/IMG"
cp "$ROOT/README.md" "$CDROOT/DOCS/README.TXT"
cp "$ROOT/../SONY_IMAGE_RECONSTRUCTION_SPEC.md" "$CDROOT/DOCS/SPEC-IMG.TXT" 2>/dev/null || true
printf 'Drop TCJN image files here (M2+). Boot floppy tools are self-contained.\n' > "$CDROOT/IMG/PLACEHLD.TXT"

# 4. ISO (El Torito, no-emul floppy boot)
echo "== writing ISO"
mkdir -p "$OUT" "$CDROOT/BOOT"
cp "$BOOTIMG" "$CDROOT/BOOT/FLOPPY.IMG"
xorriso -as mkisofs \
  -o "$OUT/RESTORCD.ISO" \
  -V RESTORCD -iso-level 4 -J -R \
  -b BOOT/FLOPPY.IMG -c BOOT/BOOTCAT.BIN \
  -boot-load-size 1 \
  "$CDROOT"
xorriso -indev "$OUT/RESTORCD.ISO" -report_bootable on 2>/dev/null | sed -n '1,12p' || true
ls -la "$OUT/RESTORCD.ISO"
