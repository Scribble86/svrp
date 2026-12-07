/*
 * MKENTFS.C — create an NTFS 3.1 file system on a partition (real-mode DOS).
 *
 * Part of the restor toolset (see ../README.md). Companion to FORMAT.BAT:
 * stock DOS FORMAT makes FAT32; this makes the NTFS half of the SRX-7
 * layout (C:=NTFS restore target, D:=FAT32 tools partition).
 *
 * Layout byte-verified against a reference image created with ntfsprogs
 * mkntfs (ntfs-3g 2026.11.30): 4 KiB clusters, 1 KiB MFT records,
 * 4 KiB index blocks, $Boot at LCN 0-1, $MFT cluster bitmap at 2,
 * $MFT at 4 (cluster 3 left free), $MFTMirr at nr_clusters/2, $LogFile
 * right after the mirror, volume = partition minus its last sector
 * (backup $Boot there). Non-resident attribute header: highest_vcn at
 * +0x18, runlist offset at +0x20, alloc/real/init sizes at +0x28/0x30/0x38.
 * FILE_NAME values: name length at +0x40, namespace at +0x41, name at +0x42.
 * fixups applied on write (usa value 1).
 * $Secure (record 9) is embedded verbatim from the reference volume
 * (secure_gen.h: SI, $SDS head + 0x40000 duplicate, $SDH/$SII index
 * roots); records 3-8 additionally carry the standard 100-byte resident
 * security descriptor (NT4-style belt-and-braces).
 *
 * Usage:  MKENTFS <disk> <part> [label]
 *   disk: 80=first BIOS hard disk (hex), part: 1..4 (MBR partition number)
 *
 * I/O: raw BIOS INT 13h extended (EDD, DAP) absolute reads/writes — no
 * drive letters, no dependency on DOS file system drivers.
 *
 * Memory: keeps only the 28 KiB MFT image + 4 KiB INDX + a 32 KiB I/O
 * buffer resident; the cluster bitmap and $UpCase are streamed per cluster
 * so even an 80 GB volume needs no more than ~64 KiB conventional memory.
 *
 * Build (OpenWatcom, C89):   wcc -bt=dos -mc mkentfs.c   (then wlink)
 * Host test build:      cc -DHOST_TEST -o mkentfs_test mkentfs.c
 *   ./mkentfs_test <disk-image> <part> LABEL   (INT 13h -> pread/pwrite)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HOST_TEST
#include <fcntl.h>
#include <unistd.h>
#else
#include <i86.h>
#include <dos.h>
#endif

/* ------------------------------------------------------------------ */
/* types and constants                                                 */

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned long  u32;
typedef unsigned long long u64;

#define SECT   512
#define CSHIFT 3                 /* 8 sectors per cluster */
#define CSEC   (1u << CSHIFT)
#define CLUSZ  (CSEC * SECT)     /* 4096-byte clusters */
#define REC    1024              /* MFT record size */
#define NREC   27                /* records 0..26 (0-8, 10, 11 in use) */
#define INDX_BLK 4096

#include "attrdef_gen.h"   /* attrdef_ntfs3x[2560]: $AttrDef content */
#include "secure_gen.h"    /* $Secure tables verbatim from reference (LCN 3144) */
#include "boot_gen.h"      /* genuine XP NTFS PBR bootstrap (mkntfs ships a stub!) */
#include "../../srx7/restorer/mbr_gen.h" /* svrp_mbr[]: SVRP MBR loader,
                                            shared with the restorer (mbr/svrpmbr.S) */

/* system file record numbers (reference layout) */
#define R_MFT       0
#define R_MFTMIRR   1
#define R_LOGFILE   2
#define R_VOLUME    3
#define R_ATTRDEF   4
#define R_ROOT      5
#define R_BITMAP    6
#define R_BOOT      7
#define R_BADCLUS   8
#define R_SECURE    9
#define R_UPCASE    10
#define R_EXTEND    11

/* attribute types */
#define AT_STANDARD_INFORMATION 0x10
#define AT_FILE_NAME            0x30
#define AT_VOLUME_NAME          0x60
#define AT_VOLUME_INFORMATION   0x70
#define AT_DATA                 0x80
#define AT_INDEX_ROOT           0x90
#define AT_INDEX_ALLOCATION     0xA0
#define AT_BITMAP               0xB0
#define AT_SECURITY_DESCRIPTOR  0x50

/* ------------------------------------------------------------------ */
/* disk I/O                                                            */

static u64 part_start, part_sect;   /* partition base / size in sectors */
static u32 disk = 0x80;             /* BIOS drive number */

#ifndef HOST_TEST

/* INT 13h block transport, pattern proven by srx7/restorer_dos.c on both
 * QEMU/SeaBIOS and real hardware: EDD check (AH=41h), 16-byte DAP built
 * byte-wise (count@2 off@4 seg@6 LBA@8), int86x, CHS fallback. */
static unsigned char dap[16];
static int lba_ext_ok = -1;
static u8 ahval;

static int has_lba_ext(void)
{
    union REGS r;
    if (lba_ext_ok >= 0) return lba_ext_ok;
    r.x.ax = 0x4100;
    r.x.bx = 0x55AA;
    r.h.dl = (unsigned char)disk;
    int86(0x13, &r, &r);
    lba_ext_ok = (!r.x.cflag && r.x.bx == 0xAA55) ? 1 : 0;
    return lba_ext_ok;
}

static unsigned chs_spt = 0, chs_heads = 0;
static void get_chs(void)
{
    union REGS r;
    if (chs_spt) return;
    r.h.ah = 0x08;
    r.h.dl = (unsigned char)disk;
    int86(0x13, &r, &r);
    chs_spt   = r.x.cx & 0x3F;
    chs_heads = r.h.dh + 1u;
}

