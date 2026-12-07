# CD vendor components

Prebuilt FreeDOS 1.4 Lite binaries used by `build_cd.sh` to assemble the
bootable RESTOR-CD (El Torito floppy + ATAPI CD stack):

| File | What | License |
|---|---|---|
| `FD14BOOT.IMG` | FreeDOS 1.4 Lite boot-floppy base image | FreeDOS GPL |
| `COMMAND.COM` | FreeDOS command shell | FreeDOS GPL |
| `HIMEMX.EXE` | XMS memory manager (HIMEM.SYS-compatible) | FreeDOS GPL |
| `SHSUCDX.COM` | MSCDEX-compatible CD driver | GPL |
| `UDVD2.SYS` | ATAPI CD-ROM ASPI driver | freeware (Uni-DVD) |

Upstream: <https://download.freedos.org/> (FD14-LiteUSB.zip). The full
license texts ship inside that archive and in FreeDOS 1.4 media; the
RESTOR-CD keeps them in the floppy image tree.

Everything Sony-specific is absent by design: the CD contains only our
own RESTORER.EXE / MKENTFS.EXE and these free components. Recovery image
data (SONY.IMG parts) is never bundled — users supply their own.
