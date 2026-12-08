# XP-era Sony VAIO recovery — the RESTOR toolchain

**Our approach changed.** Instead of patching Sony's recovery software (INSTALL4,
`recovery.exe`, Sony's `RESTORER`/BLITTER) to sneak past its model checks, we wrote
**our own recovery stack** and use only the *original Sony recovery image files*
(`SONY.IMG` + `SONY.I01…I99` parts) as input. Nothing of Sony's locked boot/installer
software is involved at restore time — so there are no model checks to bypass, no
per-build byte patches to break, and no Sony binaries ship in this repository.

The result is a bootable **RESTOR-CD** that takes any compatible PC from blank disk
to restored Sony Windows XP image:

```
your original Sony recovery image  ──►  RESTOR-CD (ours)  ──►  restored, bootable XP
```

## Quick start

1. Get the recovery image parts from your Sony XP-era recovery discs — the
   `SONY.IMG` / `SONY.I01` … files (usually on System Recovery CD1, in a folder
   like `IMG/`; ISO extraction tools like 7-Zip work, or see
   [`restor/tools/mkrestoremedia.py`](restor/tools/mkrestoremedia.py) which also
   reads ISOs directly).
2. Burn or mount [`restor/RESTORCD.ISO`](restor/RESTORCD.ISO) (a small FreeDOS
   boot CD) and boot the target machine from it.
3. The **SVRP RESTOR-CD menu** appears (braille SONY/VAIO splash → menu):
   - `1  Begin recovery` — finds the image on your media, probes it, partitions
     and formats the target disk automatically (NTFS images get an in-DOS NTFS
     format via MKENTFS), restores, then prompts for a reboot.
   - `2  Partition and format`, `3  Show partition table`, `5  Boot from disk`,
     `6  Quit to DOS` round out the menu.
4. Or drive it from the command line at the DOS prompt:
   `restorer <disk:partition> <image-path>` (e.g. `restorer 1:2 D:\SONY.IMG`).

If the image set is bigger than your target media, repackage it first:

```sh
python3 restor/tools/mkrestoremedia.py /path/to/parts-or-disc.iso -m cd     # 700 MB discs
python3 restor/tools/mkrestoremedia.py /path/to/parts-or-disc.iso -m dvd    # 4.7 GB discs
python3 restor/tools/mkrestoremedia.py /path/to/parts-or-disc.iso -m thumb  # one big ISO
```

Multi-disc sets keep Sony's own part-chain (`SONY.IMG → .I01 → .I02 …`) and the
RESTOR-CD walks them with disc-change prompts, exactly like the original media.

## Supported images

Tested end-to-end (blank disk → partition → format → restore → boot):

| Image | Volume | Result |
|---|---|---|
| **PCG-SRX7** System Recovery (FAT32) | 4.3 GB | restore byte-exact; boots to XP kernel on real VAIO hardware (QEMU hits Sony's own driver gap — see below) |
| **PCG-BZ series / bz570n** (NTFS) | 18.8 GB | restore byte-exact; **boots to the XP welcome screen, in VM and on hardware** |
| **PCV-RS400 / RS410** (NTFS) | 5.5 GB | restore byte-exact with zero per-model changes; **boots to the XP welcome screen in VM** |

More XP-era image sets to come. The restorer is model-agnostic by construction: it
reads the image's own geometry and never consults BIOS/DMI identity.

## What's in this directory

```
restor/RESTORCD.ISO      prebuilt bootable recovery CD (the thing to burn)
restor/restorer/         RESTORER: C sources (16-bit real-mode DOS + portable core),
                         SVRP MBR source, vendored miniz, build_rm.sh, prebuilt EXE
restor/mkentfs/          MKENTFS: in-DOS NTFS 1.x formatter (source + prebuilt EXE)
restor/cd/               RESTOR-CD assembly: build_cd.sh + FreeDOS vendor files
restor/tools/            mkrestoremedia.py — image-set → CD/DVD/thumbdrive ISOs
patch_recovery_iso.py    LEGACY disc patcher (see below)
APPRUN.EXE               LEGACY Application-Restore CD launcher
RESTORER.EXE             the same lock-free restorer, for the legacy patcher flow
```

Build from source: Open Watcom 1.9 (not the 2.0 beta) — `restor/restorer/build_rm.sh`,
`restor/mkentfs` + `restor/cd/build_cd.sh` for the CD. RESTORER is extender-free real
mode: the same .EXE runs identically under QEMU/SeaBIOS and on period hardware.

## Design notes

- **Container cracked:** Sony's `TCJN` part format is one continuous zlib stream cut
  at arbitrary offsets, each part carrying a 0x200 header (cumulative-offset chain,
  per-part length, `~CRC32` integrity fields). The decompressed stream is flat volume
  metadata + cluster records scattered to their recorded cluster numbers — the
  restorer streams it with a 32 KiB window, so it runs in real-mode DOS on any machine.
- **No NTFS driver needed:** restore is raw block I/O (INT 13h EDD); the image's own
  MFT run lists drive the scatter. `MKENTFS` pre-formats NTFS 1.x volumes the same way.
- **VM caveat (FAT32 images):** the SRX7 image's CriticalDeviceDatabase predates
  class-code IDE binding, so a QEMU virtual disk gets no port driver attached and XP
  bugchecks `0x7B` — a limitation of the *image*, not the restore (the volume is
  byte-exact and boots on the hardware it was staged for). NTFS images boot fine in VMs.

## Legacy: the disc-patching approach

`patch_recovery_iso.py` still works for PCG-SRX7 System Recovery CD1 / Application
Restore CD: it patches Sony's `INSTALL4.EXE` + `recovery.exe` gates in place and swaps
our `RESTORER.EXE` into the disc size-neutrally, preserving the original boot flow.
Use it if you specifically want the *original Sony discs, unlocked*; use the RESTOR
toolchain above for everything else (any machine, any supported image, no Sony
installer stack involved).

```sh
pip install pycdlib
python3 patch_recovery_iso.py cd1_original.iso cd1_unlocked.iso
```