/* one transfer, <=127 sectors, buffer seg:off given explicitly */
static int raw_io1(u64 lba, u16 n, unsigned seg, unsigned off, int write)
{
    union REGS r; struct SREGS s;
    segread(&s);
    if (has_lba_ext()) {
        u32 lo = (u32)lba, hi = (u32)(lba >> 32);
        dap[0] = 0x10; dap[1] = 0;
        dap[2] = (unsigned char)n;  dap[3] = (unsigned char)(n >> 8);
        dap[4] = (unsigned char)off; dap[5] = (unsigned char)(off >> 8);
        dap[6] = (unsigned char)seg; dap[7] = (unsigned char)(seg >> 8);
        dap[8]  = (unsigned char)lo;  dap[9]  = (unsigned char)(lo >> 8);
        dap[10] = (unsigned char)(lo >> 16); dap[11] = (unsigned char)(lo >> 24);
        dap[12] = (unsigned char)hi; dap[13] = (unsigned char)(hi >> 8);
        dap[14] = (unsigned char)(hi >> 16); dap[15] = (unsigned char)(hi >> 24);
        s.ds   = FP_SEG((void __far *)dap);   /* DS:SI -> DAP */
        r.x.si = FP_OFF((void __far *)dap);
        r.x.ax = write ? 0x4300 : 0x4200;
        r.x.cx = 1;                           /* one packet */
        r.h.dl = (unsigned char)disk;
        int86x(0x13, &r, &r, &s);
        ahval = r.h.ah;
        return r.x.cflag ? -1 : 0;
    } else {
        unsigned long tmp, cyl;
        unsigned sect, head;
        get_chs();
        if (!chs_spt || !chs_heads) return -1;
        sect = (unsigned)(lba % chs_spt) + 1u;
        tmp  = (unsigned long)(lba / chs_spt);
        head = (unsigned)(tmp % chs_heads);
        cyl  = tmp / chs_heads;
        if (cyl > 1023UL) return -1;          /* unreachable by CHS */
        r.h.ah = write ? 0x03 : 0x02;
        r.h.al = (unsigned char)n;
        r.h.ch = (unsigned char)cyl;
        r.h.cl = (unsigned char)(((cyl >> 2) & 0xC0) | (sect & 0x3F));
        r.h.dh = (unsigned char)head;
        r.h.dl = (unsigned char)disk;
        s.es   = seg;
        r.x.bx = off;
        int86x(0x13, &r, &r, &s);
        ahval = r.h.ah;
        return r.x.cflag ? -1 : 0;
    }
}

/* chunk so no call crosses a 64 KiB physical boundary or >127 sectors */
static int raw_io(u64 lba, u16 nsect, void *buf, int write)
{
    u8 __far *p = (u8 __far *)buf;
    u32 left = nsect;
    while (left) {
        unsigned off = FP_OFF(p), seg = FP_SEG(p);
        u32 room = 0x10000ul - (u32)off;
        u32 n = left;
        if (n * SECT > room) n = room / SECT;
        if (n > 127) n = 127;
        if (!n) return -1;
        if (raw_io1(lba, (u16)n, seg, off, write)) return -1;
        lba += n; p += n * SECT; left -= n;
    }
    return 0;
}

#define read_sect(l,n,b)  raw_io((l),(u16)(n),(b),0)
#define write_sect(l,n,b) raw_io((l),(u16)(n),(b),1)

#else  /* HOST_TEST: operate on a raw whole-disk image file */

static int imgfd;
static int read_sect_(u64 lba, u32 n, void *b)
{ return pread(imgfd, b, (size_t)n*SECT, (off_t)lba*SECT) == (ssize_t)n*SECT ? 0 : -1; }
static int write_sect_(u64 lba, u32 n, void *b)
{ return pwrite(imgfd, b, (size_t)n*SECT, (off_t)lba*SECT) == (ssize_t)n*SECT ? 0 : -1; }
#define read_sect(l,n,b)  read_sect_((l),(u32)(n),(b))
#define write_sect(l,n,b) write_sect_((l),(u32)(n),(b))

#endif

/* Geometry for the $Boot BPB — same source of truth the references use:
 * FDOS fdisk (Read_Physical_Drive_Parameters, pdiskio.c: INT13h AH=08h,
 * heads=DH, spt=CL&0x3F, invalid/zero -> refuse) and MS-DOS 4.0 FORMAT
 * (v4.0/src/CMD/FORMAT: IOCTL GetDeviceParameters -> block driver BPB,
 * which for fixed disks is the BIOS translation geometry). We already
 * ask the same INT13h call for the CHS fallback path (get_chs), so reuse
 * it. Fall back to 63x255 only if the BIOS answer is unusable. */
static void bpb_geometry(unsigned *spt, unsigned *heads)
{
#ifdef HOST_TEST
    *spt = 63; *heads = 255;      /* image file: no BIOS to ask */
#else
    get_chs();
    if (chs_spt >= 1 && chs_spt <= 63 &&
        chs_heads >= 1 && chs_heads <= 255) {
        *spt = chs_spt; *heads = chs_heads;
        if (getenv("RSTDEBUG"))
            printf("BIOS geometry: %u heads x %u sectors/track\n",
                   chs_heads, chs_spt);
    } else {
        puts("warning: BIOS geometry unusable, using 255 heads x 63 sects");
        *spt = 63; *heads = 255;
    }
#endif
}

/* ------------------------------------------------------------------ */
/* little-endian helpers + runlists                                    */

static void p16(u8 *p, u16 v){ p[0]=(u8)v; p[1]=(u8)(v>>8); }
static void p32(u8 *p, u32 v){ p16(p,(u16)v); p16(p+2,(u16)(v>>16)); }
static void p64(u8 *p, u64 v){ p32(p,(u32)v); p32(p+4,(u32)(v>>32)); }
static u16 g16(const u8 *p){ return (u16)(p[0] | (p[1]<<8)); }
static u32 g32(const u8 *p){ return (u32)g16(p) | ((u32)g16(p+2)<<16); }

typedef struct { u64 lcn; u64 len; } run;

static int runlist_encode(u8 *out, const run *rl, int n)
{
    int o = 0, i, k; u64 prev = 0;
    for (i = 0; i < n; i++) {
        u64 len = rl[i].len;
        u64 delta = rl[i].lcn - prev;
        u8 lb = 1, db = 0;
        while ((((u64)1) << (lb*8)) <= len) lb++;
        if (rl[i].lcn != (u64)-1) {
            u64 m = delta;
            if (delta >> 63) m = ~delta;     /* signed delta */
            db = 1;
            while ((((u64)1) << (db*8)) <= m) db++;
        }
        out[o++] = (u8)(lb | (db << 4));
        for (k = 0; k < lb; k++) out[o++] = (u8)(len >> (k*8));
        if (rl[i].lcn != (u64)-1)
            for (k = 0; k < db; k++) out[o++] = (u8)(delta >> (k*8));
        prev = rl[i].lcn;
    }
    out[o++] = 0;
    return o;
}

