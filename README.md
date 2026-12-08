# Sony VAIO Recovery Patcher (SVRP)
![GitHub release (latest by date)](https://img.shields.io/github/v/release/vir0z4/svrp)
![GitHub all releases](https://img.shields.io/github/downloads/vir0z4/svrp/total)
![GitHub issues](https://img.shields.io/github/issues/vir0z4/svrp)
![GitHub](https://img.shields.io/github/license/vir0z4/svrp)

SVRP unlocks Sony VAIO recoveries so they can run on a VAIO other than the exact unit
they were made for. For Vista/7/8 that means **patching the media to bypass Sony's
model checks**; for XP-era recoveries we took a different route — **our own recovery
stack that uses only the original Sony image files**. This repository has two parts:

- **[Vista / 7 / 8 patcher](Vista_Win7/)** — the original SVRP: a GUI/batch tool that patches
  split WIM (`.sny`) and application (`.mod`) files. Described below.
- **[XP recovery toolchain](XP/)** — the RESTOR stack: a bootable recovery CD that restores
  your original `SONY.IMG` recovery images on any compatible machine, plus media
  repackaging tools (and a legacy disc patcher). See the notes directly below.

---

## XP recovery toolchain ([`XP/`](XP/))

**New generalized approach:** instead of patching Sony's recovery software, SVRP now
ships its **own lock-free recovery stack** — a bootable FreeDOS RESTOR-CD
(`XP/restor/RESTORCD.ISO`) whose restorer takes the *original Sony recovery image
files* (`SONY.IMG` + parts) and restores them onto any compatible machine: automatic
partitioning, NTFS/FAT32 formatting, and byte-exact scatter-restore, driven by an
interactive menu. A companion tool (`mkrestoremedia.py`) repackages an image set into
CD / DVD / thumbdrive ISOs. Tested with **PCG-SRX7**, **bz570n** and **PCV-RS400**
images; more are coming. See **[XP/README.md](XP/README.md)**.

The legacy disc patcher (`XP/patch_recovery_iso.py`) is still available if you want
the original Sony discs themselves unlocked (it patches the disc files in place; no
Sony binaries ship here).

> **Status.** The RESTOR toolchain is validated end-to-end in QEMU and on real VAIO
> hardware (bz570n NTFS images boot to the XP welcome screen in VMs; SRX7 FAT32
> restores are byte-exact but hit a Sony image driver gap when booted in a VM).
> Vista/7/8 recoveries remain the domain of the [GUI patcher](Vista_Win7/).

---

## Vista / 7 / 8 patcher ([`Vista_Win7/`](Vista_Win7/))

### GUI version

*SVRP* is a utility designed to patch and combine split WIM (.sny) and .mod files from Sony VAIO recoveries, **in order to bypass Sony's model checks**. This tool can be used when the recovery discs refuse to install, as they were not made on the unit they are trying to be installed on.

It can patch **.sny** files, which contain the Windows installation in form of a WIM, and **.mod** files, which are applications (most of the VAIO apps, and others). 

This part does not support Windows 98, ME, 2000 or XP recoveries — most if not all Vista, 7, and 8 recoveries are supported. (XP-era PCG-SRX7 recoveries are handled separately by the **[XP recovery patcher](XP/)** above.)

![SVRP GUI Screenshot](https://vaiolibrary.com/images/c/ce/SVRP_main_crop.png)

The GUI version is **easier and faster to use** compared to the batch version, and it features an auto .mod patcher which detects all the .mod files in a folder, and automatically patches all of them.

The tool and its files live in [`Vista_Win7/`](Vista_Win7/).

## Documentation

**Please visit the [documentation](https://svrp.vaiolibrary.com).**

SVRP must be installed in the default location (C:\SVRP).

For support, please join the [SonyPlaza](https://discord.gg/bF9BgTzqZk) Discord server and talk to us on the #vaio channel.

## Miscellaneous Informations

The XP recovery patch tool was developed with assistance from AI and reverse engineering tools by Scribble.

The Vista/Win7 patch tool was developed with Python and batch, and was packaged to a standalone exe by Nuitka.

[wimlib-imagex](https://wimlib.net) (version 1.14.3) is the tool of choice for exporting and extracting WIMs. It is used over Microsoft's ImageX as it offers more functionality, stability, and has a considerably higher success rate.

Sony Vaio MOD Patcher (patchmod.exe) is used to patch .sny and .mod files, in order for wimlib-imagex to be able to recognize them. Original source of this program is currently unknown, as it was originally published on the now defunct NotebookReview forums.

This patching method was discovered by a NotebookReview forum user named "madurai_tiger". Download link to the original tool [here](https://drive.google.com/file/d/1YD7bDr-aW9nuFUKLNVEx94GMLfDBNo_b/view?usp=sharing). The original tool is not automated, and it fails to put together some split WIM files correctly, as it uses Microsoft's ImageX instead of the better wimlib-imagex.