/* ------------------------------------------------------------------ */
/* MFT record construction                                             */
/*
 * FILE header: 0x04 usa_off, 0x06 usa_cnt, 0x10 seq, 0x12 links,
 * 0x14 first_attr, 0x16 flags, 0x18 used, 0x1C alloc, 0x20 base_record(8),
 * 0x28 next_attr_id, 0x2C record_number, 0x30 usa[0].
 *
 * Non-resident attribute header: 0x10 lowest_vcn, 0x18 highest_vcn,
 * 0x20 runlist_off, 0x28 allocated, 0x30 real, 0x38 initialized;
 * optional name at +0x40 (nlen at +9, nameoff at +0xA = 0x40),
 * runlist right after the name, 8-aligned.
 */

static u8 *mft;
static u8 *idx;

static u8 *rec_at(int i) { return mft + (size_t)i * REC; }

static u32 attr_space(const u8 *rec)
{
    u32 o = g16(rec + 0x14);
    while (o < REC && rec[o] != 0xFF && rec[o] != 0x00) o += g32(rec + o + 4);
    return o;
}

static int attr_nr(u8 *rec, u32 type, const char *name,
                   u64 real, u64 alloc, u64 init,
                   const run *rl, int rln, u64 last_vcn)
{
    u8 *a; u32 o, voff, al;
    int nl, rlen, i;
    o = attr_space(rec);
    if (o > REC - 96) return -1;
    a = rec + o;
    nl = name ? (int)strlen(name) : 0;
    voff = 0x40u + (nl ? (u32)nl*2u + ((nl & 1) ? 2u : 0u) : 0u);
    voff = (voff + 7) & ~7u;
    memset(a, 0, 0x40);
    p32(a + 0, type);
    p32(a + 4, 0);
    a[8] = 1; a[9] = (u8)nl;
    p16(a + 0xA, 0x40);
    p16(a + 0xE, (u16)g32(rec + 0x28));
    p32(rec + 0x28, g32(rec + 0x28) + 1);
    p64(a + 0x10, 0);
    p64(a + 0x18, last_vcn);
    p16(a + 0x20, (u16)voff);
    p64(a + 0x28, alloc);
    p64(a + 0x30, real);
    p64(a + 0x38, init);
    for (i = 0; i < nl; i++) a[0x40 + i*2] = (u8)name[i];
    rlen = runlist_encode(a + voff, rl, rln);
    al = (voff + (u32)rlen + 7) & ~7u;
    p32(a + 4, al);
    return 0;
}

static int attr_r(u8 *rec, u32 type, const char *name, int indexed,
                  const u8 *val, u32 vlen)
{
    u8 *a; u32 o, voff;
    int nl, i;
    o = attr_space(rec);
    if (o > REC - 64 - vlen) return -1;
    a = rec + o;
    nl = name ? (int)strlen(name) : 0;
    voff = nl ? 0x18u + (u32)nl*2u : 0x18u;
    voff = (voff + 7) & ~7u;
    memset(a, 0, voff);
    p32(a + 0, type);
    p32(a + 4, (voff + vlen + 7) & ~7u);
    a[8] = 0; a[9] = (u8)nl;
    p16(a + 0xA, nl ? 0x18 : 0);
    p16(a + 0xE, (u16)g32(rec + 0x28));
    p32(rec + 0x28, g32(rec + 0x28) + 1);
    p32(a + 0x10, vlen);
    p16(a + 0x14, (u16)voff);
    p16(a + 0x16, indexed ? 1 : 0);
    for (i = 0; i < nl; i++) a[0x18 + i*2] = (u8)name[i];
    if (vlen) memcpy(a + voff, val, vlen);
    return 0;
}

static void rec_init(u8 *rec, u64 recnum, u16 seq, u16 flags, u16 links)
{
    (void)recnum;  /* kept for call-site clarity; base stays 0 */
    memset(rec, 0, REC);
    memcpy(rec, "FILE", 4);
    p16(rec + 4, 0x30);                /* usa offset */
    p16(rec + 6, 3);                   /* usa count (1024/512 + 1) */
    p16(rec + 0x10, seq);
    p16(rec + 0x12, links);
    p16(rec + 0x14, 0x38);             /* first attribute */
    p16(rec + 0x16, flags);
    p32(rec + 0x1C, REC);              /* allocated size */
    /* base record at 0x20 stays 0 (only extension records set it) */
    p32(rec + 0x28, 0);                /* next attribute id */
    p32(rec + 0x2C, (u32)recnum);      /* this record's number */
    rec[0x30] = 1;                     /* usa[0] fixup value */
}

static void rec_finish(u8 *rec)
{
    u32 o = attr_space(rec);
    memset(rec + o, 0xFF, 4);          /* END marker */
    p32(rec + 0x18, o + 8);            /* bytes in use: END + 8 (as reference) */
}

/* NTFS update-sequence fixups: replace last 2 bytes of each 512-byte
 * sector with usa[0], saving the originals in usa[1..]. */
static void usa_fixup(u8 *rec, int size)
{
    u16 uofs = g16(rec + 4), cnt = g16(rec + 6), fixup = g16(rec + uofs);
    u16 i;
    for (i = 1; i < cnt && (size_t)i * SECT <= (size_t)size; i++) {
        u8 *tail = rec + (size_t)i * SECT - 2;
        p16(rec + uofs + 2*i, g16(tail));
        p16(tail, fixup);
    }
}

/* ------------------------------------------------------------------ */
/* standard value blobs (from reference image)                         */

static void si_put(u8 *rec, int wide, u32 fa)
{
    u8 v[72];
    memset(v, 0, sizeof v);
    p32(v + 0x20, fa);
    if (wide) p32(v + 0x34, 0x100);    /* security_id = 256 */
    attr_r(rec, AT_STANDARD_INFORMATION, 0, 0, v, wide ? 72 : 48);
}

/* mkntfs default security descriptor (100 bytes, ACE masks 0x19f).
 * Byte-identical to the reference image. */
static const u8 sd100[100] = {
0x01,0x00,0x04,0x80,0x48,0x00,0x00,0x00,0x54,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x14,0x00,0x00,0x00,0x02,0x00,0x34,0x00,0x02,0x00,0x00,0x00,0x00,0x00,0x14,0x00,
0x9f,0x01,0x12,0x00,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x05,0x12,0x00,0x00,0x00,
0x00,0x00,0x18,0x00,0x9f,0x01,0x12,0x00,0x01,0x02,0x00,0x00,0x00,0x00,0x00,0x05,
0x20,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x05,
0x12,0x00,0x00,0x00,0x01,0x02,0x00,0x00,0x00,0x00,0x00,0x05,0x20,0x00,0x00,0x00,
0x20,0x00,0x00};

static u8 fnval[200];

/* FILE_NAME value (mkntfs/ntfs-3g layout): name length at +0x40,
 * namespace at +0x41 (3 = POSIX, as the reference image has), name at +0x42 */
static u32 fn_build(u8 *v, u64 parent, u64 pseq, u64 alloc, u64 real,
                    u32 fa, const char *name)
{
    u32 nl = (u32)strlen(name), i;
    memset(v, 0, 0x42);
    p64(v + 0, parent | (pseq << 48));
    p64(v + 0x28, alloc);
    p64(v + 0x30, real);
    p32(v + 0x38, fa);
    v[0x40] = (u8)nl;
    v[0x41] = 3;
    for (i = 0; i < nl; i++) p16(v + 0x42 + i*2, (u16)name[i]);
    return 0x42 + nl*2;
}

/* root INDEX_ROOT value, 56 bytes: INDEX_HEADER (16) + one NODE entry (24)
 * + 16 bytes slack.  INDEX_HEADER{entries_off=0x10 (rel. header), ilen=40,
 * alen=40, flags=INDEX_ROOT_HAS_VCN(1)}; entry{elen=0x18, klen=0,
 * flags=SUBNODE|END(3), vcn=0}. */
static const u8 iroot56[56] = {
0x30,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x10,0x00,0x00,0x01,0x00,0x00,0x00,
0x10,0x00,0x00,0x00,0x28,0x00,0x00,0x00,0x28,0x00,0x00,0x00,0x01,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x00,0x00,0x00,0x03,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};

/* ------------------------------------------------------------------ */
/* index entries (root directory)                                      */

typedef struct { u64 ref; u8 fn[200]; u32 fnlen; } ient;
static ient ents[16];
static int nents;

/* NTFS filename collation for our all-'$'/ASCII system set is plain
 * ASCII order after upcasing: '$'(0x24) < '.'(0x2E). Entries are added
 * pre-sorted; idx_emit only lays them out. */
static void idx_add(u64 recnum, u16 seq, u64 alloc, u64 real,
                    u32 fa, const char *name)
{
    ient *e = &ents[nents++];
    e->ref = recnum | ((u64)seq << 48);
    e->fnlen = fn_build(e->fn, R_ROOT, 5, alloc, real, fa, name);
}

static int idx_emit(u8 *out, int size)
{
    int off = 0x40, start = off, i;
    for (i = 0; i < nents; i++) {
        u32 kl = (ents[i].fnlen + 7) & ~7u;
        u32 el = 0x10 + kl;
        if (off + (int)el > size - 16) return -1;
        p64(out + off + 0, ents[i].ref);
        p16(out + off + 8, (u16)el);
        p16(out + off + 0xA, (u16)ents[i].fnlen);
        p16(out + off + 0xC, 0);
        memcpy(out + off + 0x10, ents[i].fn, ents[i].fnlen);
        off += (int)el;
    }
    p64(out + off + 0, 0); p16(out + off + 8, 0x10);
    p16(out + off + 0xA, 0); p16(out + off + 0xC, 2);
    off += 0x10;
    return off - start;
}

/* ------------------------------------------------------------------ */
/* layout globals                                                      */

static u64 nr_clus, mid_lcn, log_clus, mft_clus;
static u64 bmp_lcn, bmp_clus, upc_lcn, i30_lcn, ad_lcn, sds_lcn;
static u64 vol_serial;
static char volname[33];

static u64 mft_real (void) { return (u64)NREC * REC; }
static u64 log_bytes(void) { return log_clus << 12; }
static u64 bmp_bytes(void) { return (nr_clus + 7) / 8; }

/* is cluster c occupied by a system structure? (pure function: lets the
 * cluster bitmap and $UpCase be streamed without holding them in RAM) */
static int in_used(u64 c)
{
    if (c <= 2) return 1;              /* $Boot (0-1) + MFT bitmap (2) */
    if (c == 3) return 0;              /* mkntfs leaves this free */
    if (c < 4 + mft_clus) return 1;    /* $MFT */
    if (c == i30_lcn || c == ad_lcn) return 1;
    if (c >= bmp_lcn && c < bmp_lcn + bmp_clus) return 1;
    if (c >= upc_lcn && c < upc_lcn + 32) return 1;
    if (c >= sds_lcn && c < sds_lcn + 65) return 1;   /* $Secure $SDS */
    if (c == mid_lcn) return 1;        /* $MFTMirr */
    if (c >= mid_lcn + 1 && c < mid_lcn + 1 + log_clus) return 1;
    /* backup $Boot lives in the final sector, outside the cluster map */
    return 0;
}

/* ------------------------------------------------------------------ */
/* build                                                               */

static int build(void)
{
    u8 *r; run rl[2];

    mft = malloc((size_t)NREC * REC);
    idx = malloc(INDX_BLK);
    if (!mft || !idx) { puts("out of memory"); return -1; }
    memset(mft, 0, (size_t)NREC * REC);
    memset(idx, 0, INDX_BLK);

    /* R0 $MFT: SI FN DATA BITMAP (attrs in ascending type order) */
    r = rec_at(R_MFT); rec_init(r, R_MFT, 1, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5,
             mft_clus << 12, mft_real(), 0x6, "$MFT"));
    rl[0].lcn = 4; rl[0].len = mft_clus; /* MFT at LCN 4 */
    attr_nr(r, AT_DATA, 0, mft_real(), mft_clus << 12, mft_clus << 12,
            rl, 1, mft_clus - 1);
    rl[0].lcn = 2; rl[0].len = 1;
    attr_nr(r, AT_BITMAP, 0, 8, CLUSZ, CLUSZ, rl, 1, 0);
    rec_finish(r);

    /* R1 $MFTMirr: SI FN DATA */
    r = rec_at(R_MFTMIRR); rec_init(r, R_MFTMIRR, 1, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 4 * REC,
             4 * REC, 0x6, "$MFTMirr"));
    rl[0].lcn = mid_lcn; rl[0].len = 1;
    attr_nr(r, AT_DATA, 0, 4 * REC, 4 * REC, 4 * REC, rl, 1, 0);
    rec_finish(r);

    /* R2 $LogFile: SI FN DATA */
    r = rec_at(R_LOGFILE); rec_init(r, R_LOGFILE, 2, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, log_bytes(),
             log_bytes(), 0x6, "$LogFile"));
    rl[0].lcn = mid_lcn + 1; rl[0].len = log_clus;
    attr_nr(r, AT_DATA, 0, log_bytes(), log_bytes(), log_bytes(),
            rl, 1, log_clus - 1);
    rec_finish(r);

    /* R3 $Volume: SI FN SD VOLINF DATA VOLNAME */
    r = rec_at(R_VOLUME); rec_init(r, R_VOLUME, 3, 1, 1);
    si_put(r, 0, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0, 0,
             0x6, "$Volume"));
    attr_r(r, AT_SECURITY_DESCRIPTOR, 0, 0, sd100, 100);
    { u8 vn[64]; u32 n = (u32)strlen(volname), i;
      memset(vn, 0, sizeof vn);
      for (i = 0; i < n; i++) p16(vn + i*2, (u16)volname[i]);
      attr_r(r, AT_VOLUME_NAME, 0, 0, vn, n*2); }
    { u8 vi[12]; memset(vi, 0, 12); vi[8] = 3; vi[9] = 1;
      attr_r(r, AT_VOLUME_INFORMATION, 0, 0, vi, 12); }
    attr_r(r, AT_DATA, 0, 0, (const u8*)"", 0);
    rec_finish(r);

    /* R4 $AttrDef: SI FN SD DATA */
    r = rec_at(R_ATTRDEF); rec_init(r, R_ATTRDEF, 4, 1, 1);
    si_put(r, 0, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, CLUSZ, 2560,
             0x6, "$AttrDef"));
    attr_r(r, AT_SECURITY_DESCRIPTOR, 0, 0, sd100, 100);
    rl[0].lcn = ad_lcn; rl[0].len = 1;
    attr_nr(r, AT_DATA, 0, 2560, CLUSZ, CLUSZ, rl, 1, 0);
    rec_finish(r);

    /* R5 root: SI FN SD INDEX_ROOT INDEX_ALLOCATION BITMAP */
    r = rec_at(R_ROOT); rec_init(r, R_ROOT, 5, 3, 1);
    si_put(r, 0, 0x26);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0, 0,
             0x10000006u, "."));
    attr_r(r, AT_SECURITY_DESCRIPTOR, 0, 0, sd100, 100);
    attr_r(r, AT_INDEX_ROOT, "$I30", 0, iroot56, 56);
    rl[0].lcn = i30_lcn; rl[0].len = 1;
    attr_nr(r, AT_INDEX_ALLOCATION, "$I30", INDX_BLK, INDX_BLK, INDX_BLK,
            rl, 1, 0);
    { u8 bm8[8] = {1,0,0,0,0,0,0,0};
      attr_r(r, AT_BITMAP, "$I30", 0, bm8, 8); }
    rec_finish(r);

    /* R6 $Bitmap: SI FN DATA */
    r = rec_at(R_BITMAP); rec_init(r, R_BITMAP, 6, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, bmp_clus << 12,
             bmp_bytes(), 0x6, "$Bitmap"));
    rl[0].lcn = bmp_lcn; rl[0].len = bmp_clus;
    attr_nr(r, AT_DATA, 0, bmp_bytes(), bmp_clus << 12,
            bmp_clus << 12, rl, 1, bmp_clus - 1);
    rec_finish(r);

    /* R7 $Boot: SI FN SD DATA (8192 B / 2 clusters, per reference) */
    r = rec_at(R_BOOT); rec_init(r, R_BOOT, 7, 1, 1);
    si_put(r, 0, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 8192, 8192,
             0x6, "$Boot"));
    attr_r(r, AT_SECURITY_DESCRIPTOR, 0, 0, sd100, 100);
    rl[0].lcn = 0; rl[0].len = 2;
    attr_nr(r, AT_DATA, 0, 8192, 8192, 8192, rl, 1, 1);
    rec_finish(r);

    /* R8 $BadClus: SI FN DATA($Bad) DATA("") */
    r = rec_at(R_BADCLUS); rec_init(r, R_BADCLUS, 8, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0, 0,
             0x6, "$BadClus"));
    rl[0].lcn = (u64)-1; rl[0].len = nr_clus;
    attr_nr(r, AT_DATA, "$Bad", nr_clus << 12, nr_clus << 12, 0,
            rl, 1, nr_clus - 1);
    attr_r(r, AT_DATA, 0, 0, (const u8*)"", 0);
    rec_finish(r);

    /* R9 $Secure: SI FN DATA($SDS) IR($SDH) IR($SII) — attribute values
     * verbatim from the reference volume (secure_gen.h). No INDEX_ALLOCATION:
     * all entries fit in the roots (mkntfs/XP do the same). */
    r = rec_at(R_SECURE); rec_init(r, R_SECURE, 9, 9, 1);
    attr_r(r, AT_STANDARD_INFORMATION, 0, 0, SECURE_SI, sizeof SECURE_SI);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0, 0,
             0x20000006u, "$Secure"));
    rl[0].lcn = sds_lcn; rl[0].len = 65;
    attr_nr(r, AT_DATA, "$SDS", 262396, 266240, 262396, rl, 1, 64);
    attr_r(r, AT_INDEX_ROOT, "$SDH", 0, IR_SDH_VAL, sizeof IR_SDH_VAL);
    attr_r(r, AT_INDEX_ROOT, "$SII", 0, IR_SII_VAL, sizeof IR_SII_VAL);
    rec_finish(r);

    /* R10 $UpCase: SI FN DATA */
    r = rec_at(R_UPCASE); rec_init(r, R_UPCASE, 10, 1, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0x10000*2,
             0x10000*2, 0x6, "$UpCase"));
    rl[0].lcn = upc_lcn; rl[0].len = 32;
    attr_nr(r, AT_DATA, 0, 0x10000*2, 0x10000*2, 0x10000*2, rl, 1, 31);
    rec_finish(r);

    /* R11 $Extend: SI FN INDEX_ROOT(empty) */
    r = rec_at(R_EXTEND); rec_init(r, R_EXTEND, 11, 3, 1);
    si_put(r, 1, 0x6);
    attr_r(r, AT_FILE_NAME, 0, 1, fnval, fn_build(fnval, R_ROOT, 5, 0, 0,
             0x10000006u, "$Extend"));
    { u8 ir[48]; memset(ir, 0, 48);
      p32(ir + 0, AT_FILE_NAME); p32(ir + 4, 1);        /* type, collation */
      p32(ir + 8, INDX_BLK); ir[0xC] = 1;               /* blk size, clps */
      p32(ir + 0x10, 0x10); p32(ir + 0x14, 0x20);       /* IHDR: ent_off, ilen */
      p32(ir + 0x18, 0x20); p16(ir + 0x1C, 1);          /* alen, is_leaf */
      p16(ir + 0x20 + 8, 0x10); p16(ir + 0x20 + 0xC, 2);/* END entry */
      attr_r(r, AT_INDEX_ROOT, "$I30", 0, ir, 48); }
    rec_finish(r);

    /* records 9, 12..26 stay zeroed: no FILE signature = free record */

    /* root index entries, NTFS collation order ($ < .) */
    nents = 0;
    idx_add(R_ATTRDEF, 4, CLUSZ, 2560, 0x6, "$AttrDef");
    idx_add(R_BADCLUS, 8, 0, 0, 0x6, "$BadClus");
    idx_add(R_BITMAP, 6, bmp_clus << 12, bmp_bytes(), 0x6, "$Bitmap");
    idx_add(R_BOOT, 7, 8192, 8192, 0x6, "$Boot");
    idx_add(R_EXTEND, 11, 0, 0, 0x10000006u, "$Extend");
    idx_add(R_LOGFILE, 2, log_bytes(), log_bytes(), 0x6, "$LogFile");
    idx_add(R_MFT, 1, mft_clus << 12, mft_real(), 0x6, "$MFT");
    idx_add(R_MFTMIRR, 1, REC, REC, 0x6, "$MFTMirr");
    idx_add(R_SECURE, 9, 0, 0, 0x20000006u, "$Secure");
    idx_add(R_UPCASE, 10, 0x10000*2, 0x10000*2, 0x6, "$UpCase");
    idx_add(R_VOLUME, 3, 0, 0, 0x6, "$Volume");
    idx_add(R_ROOT, 5, 0, 0, 0x10000006u, ".");

    memcpy(idx, "INDX", 4);
    p16(idx + 4, 0x28); p16(idx + 6, 9);       /* usa @0x28, 9 entries */
    p16(idx + 0x28, 1);                          /* usa[0] fixup value */
    p64(idx + 8, 0);  p64(idx + 0x10, 0);      /* lsn, vcn */
    p16(idx + 0x18, 0x28);                     /* entries off, rel. to IHDR */
    { int ilen = idx_emit(idx, INDX_BLK);
      if (ilen < 0) { puts("index overflow"); return -1; }
      p32(idx + 0x1C, (u32)ilen + 0x28);         /* index length (rel. IHDR) */
      p32(idx + 0x20, INDX_BLK - 0x18);        /* allocated */
      p16(idx + 0x24, 0); }                    /* flags */

    /* update-sequence fixups */
    { int i; for (i = 0; i < NREC; i++) usa_fixup(rec_at(i), REC); }
    usa_fixup(idx, INDX_BLK);
    return 0;
}

/* ------------------------------------------------------------------ */
/* boot sector (offsets per reference image / ntfs boot_sector struct)  */

static void write_boot_sector(u8 *bs)
{
    memset(bs, 0, SECT);
    bs[0] = 0xEB; bs[1] = 0x52; bs[2] = 0x90;  /* jmp short; nop */
    memcpy(bs + 0x03, "NTFS    ", 8);
    p16(bs + 0x0B, SECT);                      /* bytes per sector */
    bs[0x0D] = CSEC;                           /* sectors per cluster */
    p16(bs + 0x0E, 0);                         /* reserved sectors */
    bs[0x10] = 0;                              /* fats */
    p16(bs + 0x11, 0);                         /* root entries */
    p16(bs + 0x13, 0);                         /* small sectors */
    bs[0x15] = 0xF8;                           /* media */
    p16(bs + 0x16, 0);                         /* sectors per fat */
    /* CHS geometry the XP PBR stage-1 loader divides by (LBA->CHS of
     * stage-2 sectors). MUST equal what the BIOS reports (INT13h AH=08h):
     * stage-1 computes CHS from these BPB fields, then the BIOS translates
     * that CHS back to an LBA using its own geometry — they only agree if
     * the two match. Never hardcode: SeaBIOS for example reports 16
     * heads for a 100 MB disk, 128 for a 2 GiB disk, 255 only above
     * ~8.4 GB; real BIOSes vary by model and translation
     * setting. Zero here = INT0 crash at boot (hang after "Booting from
     * Hard Disk"). */
    {
        unsigned gspt, gheads;
        bpb_geometry(&gspt, &gheads);
        p16(bs + 0x18, (u16)gspt);              /* sectors per track */
        p16(bs + 0x1A, (u16)gheads);            /* heads */
    }
    p32(bs + 0x1C, (u32)part_start);           /* hidden sectors */
    p32(bs + 0x20, 0);                         /* large sectors */
    bs[0x24] = (u8)(disk & 0xFF) | 0x80;       /* physical drive */
    bs[0x25] = 0;                              /* current head */
    bs[0x26] = 0x80;                           /* extended boot signature */
    bs[0x27] = 0;
    p64(bs + 0x28, part_sect - 1);             /* number of sectors */
    p64(bs + 0x30, 4);                         /* $MFT LCN */
    p64(bs + 0x38, mid_lcn);                   /* $MFTMirr LCN */
    bs[0x40] = (u8)-10;                        /* clusters/record: 2^10 B */
    bs[0x44] = 1;                              /* clusters/index block */
    p64(bs + 0x48, vol_serial);                /* volume serial (u64) */
    p32(bs + 0x50, 0);                         /* checksum (mkntfs: 0) */
    /* real XP NTLDR bootstrap: without this the volume boots to a hung
     * zero-code region (and a mkntfs-formatted ref volume is no oracle —
     * mkntfs writes a non-boot placeholder here; see boot_gen.h) */
    memcpy(bs + 0x54, xp_boot_code, sizeof(xp_boot_code));
    bs[0x1FE] = 0x55; bs[0x1FF] = 0xAA;
}

/* ------------------------------------------------------------------ */
/* write everything                                                    */

static int write_all(void)
{
    u8 *buf = malloc(64 * SECT);
    u8 bs[SECT];
    u64 c; int s, i;
    if (!buf) { puts("out of memory"); return -1; }

    write_boot_sector(bs);
    if (write_sect(part_start + 0, 1, bs)) goto werr;
    /* $Boot stage-2 (XP bootstrap reads 16 sectors and enters at 0x26a;
     * sectors 1-7 carry the loader chain — zero here means exception 6) */
    if (write_sect(part_start + 1, 7, xp_boot_stage2)) goto werr;
    /* $Boot cluster 1 (sectors 8-15): part of the 8192-byte $Boot file */
    memset(buf, 0, 8 * SECT);
    if (write_sect(part_start + 8, 8, buf)) goto werr;

    /* zero-fill near the volume start only (kills stale signatures).
     * mkntfs zeroes the whole volume, but at DOS PIO speeds (~0.35 MB/s)
     * that is hours on an 8 GB+ target and chkdsk never reads free
     * clusters anyway. 2 MiB is enough to clobber any old boot/backup
     * signatures that could confuse Windows disk management. */
    memset(buf, 0, 64 * SECT);
    { u64 zf = nr_clus; if (zf > 512) zf = 512;
      for (c = 2; c < zf; c += 8) {
        u64 n = zf - c; if (n > 8) n = 8;
        if (write_sect(part_start + c * CSEC, n * CSEC, buf)) goto werr;
      } }
    /* backup $Boot: NTFS convention is the very last sector of the
     * partition (which the cluster map excludes; nr_clus = (sect-1)/spc) */
    if (write_sect(part_start + part_sect - 1, 1, bs)) goto werr;

    /* $MFT cluster bitmap at LCN 2: records 0..8, 10, 11 in use */
    memset(buf, 0, CLUSZ);
    for (i = 0; i <= 8; i++) buf[i >> 3] |= (u8)(1u << (i & 7));
    buf[10 >> 3] |= 1u << (10 & 7);
    buf[11 >> 3] |= 1u << (11 & 7);
    if (write_sect(part_start + 2 * CSEC, CSEC, buf)) goto werr;

    /* $MFT image at LCN 4 (streamed; image is NREC*REC bytes) */
    for (c = 0; c < mft_clus; c++) {
        for (s = 0; s < (int)CSEC; s++) {
            u64 ro = (c << 12) + (u64)s * SECT;
            if (ro < (u64)NREC * REC) memcpy(buf + s * SECT, mft + ro, SECT);
            else                      memset(buf + s * SECT, 0, SECT);
        }
        if (write_sect(part_start + (4 + c) * CSEC, CSEC, buf)) goto werr;
    }

    /* $MFTMirr: first 4 records */
    memset(buf, 0, CLUSZ);
    memcpy(buf, mft, 4 * REC);
    if (write_sect(part_start + mid_lcn * CSEC, CSEC, buf)) goto werr;

    /* $Bitmap: streamed from in_used() */
    for (c = 0; c < bmp_clus; c++) {
        u64 k;
        memset(buf, 0, CLUSZ);
        for (k = 0; k < (u64)CLUSZ * 8; k++) {
            u64 cl = (c << 12) + k;
            if (cl < nr_clus && in_used(cl))
                buf[k >> 3] |= (u8)(1u << (k & 7));
        }
        if (write_sect(part_start + (bmp_lcn + c) * CSEC, CSEC, buf)) goto werr;
    }

    /* $UpCase: streamed. Identity table with ASCII a-z -> A-Z, which is
     * correct for the ASCII system names and for anything the DOS tools
     * create; full Unicode casing is not needed for restore. */
    for (c = 0; c < 32; c++) {
        for (i = 0; i < 2048; i++) {
            u32 v = (u32)c * 2048u + (u32)i;
            if (v >= 'a' && v <= 'z') v -= 32;
            p16(buf + i*2, (u16)v);
        }
        if (write_sect(part_start + (upc_lcn + c) * CSEC, CSEC, buf)) goto werr;
    }

    /* $AttrDef */
    memset(buf, 0, CLUSZ);
    memcpy(buf, attrdef_ntfs3x, 2560);
    if (write_sect(part_start + ad_lcn * CSEC, CSEC, buf)) goto werr;

    /* $Secure $SDS stream: reference head at 0 and duplicated at 0x40000
     * (Windows cache-manager rule), zeros in between; 65 clusters alloc'd. */
    for (c = 0; c < 65; c++) {
        u64 base = (u64)c * CLUSZ, at;
        memset(buf, 0, CLUSZ);
        for (at = 0; at < 0x40001; at += 0x40000) {
            u64 lo = at, hi = at + sizeof SDS_HEAD;
            if (hi <= base || lo >= base + CLUSZ) continue;
            if (lo < base) lo = base;
            if (hi > base + CLUSZ) hi = base + CLUSZ;
            memcpy(buf + (lo - base), SDS_HEAD + (lo - at), (size_t)(hi - lo));
        }
        if (write_sect(part_start + (sds_lcn + c) * CSEC, CSEC, buf)) goto werr;
    }

    /* root $I30 */
    memcpy(buf, idx, INDX_BLK);
    if (write_sect(part_start + i30_lcn * CSEC, CSEC, buf)) goto werr;

    free(buf);
    return 0;
werr:
    puts("write error");
    free(buf);
    return -1;
}

/* ------------------------------------------------------------------ */

static void usage(void)
{
    puts("usage: MKENTFS <disk> <part> [label] [/F]");
    puts("  disk: 80=first hard disk (hex), part: 1-4");
    puts("  label: volume label up to 32 chars (default RESTORE)");
    puts("  /F: force this partition active (clear others) and");
    puts("      overwrite existing MBR boot code with SVRP loader");
}

/* Make the freshly formatted partition bootable (same base policy as
 * the restorer's mbr_finalize, srx7/restorer): fill in only missing
 * pieces, never replace existing work. The image-free flow here is
 * FDISK -> MKENTFS, and FDISK (or a table-only partitioner) may leave a
 * zeroed boot-code area, no disk signature and no active partition —
 * the XP $Boot written by build() is then unreachable. Additionally the
 * type byte is forced to 07: we just wrote NTFS into this partition, so
 * a stale 0C/06 from a previous format would mislead every OS.
 *
 * force=1 (/F) flips the two conservative rules for the final boot
 * chain, where the restored/formatted volume must become THE default
 * boot target: SVRP boot code replaces whatever loader is in the MBR
 * (GRUB, an old NTLDR-era MBR, junk), and the target takes the active
 * flag from any other partition. The disk signature is still only
 * filled when absent — partition tooling and restored images may key
 * off it, and nothing bootable depends on replacing it.
 * Non-fatal: the volume itself is already created. */
static void mbr_finalize(u8 *mbr, int pno, int force)
{
    u8 *e = mbr + 0x1BE + 16 * (pno - 1);
    int i, any_active = 0, dirty = 0;

    for (i = 0; i < 0x1B8 && !mbr[i]; i++)
        ;
    if (force || i == 0x1B8) {  /* no boot code at all (or told to): ours */
        memcpy(mbr, svrp_mbr, SVRP_MBR_LEN);
        memset(mbr + SVRP_MBR_LEN, 0, 0x1B8 - SVRP_MBR_LEN);
        dirty = 1;
        puts(force && i != 0x1B8 ? "MBR: SVRP boot code (overwrote existing)"
                                 : "MBR: installed SVRP boot code");
    }
    if (!mbr[0x1B8] && !mbr[0x1B9] && !mbr[0x1BA] && !mbr[0x1BB]) {
        memcpy(mbr + 0x1B8, "SVRP", 4);
        dirty = 1;
    }
    if (e[4] != 0x07) {         /* partition content is NTFS now */
        e[4] = 0x07;
        dirty = 1;
    }
    if (force) {                /* we are the default boot target */
        for (i = 0; i < 4; i++)
            if (i != pno - 1 && mbr[0x1BE + i * 16] == 0x80) {
                mbr[0x1BE + i * 16] = 0x00;
                dirty = 1;
            }
        if (e[0] != 0x80) {
            e[0] = 0x80;
            dirty = 1;
            puts("MBR: forced active (other partitions cleared)");
        }
    } else {
        for (i = 0; i < 4; i++)
            if (mbr[0x1BE + i * 16] == 0x80) any_active = 1;
        if (!any_active && e[4]) { /* mark ours active only if none is */
            e[0] = 0x80;
            dirty = 1;
            puts("MBR: partition marked active");
        }
    }
    if (dirty) {
        if (write_sect(0, 1, mbr) != 0) puts("MBR: update FAILED");
        else puts("MBR: made bootable");
    }
}

int main(int argc, char **argv)
{
    int pno, force = 0, label_taken = 0, a;
    u8 mbr[SECT];
    u8 *e;

    if (argc < 3) { usage(); return 1; }
#ifdef HOST_TEST
    imgfd = open(argv[1], O_RDWR | O_CREAT, 0644);
    if (imgfd < 0) { puts("cannot open image"); return 1; }
    pno = atoi(argv[2]);
    disk = 0x80;
#else
    disk = (u32)strtoul(argv[1], 0, 16);
    pno  = atoi(argv[2]);
#endif
    if (pno < 1 || pno > 4) { puts("bad partition number"); return 1; }
    for (a = 3; a < argc; a++) {   /* label and /F in any order */
        if (strcmp(argv[a], "/F") == 0 || strcmp(argv[a], "/f") == 0)
            force = 1;
        else if (!label_taken) {
            strncpy(volname, argv[a], 32); volname[32] = 0; label_taken = 1;
        }
    }
    if (!label_taken) strcpy(volname, "RESTORE");

    if (read_sect(0, 1, mbr)) {
#ifdef HOST_TEST
        puts("cannot read MBR");
#else
        printf("cannot read MBR (int13 err %02X)\n", (unsigned)ahval);
#endif
        return 1;
    }
    if (mbr[0x1FE] != 0x55 || mbr[0x1FF] != 0xAA) { puts("no MBR signature"); return 1; }
    e = mbr + 0x1BE + 16 * (pno - 1);
    if (e[4] != 0x07) puts("warning: partition type is not 07 (NTFS)");
    part_start = g32(e + 8);
    part_sect  = g32(e + 12);
    if (part_sect < 32768) { puts("partition too small (<16MB)"); return 1; }

    /* layout (mkntfs: volume excludes the final sector; nr_clusters =
     * (part_sect-1)/8; MFT at 4, mirror at half, log right after) */
    nr_clus  = (part_sect - 1) >> CSHIFT;
    mid_lcn  = nr_clus / 2;
    { u64 vol_bytes = nr_clus << 12;
      /* NOTE: OW 16-bit 'unsigned' is 16 bits — all shift literals must
       * be unsigned long (u32) or the shifts are UB-zero. */
      if (vol_bytes < (2ul << 20))          log_clus = (256ul << 10) >> 12;
      else if (vol_bytes < (4ul << 20))    log_clus = (512ul << 10) >> 12;
      else if (vol_bytes <= (200ul << 20)) log_clus = (2ul << 20) >> 12;
      else if (vol_bytes >= (12ull << 30)) log_clus = (64ul << 20) >> 12;
      else { log_clus = vol_bytes / 200 >> 12; if (log_clus < 32) log_clus = 32; } }
    mft_clus = (NREC * REC + CLUSZ - 1) >> 12;
    i30_lcn  = 4 + mft_clus;
    ad_lcn   = i30_lcn + 1;
    bmp_clus = (bmp_bytes() + CLUSZ - 1) >> 12;
    bmp_lcn  = ad_lcn + 1;
    upc_lcn  = bmp_lcn + bmp_clus;
    sds_lcn  = upc_lcn + 32;
    if (sds_lcn + 65 >= mid_lcn) { puts("partition too small for layout"); return 1; }

#ifndef HOST_TEST
    { union REGS tr; tr.x.ax = 0; int86(0x1A, &tr, &tr);
      vol_serial = ((u64)tr.h.ch | ((u64)tr.h.cl << 8) | ((u64)tr.h.dh << 16))
                   * 2654435761u + 0x51ed2701ull; }
#else
    vol_serial = 0x245088983f0cbf84ull;
#endif

    if (build()) return 1;
    if (write_all()) return 1;
    mbr_finalize(mbr, pno, force);

    printf("NTFS created: %lu clusters (%lu MB), MFT at 4, mirror at %lu\n",
           (unsigned long)nr_clus,
           (unsigned long)((nr_clus << 12) >> 20),
           (unsigned long)mid_lcn);
    return 0;
}
