/*
 * restorer_core.c — lock-free TCJN/BLITTER section restorer (portable core)
 *
 * Implements RESTORER_REPLACEMENT_SPEC.md §6:
 *   1. parse args            2. resolve target partition via MBR
 *   3. TCJN header walk      4. streaming zlib inflate across split parts
 *   5. metadata skip + flat sector writes (RMW of the truncated tail sector)
 *
 * Verified format facts (PCG-SRX7 media, 2026-11-25):
 *   - every part carries a 0x200-byte TCJN header; the first part's payload
 *     starts with a 'ZLIB' tag, continuations are raw stream continuation
 *     (we check for the tag on every part rather than assume).
 *   - +0x0c = cumulative payload byte offset of this part in the section.
 *   - parts chain .IMG -> .I01 -> .I02 ...
 *   - the decompressed metadata region is VARIABLE length: 0x42e when the
 *     BioslockID field is present (locked C: image), 0x40c when absent
 *     (unlocked D: image). We locate the image start by scanning for a
 *     valid FAT boot sector instead of hard-coding 0x42e.
 *   - the final sector of the image is TRUNCATED in the stream; we
 *     read-modify-write it so the disk's remaining bytes are preserved.
 *
 * No model/BIOS lock check of any kind is performed.
 */
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include "restorer.h"
#include "vendor/miniz_tinfl.h"
#include "mbr_gen.h"        /* svrp_mbr[]: original MBR loader (mbr/svrpmbr.S) */

#define TCJN_HDR_SIZE   0x200
#ifdef _M_I86
/* 16-bit real-mode build: every array/sum must stay < 64 KiB. Smaller input
 * and stage batches (more INT13 calls, same output bytes). */
#define IN_BUF_SIZE     16384   /* 32K chunks stall 16-bit tinfl (consumed=98, out=0); keep 16K */
#else
#define IN_BUF_SIZE     65536
#endif
#define BOOTWIN_SIZE    4096
#define MAX_PARTS       99

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static unsigned long rd32(const unsigned char *p)
{
    /* MUST compute in 32 bits: on a 16-bit target `unsigned` is 16 bits and
     * the << 16/<< 24 terms vanish (silently truncating LBAs/cluster numbers). */
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) |
           ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}
static unsigned rd16(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

/* ------------------------------------------------------------------ */
/* Blitter.lng message catalog (spec §6.1)                             */
/* ------------------------------------------------------------------ */

#define LNG_MAX       200
#define LNG_RAW_SIZE  8192

static char lng_raw[LNG_RAW_SIZE];       /* file text, line terminators -> NUL */
static int lng_id[LNG_MAX];
static unsigned short lng_off[LNG_MAX];
static int lng_n;

/*
 * Parse the catalog: `<number>,<text>` lines, ';' comment lines, CRLF.
 * Raw bytes are kept (codepage is whatever Blitter.lng carries; the DOS
 * console renders it). Returns number of entries loaded.
 */
static int lng_parse(const rt_api *api, const char *path)
{
    void *fh = api->fopen_(path);
    unsigned total, i, start;
    if (!fh)
        return 0;
    total = 0;
    while (total < LNG_RAW_SIZE - 2) {
        unsigned n = api->fread_(fh, lng_raw + total, LNG_RAW_SIZE - 2 - total);
        if (!n) break;
        total += n;
    }
    api->fclose_(fh);
    lng_raw[total] = '\0';
    lng_raw[total + 1] = '\0';
    for (i = 0; i < total; i++)
        if (lng_raw[i] == '\r' || lng_raw[i] == '\n')
            lng_raw[i] = '\0';
    lng_n = 0;
    start = 0;
    while (start < total) {
        const char *line = lng_raw + start;
        int id;
        char *comma;
        if (*line == ';' || *line == '\0') {
            start += strlen(line) + 1;
            continue;
        }
        id = atoi(line);
        comma = strchr(line, ',');
        if (id > 0 && comma && lng_n < LNG_MAX) {
            lng_id[lng_n] = id;
            lng_off[lng_n] = (unsigned short)(comma + 1 - lng_raw);
            lng_n++;
        }
        start += strlen(line) + 1;
    }
    return lng_n;
}

/* try <dir-of-argv0>\Blitter.lng (the original's own directory, e.g.
 * Q:\SONY on CD1), then <dir-of-image>, then ./Blitter.lng */
static void lng_try_dir(const rt_api *api, const char *base)
{
    char path[512];
    const char *sep1 = strrchr(base, '\\');
    const char *sep2 = strrchr(base, '/');
    const char *sep = sep1;
    if (sep2 && (!sep || sep2 > sep))
        sep = sep2;
    if (sep && (unsigned)(sep - base) < sizeof(path) - 16) {
        memcpy(path, base, sep - base);
        strcpy(path + (sep - base), "\\Blitter.lng");
        if (lng_parse(api, path))
            return;
        path[sep - base] = '/';
        if (lng_parse(api, path))
            return;
    }
}
static void lng_load(const rt_api *api, const char *argv0, const char *imgpath)
{
    if (argv0 && *argv0) {
        lng_try_dir(api, argv0);
        if (lng_n)
            return;
    }
    {
    const char *sep1 = strrchr(imgpath, '\\');
    const char *sep2 = strrchr(imgpath, '/');
    const char *sep = sep1;
    char path[512];
    if (sep2 && (!sep || sep2 > sep))
        sep = sep2;
    if (sep && (unsigned)(sep - imgpath) < sizeof(path) - 16) {
        memcpy(path, imgpath, sep - imgpath);
        strcpy(path + (sep - imgpath), "\\Blitter.lng");
        if (lng_parse(api, path))
            return;
        path[sep - imgpath] = '/';
        if (lng_parse(api, path))
            return;
    }
    }
    lng_parse(api, "Blitter.lng");
}

static const char *lng_find(int id)
{
    int i;
    for (i = 0; i < lng_n; i++)
        if (lng_id[i] == id)
            return lng_raw + lng_off[i];
    return 0;
}

/* built-in English fallbacks (same ids/placeholders as the catalog) */
static const char *lng_fallback(int id)
{
    switch (id) {
    case 3:   return "Normal end";
    case 4:   return "Invalid command";
    case 62:  return "Unknown partition %d:%d requested";
    case 80:  return "Cannot open file %S";
    case 82:  return "Stream read error";
    case 83:  return "Stream write error";
    case 100: return "*** Partition %d:%d selected";
    case 110: return "Target partition is too small";
    case 120: return "Data transferred:       %7.2f MB";
    case 121: return "Transfer rate:            %7.2f MB/min";
    case 111: return "Disk write error";
    case 122: return "Master boot record: boot code installed";
    case 123: return "Master boot record: restored partition set active";
    case 124: return "WARNING: could not update the master boot record";
    case 125: return "Blank disk: created partition %d (%d sectors) from image geometry";
    case 126: return "Disk already has partitions: create aborted";
    case 127: return "ERROR: NTFS pre-format (MKENTFS.EXE) failed";
    case 172: return "A different section file was used: %S";
    case 190: return "Please insert disc #%d. Press a key to continue the recovery.";
    case 191: return "Recognizing CD...";
    case 192: return "Please insert the media containing %S";
    case 193: return "PUMP: starting inflate";
    case 194: return "PUMP: format detected, writing";
    case 195: return "PUMP: first tinfl out=%d";
    case 196: return "PUMP: geom malloc ok";
    case 197: return "Reading: %S";
    case 210: return "Image is corrupted -- %S";
    case 215: return "Invalid boot sector";
    case 216: return "Recovery data incomplete: no further part file after %S";
    case 217: return "Image filesystem does not match target partition type";
    case 300: return "Error:";
    case 370: return "usage: RESTORER <drive:index> <image path(s)> -<option(s)>";
    default:  return 0;
    }
}

/* message value: kind 's' string, 'd' long, 'x' hex, 'f' double */
typedef struct { char kind; const char *s; long n; double f; } mval;

/* constructors (Watcom chokes on brace-init of this struct with
 * non-constant pointers; assignment style is portable) */
static mval mv_s(const char *p) { mval v; v.kind = 's'; v.s = p; v.n = 0; v.f = 0; return v; }
static mval mv_d(long n)        { mval v; v.kind = 'd'; v.s = 0;  v.n = n; v.f = 0; return v; }
static mval mv_x(long n)        { mval v; v.kind = 'x'; v.s = 0;  v.n = n; v.f = 0; return v; }
static mval mv_f(double f)      { mval v; v.kind = 'f'; v.s = 0;  v.n = 0; v.f = f; return v; }

/*
 * Emit catalog message `id`, substituting %S/%d/%h/%f (and %I64d, %08X,
 * widths/precisions) from the value list, sequentially.
 */
static void msg(const rt_api *api, int id, const mval *v, int nv)
{
    const char *t = lng_find(id);
    char out[512];
    int o = 0, ai = 0;
    if (!t) t = lng_fallback(id);
    if (!t) return;
    while (*t && o < (int)sizeof(out) - 64) {
        if (*t != '%') {
            out[o++] = *t++;
            continue;
        }
        t++;
        if (*t == '%') { out[o++] = '%'; t++; continue; }
        {
            char fmt[24];
            int fi = 0;
            char conv;
            fmt[fi++] = '%';
            while (*t == '-' || (*t >= '0' && *t <= '9') || *t == '.')
                fmt[fi++] = *t++;
            if (*t == 'I') {                    /* %I64d -> %ld */
                t++;
                while (*t >= '0' && *t <= '9') t++;
                conv = *t++;
                if (conv == 'd') {
                    if (ai < nv && v[ai].kind == 'd')
                        o += sprintf(out + o, "%s%ld", fi > 1 ? fmt : "%ld", v[ai++].n);
                    continue;
                }
            }
            conv = *t++;
            fmt[fi++] = conv;
            fmt[fi] = '\0';
            switch (conv) {
            case 'S':
                if (ai < nv && v[ai].kind == 's')
                    o += sprintf(out + o, fi > 2 ? fmt : "%s", v[ai++].s);
                break;
            case 'd':
                if (ai < nv && v[ai].kind == 'd')
                    o += sprintf(out + o, fi > 2 ? fmt : "%ld", v[ai++].n);
                break;
            case 'x': case 'X': case 'h':
                if (ai < nv && v[ai].kind == 'x')
                    o += sprintf(out + o, conv == 'h' ? "%lx" : fmt, v[ai++].n);
                break;
            case 'f':
                if (ai < nv && v[ai].kind == 'f')
                    o += sprintf(out + o, fi > 2 ? fmt : "%f", v[ai++].f);
                break;
            default:
                out[o++] = '%';
                break;
            }
        }
    }
    out[o] = '\0';
    api->print_(out);
    api->print_("\n");
}

/* ------------------------------------------------------------------ */
/* Debug gating: the CP: breadcrumbs that pinpoint extender/driver faults
 * are noise for end users. Enable with a -d/--debug argument (INSTALL4
 * never passes one) or the RSTDEBUG environment variable. Declared
 * before the partition resolver because the MBR hex dump honors it. */
static int rst_dbg = 0;
#define DBG(api, s) do { if (rst_dbg) (api)->print_(s); } while (0)
/* stderr diagnostics (sink breadcrumbs, geometry dumps): end users see
 * only the progress meter, the current part name and disc prompts. */
#define DBGF(...) do { if (rst_dbg) fprintf(stderr, __VA_ARGS__); } while (0)
int rt_dbg_enabled(void) { return rst_dbg; }

/* ------------------------------------------------------------------ */
/* target partition resolution (spec Â§5)                               */
/* ------------------------------------------------------------------ */

static int is_dos_vol(unsigned char t)
{
    return t == 0x01 || t == 0x04 || t == 0x06 || t == 0x07 ||
           t == 0x0B || t == 0x0C || t == 0x0E;
}
static int is_extended(unsigned char t)
{
    return t == 0x05 || t == 0x0F;
}

/*
 * Enumerate DOS volumes in drive-letter order:
 * primary DOS volumes (MBR entry order), then logical drives
 * (EBR chain order). P is 1-based. Returns 0 on success.
 */
static int resolve_partition(const rt_api *api, unsigned drive, int P,
                             unsigned long *start, unsigned long *nsect,
                             unsigned char *ptype)
{
    unsigned char mbr[512];
    int i, count = 0;

    if (api->bread_(drive, 0, mbr, 1) != 1)
        return -1;
#ifdef RT_STATS
    if (rst_dbg && (mbr[510] != 0x55 || mbr[511] != 0xAA)) {
        char b[80]; int q = 0;
        b[q++] = 'M'; b[q++] = 'B'; b[q++] = 'R'; b[q++] = ':';
        for (i = 0; i < 16; i++) {
            static const char hx[] = "0123456789ABCDEF";
            b[q++] = ' '; b[q++] = hx[mbr[i] >> 4]; b[q++] = hx[mbr[i] & 15];
        }
        b[q] = 0;
        api->print_(b);
        api->print_("\nMBRSIG:");
        { int k; for (k = 508; k < 512; k++) {
              static const char hx[] = "0123456789ABCDEF";
              char c2[3]; c2[0]=hx[mbr[k]>>4]; c2[1]=hx[mbr[k]&15]; c2[2]=' ';
              api->print_(c2); } }
        api->print_("\n");
    }
#endif
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        return -2;

    for (i = 0; i < 4; i++) {
        const unsigned char *e = mbr + 446 + i * 16;
        if (is_dos_vol(e[4])) {
            if (++count == P) {
                *start = rd32(e + 8);
                *nsect = rd32(e + 12);
                *ptype = e[4];
                return 0;
            }
        }
    }
    for (i = 0; i < 4; i++) {
        const unsigned char *e = mbr + 446 + i * 16;
        unsigned long ext_lba, cur;
        int guard = 0;
        if (!is_extended(e[4]))
            continue;
        ext_lba = cur = rd32(e + 8);
        while (cur && guard++ < 64) {
            unsigned char ebr[512];
            const unsigned char *le;
            unsigned long next = 0;
            if (api->bread_(drive, cur, ebr, 1) != 1)
                return -3;
            if (ebr[510] != 0x55 || ebr[511] != 0xAA)
                return -4;
            le = ebr + 446;                 /* entry 0 = this logical drive */
            if (is_dos_vol(le[4])) {
                if (++count == P) {
                    *start = cur + rd32(le + 8);
                    *nsect = rd32(le + 12);
                    *ptype = le[4];
                    return 0;
                }
            }
            le = ebr + 446 + 16;            /* entry 1 = next EBR */
            if (is_extended(le[4]))
                next = cur + rd32(le + 8);
            if (!next || next == ext_lba)
                break;
            cur = next;
        }
    }
    return -5;                              /* P not found */
}

/* ------------------------------------------------------------------ */
/* part input source: header + optional 'ZLIB' tag handled transparently */
/* ------------------------------------------------------------------ */

typedef struct {
    const rt_api *api;
    void *fh;
    unsigned char lead[4];   /* pushed-back bytes (non-ZLIB tag) */
    int leadlen;
    int taglen;              /* 'ZLIB' tag bytes consumed by open (0 or 4) */
    unsigned long payload_bytes; /* payload bytes read so far from this part */
    unsigned long fsize;         /* part file size (0 = unknown) */
    unsigned      nextpct;       /* next progress milestone (5,10,...,95) */
    unsigned      done100;       /* the 100% line has been printed */
    char          name[24];      /* part basename, shown on the progress line */
} part_src;

static int part_open(part_src *ps, const char *path, unsigned long expect_cum)
{
    unsigned char hdr[TCJN_HDR_SIZE];
    unsigned char tag[4];
    ps->leadlen = 0;
    ps->taglen = 0;
    ps->payload_bytes = 0;
    ps->fsize = 0;
    ps->nextpct = 5;
    ps->done100 = 0;
    {                                   /* basename for the progress line */
        const char *b = path, *q;
        for (q = path; *q; q++)
            if (*q == '\\' || *q == '/')
                b = q + 1;
        strncpy(ps->name, b, sizeof(ps->name) - 1);
        ps->name[sizeof(ps->name) - 1] = '\0';
    }
    ps->fh = ps->api->fopen_(path);
    if (!ps->fh)
        return -1;
    if (ps->api->fsize_)
        ps->fsize = ps->api->fsize_(ps->fh);
    if (ps->api->fread_(ps->fh, hdr, TCJN_HDR_SIZE) != TCJN_HDR_SIZE ||
        memcmp(hdr, "TCJN", 4) != 0) {
        ps->api->fclose_(ps->fh);
        ps->fh = 0;
        return -2;
    }
    if (rd32(hdr + 0x0c) != expect_cum) {
        mval v = mv_s(path);
        msg(ps->api, 172, &v, 1);
    }
    /* payload begins at +0x200; skip a 'ZLIB' tag if present (first part).
     * The +0x0c cumulative offset counts these 4 tag bytes. */
    if (ps->api->fread_(ps->fh, tag, 4) == 4) {
        if (memcmp(tag, "ZLIB", 4) == 0)
            ps->taglen = 4;
        else {
            memcpy(ps->lead, tag, 4);
            ps->leadlen = 4;
        }
    }
    return 0;
}

static unsigned part_read(part_src *ps, unsigned char *buf, unsigned len)
{
    unsigned n = 0;
    if (ps->leadlen) {
        n = ps->leadlen < len ? ps->leadlen : len;
        memcpy(buf, ps->lead, n);
        memmove(ps->lead, ps->lead + n, ps->leadlen - n);
        ps->leadlen -= n;
        if (n == len) {
            ps->payload_bytes += n;
            return n;
        }
    }
    {
        unsigned r = ps->api->fread_(ps->fh, buf + n, len - n);
        if (r > len - n) r = len - n;      /* clamp any error/overflow return */
        n += r;
    }
    ps->payload_bytes += n;
    /* user-visible per-disc progress: % of the current part file read.
     * Division form avoids 64-bit math (payload*100 overflows on 16-bit). */
    if (ps->fsize >= 100UL) {
        unsigned pct = (unsigned)(ps->payload_bytes / (ps->fsize / 100UL));
        char pb[40];
        while (ps->nextpct <= 95u && pct >= ps->nextpct) {
            sprintf(pb, "\r%-15s %u%%", ps->name, ps->nextpct);
            if (ps->api->attr_) ps->api->attr_(0x0F);   /* bright white */
            ps->api->print_(pb);
            if (ps->api->attr_) ps->api->attr_(0x07);
            ps->nextpct += 5;
        }
    }
    return n;
}

static void part_close(part_src *ps)
{
    if (ps->fh) {
        ps->api->fclose_(ps->fh);
        ps->fh = 0;
    }
}

/*
 * SONY.IMG -> SONY.I01 -> SONY.I02 ... (verified on real media).
 * Rewrites path in place (buffer must have room for 3 more chars). 0 ok.
 */
static int next_part_name(char *path, size_t bufsz)
{
    char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    int num;
    if (!dot || (slash && dot < slash) || strlen(dot) != 4 || strlen(path) + 3 >= bufsz)
        return -1;
    if (tolower((unsigned char)dot[1]) == 'i' &&
        tolower((unsigned char)dot[2]) == 'm' &&
        tolower((unsigned char)dot[3]) == 'g') {
        /* .IMG/.img -> .I01/.i01 (replace extension in place, keep the dot
           and the case style of the original extension) */
        dot[1] = (dot[1] >= 'a') ? 'i' : 'I';
        dot[2] = '0'; dot[3] = '1';
        return 0;
    }
    if ((dot[1] != 'I' && dot[1] != 'i') || dot[2] < '0' || dot[2] > '9' || dot[3] < '0' || dot[3] > '9')
        return -1;
    num = (dot[2] - '0') * 10 + (dot[3] - '0');
    if (num < 1 || num >= MAX_PARTS)
        return -1;
    dot[2] = (char)('0' + (num + 1) / 10);
    dot[3] = (char)('0' + (num + 1) % 10);
    return 0;
}

/* ------------------------------------------------------------------ */
/* output sink: locate image start, then RECONSTRUCT the volume per    */
/* BLITTER_IMAGE_RECONSTRUCTION_SPEC.md:                               */
/*   stream = [flat metadata: boot/FSInfo/backup/FAT1/FAT2]            */
/*          + [u32 LE cluster-2][5 zero bytes][full cluster] records,  */
/*            one per USED cluster, strictly ascending                 */
/*   output = metadata copied with BPB/FSInfo patched to the target    */
/*            partition (resize), records scattered to their absolute  */
/*            cluster positions in the resized data area.              */
/* ------------------------------------------------------------------ */

#define CLUS_MAX        32768u      /* max cluster size (spc <= 64) */
#define REC_HDR_SIZE    9u

/* --- NTFS (bz570n BLITTER NTFS sections; NTFS_RESTORE_PROGRESS.md §9) ---
 * stream = [VBR copy 512][$MFT blob raw -> $MFT runs][$Bitmap blob raw
 * (ceil(real/CS)*CS) -> $Bitmap runs][records: [u32 LE lcn][5x00][CS]
 * strictly ascending to EOF]. LCN 0 record = full capture $Boot cluster
 * (patch its VBR sector); backup boot = patched VBR at last sector;
 * target $Bitmap = capture blob OR metadata runs, cleared >= NC. */
#define NTFS_MAXRUNS   32
#define NTFS_MFTHEAD   (9u * 1024u)   /* records 0..8 head buffer (RS<=1024) */

typedef struct { unsigned long lcn, len; } nrun;

static int nrd_runs(const unsigned char *p, nrun *runs, int max)
{
    unsigned long lcn = 0;
    int i = 0, n = 0;
    while (p[i] && n < max) {
        unsigned lb = p[i] & 0x0F, ob = p[i] >> 4;
        unsigned long ln;
        long d;
        unsigned k;
        if (!lb || lb > 4 || ob > 4)
            break;
        ln = 0;
        for (k = 0; k < lb; k++)
            ln |= (unsigned long)p[i + 1 + k] << (8 * k);
        i += 1 + lb;
        if (ob) {
            d = 0;
            for (k = 0; k < ob; k++)
                d |= (long)(unsigned long)p[i + k] << (8 * k);
            if (ob < 4 && (p[i + ob - 1] & 0x80))
                d -= (1L << (8 * ob));       /* sign extend */
            lcn += (unsigned long)d;
            i += ob;
            runs[n].lcn = lcn; runs[n].len = ln; n++;
        } else {
            runs[n].lcn = 0xFFFFFFFFUL; runs[n].len = ln; n++;  /* sparse */
        }
    }
    return n;
}

/* find non-resident $DATA (named `want`) in an MFT record; fill runs/real */
static int nrd_data(const unsigned char *rec, unsigned rs, const char *want,
                    nrun *runs, int max, unsigned long *real)
{
    unsigned o = rd16(rec + 0x14);
    while (o + 8 <= rs) {
        unsigned long t = rd32(rec + o), al = rd32(rec + o + 4);
        if (t == 0xFFFFFFFFUL || al < 16 || o + al > rs)
            break;
        if (rec[o + 8] && t == 0x80) {
            unsigned nl = rec[o + 9], no = rd16(rec + o + 0xA);
            const char *nm = (const char *)(rec + o + no);
            int match = !want || !*want;
            if (want && *want && nl == strlen(want)) {
                unsigned k; match = 1;
                for (k = 0; k < nl; k++)
                    if (nm[2 * k] != (unsigned char)want[k] || nm[2 * k + 1])
                        { match = 0; break; }
            }
            if (match) {
                unsigned mo = rd16(rec + o + 0x20);
                *real = rd32(rec + o + 0x30);
                return nrd_runs(rec + o + mo, runs, max);
            }
        }
        o += al;
    }
    return 0;
}

typedef struct {
    const rt_api *api;
    unsigned drive;
    unsigned long part_lba, part_sect;
    unsigned char part_type;

    unsigned char bootwin[BOOTWIN_SIZE];
    unsigned bootlen;
    long skip;                 /* image start offset; -1 = not yet detected */
    int detected;

    /* volume geometry: stored (stream) vs new (target partition) */
    unsigned spc, res, nfat;
    unsigned long fatsz_stored, fatsz_new;
    unsigned long datastart_stored, datastart_new;
    unsigned long numclus;
    unsigned cluster_size;
    unsigned bbs, fsi, fsi_bak;   /* backup-boot / FSInfo sector indices */

    /* metadata phase: byte -> sector -> mapped write */
    unsigned long inpos;          /* byte offset within section image */
    unsigned char cursec[512];
    int fatpad_done;

    /* staged sequential writes */
#ifdef _M_I86
    #define STAGE_SECTS 127              /* 65,024 B: EDD max per INT13, still < 64 KiB */
#else
    #define STAGE_SECTS 128
#endif
    unsigned char *stage;              /* -> stagebuf[] file static */
    unsigned seclen;
    unsigned long stage_out;      /* partition-relative sector of stage[0] */

    /* record phase */
    unsigned char hdr[REC_HDR_SIZE];
    unsigned hdrlen, cluslen;
    unsigned char *clusbuf;       /* -> static CLUS_MAX buffer */
    unsigned long curclus, prevclus;
    unsigned long rec_count;

    /* NTFS state */
    int ntfs;                     /* detected NTFS section */
    int nphase;                   /* 0 VBR, 1 $MFT blob, 2 $Bitmap blob, 3 recs */
    unsigned CS, RS;              /* spc shared with FAT32 geometry fields */
    unsigned long NC;             /* target clusters = part_sect/spc - 1 */
    unsigned long nneed;          /* bytes left in current blob phase */
    nrun r_mft[NTFS_MAXRUNS], r_bmp[NTFS_MAXRUNS], r_mirr[NTFS_MAXRUNS],
         r_boot[NTFS_MAXRUNS], r_bad[NTFS_MAXRUNS];
    int n_mft, n_bmp, n_mirr, n_boot, n_bad;
    unsigned long bmp_real;
    /* streaming $Bitmap-length scan (v10 model): scatter while sliding a
       9-byte header window; first 3 headers at exact REC spacing with
       ascending lcn ends the blob at the oldest of the three. */
    unsigned long bm_pos;              /* bytes consumed since MFT blob end */
    unsigned char swin[9];
    unsigned swk;
    unsigned long mp[16];              /* recent header-match positions */
    unsigned long mvv[16];             /* their lcn values */
    int nmatch;
    unsigned long blen;                /* discovered bitmap blob length */
    int scanned;                       /* 1 = bitmap length resolved */
    int skip_logged;
    unsigned char rec0copy[1024];      /* scratch for fixuped MFT record 0 */
    unsigned long ntfs_fsz;            /* total section bytes (part walk) */
    unsigned long mft_real;            /* $MFT blob size */
    unsigned long scan_lb;             /* header congruence class mod REC */
    int cur_ri; unsigned long r_off;   /* active run cursor */
    unsigned long mh_i;                /* bytes buffered into mfthead */
    unsigned char vbrsec[512];         /* patched VBR (from LCN 0 record) */
    int have_vbr0;

    unsigned long long total_out;   /* stream passes 4 GiB: must be 64-bit on DOS */
} sink_t;

static unsigned char clusbuf[CLUS_MAX];    /* static, off the 64K-stack worry */
static unsigned char *scanring;            /* lookahead ring, sized 3*REC+529 at geom */
static unsigned sr;                        /* runtime ring size (modulo base) */
static unsigned char zerosec[512];
static unsigned char mirrraw[4u * 1024u];   /* raw MFT records 0..3 for the mirror */
static unsigned char mfthead[NTFS_MFTHEAD];
/* union forces dword alignment: the DMA PRDT entry address requires it
   (Watcom does not align char arrays to more than a paragraph). */
static union { unsigned long sa_dummy;
               unsigned char sa_b[STAGE_SECTS * 512u]; } stage_u;
#define stagebuf stage_u.sa_b

/* apply update-sequence fixup to one MFT record (in place) */
static void mft_fixup(unsigned char *rec, unsigned rs)
{
    unsigned uo = rd16(rec + 6), un = rd16(rec + 8), k;   /* array off, count */
    if (!uo || uo + 2u * un > rs || !un || un > rs / 512u + 1u)
        return;
    for (k = 1; k < un; k++)
        memcpy(rec + k * 512u - 2u, rec + uo + 2u * k, 2u);
}

static void wr32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

static int sink_flush(sink_t *s)
{
    unsigned n = s->seclen / 512;
    if (!n)
        return 0;
    if (s->stage_out + n > s->part_sect) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 110, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    if (s->api->bwrite_(s->drive, s->part_lba + s->stage_out, s->stage, n) != (int)n) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 111, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    s->seclen = 0;
    return 0;
}

/* append one sector to the staged run at partition-relative sector `out`;
 * flushes first when the run would break or the stage is full. */
static int sink_put_sect(sink_t *s, unsigned long out, const unsigned char *sect)
{
    if (s->seclen == STAGE_SECTS * 512u ||
        (s->seclen && s->stage_out + s->seclen / 512 != out)) {
        if (sink_flush(s) != 0)
        {
            #ifdef RT_TRACE
            DBGF( "SINKRET line %d\n", __LINE__);
            #endif
            return -1;
        }
    }
    if (!s->seclen)
        s->stage_out = out;
    memcpy(s->stage + s->seclen, sect, 512);
    s->seclen += 512;
    return 0;
}

/* scan the buffered window for the first valid FAT boot sector */
/* Locate a partition image's boot sector inside a decompressed window.
 * Shared by the streaming sink (sink_detect) and the pre-flight probe
 * (probe_image). *is_ntfs answers only for an NTFS hit. */
static long find_boot(const unsigned char *b, unsigned len, int *is_ntfs)
{
    unsigned o;
    if (is_ntfs) *is_ntfs = 0;
    for (o = 0x100; o + 512 <= len; o++) {
        const unsigned char *p = b + o;
        if (p[0] != 0xEB || p[2] != 0x90) continue;
        if (p[510] != 0x55 || p[511] != 0xAA) continue;
        if (memcmp(p + 3, "NTFS    ", 8) == 0) {
            if (is_ntfs) *is_ntfs = 1;
            return (long)o;
        }
        if (rd16(p + 11) != 512) continue;
        switch (p[13]) {
            case 1: case 2: case 4: case 8: case 16:
            case 32: case 64: case 128: break;
            default: continue;
        }
        if (p[16] == 0 || p[16] > 4) continue;
        return (long)o;
    }
    return -1;
}

static int sink_detect(sink_t *s)
{
    int ntfs = 0;
    s->skip = find_boot(s->bootwin, s->bootlen, &ntfs);
    if (s->skip < 0) {
        #ifdef RT_TRACE
        {
        unsigned o;
        DBGF( "DETECTFAIL bootlen=%u first32=%02x %02x %02x %02x\n",
                s->bootlen, s->bootwin[0], s->bootwin[1], s->bootwin[2], s->bootwin[3]);
        for (o = 0x100; o + 512 <= s->bootlen; o++)
            if (s->bootwin[o] == 0xEB && s->bootwin[o + 2] == 0x90)
                DBGF( "  EB90 at 0x%x: %c%c%c%c\n", o,
                        s->bootwin[o+3], s->bootwin[o+4], s->bootwin[o+5], s->bootwin[o+6]);
        }
        #endif
        msg(s->api, 215, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    s->ntfs = ntfs;
    s->detected = 1;
    return 0;
}

/* parse stored BPB, solve target geometry (spec §3) */
static int sink_geom(sink_t *s)
{
    const unsigned char *b = s->bootwin + s->skip;
    unsigned long N = s->part_sect, fs, clus, need, j;

    s->spc  = b[13];
    s->res  = rd16(b + 14);
    s->nfat = b[16];
    s->fatsz_stored = rd32(b + 36);
    s->bbs = rd16(b + 60);           /* backup boot sector (default 6) */
    if (s->bbs == 0 || s->bbs >= s->res) s->bbs = 6;
    s->fsi = rd16(b + 48);           /* FSInfo sector (default 1) */
    if (s->fsi == 0 || s->fsi >= s->res) s->fsi = 1;
    s->fsi_bak = s->bbs + 1;
    if (s->fsi_bak >= s->res) s->fsi_bak = 7;

    if (!s->spc || s->spc > 64 || (s->spc & (s->spc - 1)) ||
        s->res < 8 || s->nfat < 1 || s->nfat > 2 || !s->fatsz_stored) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 215, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    s->cluster_size = (unsigned)s->spc * 512u;
    if (s->cluster_size > CLUS_MAX) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 215, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    s->datastart_stored =
        (unsigned long)(s->res + s->nfat * s->fatsz_stored) * 512UL;

    /* solve FATsz' for N (fixed point, spec §3). NOTE: must iterate to a
     * true fixed point — starting at fs=1 and stopping at the first
     * need<=fs OVERSHOOTS (1 -> 8330 -> stop), yielding an oversized FAT
     * that the MS boot-sector extension code chokes on (silent #UD storm
     * at 0x86c6; the volume mounts fine but never boots). Correct
     * sequence: 1 -> 8330 -> 8313 -> 8313. */
    fs = 1;
    for (j = 0; j < 64; j++) {
        unsigned long c2, need2;
        if ((unsigned long)s->res + 2UL * fs + 2UL > N) {
            msg(s->api, 83, 0, 0);      /* partition too small */
            #ifdef RT_TRACE
            DBGF( "SINKRET line %d\n", __LINE__);
            #endif
            return -1;
        }
        c2 = (N - (unsigned long)s->res - 2UL * fs) / s->spc;
        need2 = (c2 + 2UL) * 4UL;
        need2 = need2 / 512UL + (need2 % 512UL ? 1UL : 0UL);
        if (need2 == fs)
            break;
        fs = need2;
        clus = c2;
    }
    if (j >= 64) {
        msg(s->api, 83, 0, 0);          /* no fixed point (odd geometry) */
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    s->fatsz_new = fs;
    s->numclus = (N - (unsigned long)s->res - 2UL * fs) / s->spc;
    s->datastart_new = (unsigned long)(s->res + s->nfat * fs) * 512UL;
    s->clusbuf = clusbuf;
    s->prevclus = 1;
    return 0;
}

/* NTFS geometry: parse VBR + MFT record 0 from the buffered window */
static int sink_geom_ntfs(sink_t *s)
{
    const unsigned char *v = s->bootwin + s->skip;
    unsigned char *rec0;
    unsigned rs;
    int r = (int)(signed char)v[0x40];
    unsigned long mft_real = 0, mend = 0;
    int i;

    if (r < -11 || r == 0) { msg(s->api, 215, 0, 0); return -1; }
    s->spc = v[0x0D];
    if (!s->spc || s->spc > 128 || (s->spc & (s->spc - 1))) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    s->CS = (unsigned)s->spc * 512u;
    if (s->CS > CLUS_MAX) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    rs = (r < 0) ? (1u << -r) : (unsigned)r * s->CS;
    if (rs < 16 || rs > 1024) {     /* head buffer sized for RS <= 1024 */
        msg(s->api, 215, 0, 0);
        return -1;
    }
    s->RS = rs;
    if (s->skip + 512 + (long)rs > (long)s->bootlen) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    s->NC = (s->part_sect - 2u) / s->spc;
    rec0 = s->bootwin + s->skip + 512;
    if (memcmp(rec0, "FILE", 4) != 0) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    /* fixup a COPY: bootwin is the phase-1 scatter source and must keep the
       raw on-disk bytes (update sequences intact) */
    memcpy(s->rec0copy, rec0, rs);
    mft_fixup(s->rec0copy, rs);
    s->n_mft = nrd_data(s->rec0copy, rs, "", s->r_mft, NTFS_MAXRUNS, &mft_real);
    if (!s->n_mft || !mft_real) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    /* The volume's backup boot sector lives at volume-sector
     * rd32(v+0x28)+1 (grown by the $MFT extent).  A bogus find_boot latch
     * (transient bad media read seen once on RZ46G: stream runs taken as
     * disk-absolute, ~2.1M sectors past their real position) puts it far
     * past the partition end.  Refuse instead of writing a whole volume
     * at a garbage offset and reporting success. */
    {
        unsigned long vol_sect = rd32(v + 0x28) + 1UL;
        if (mend && mend * (unsigned long)s->spc + 2UL > vol_sect)
            vol_sect = mend * (unsigned long)s->spc + 2UL;
        if (vol_sect > s->part_sect) {
            DBGF("GEOMBAD skip=%ld part_sect=%lu vol_sect=%lu mend=%lu\n",
                 s->skip, s->part_sect, vol_sect, mend);
            msg(s->api, 110, 0, 0);      /* partition too small / bogus */
            return -1;
        }
    }
    /* The stream carries $MFT padded to whole clusters (its DATA runs do),
     * but the on-volume real size need not be cluster-aligned (RS400:
     * 25,835,520 B = 6307.5 clusters). bz570n happened to be exact, so the
     * old %CS rejection never fired there. Round up instead of refusing. */
    if (mft_real % s->CS)
        mft_real = (mft_real / s->CS + 1u) * s->CS;
    for (i = 0; i < s->n_mft; i++)
        if (s->r_mft[i].lcn != 0xFFFFFFFFUL && s->r_mft[i].lcn + s->r_mft[i].len > mend)
            mend = s->r_mft[i].lcn + s->r_mft[i].len;
    if (mend > s->NC) {
        msg(s->api, 110, 0, 0);      /* partition too small for $MFT */
        return -1;
    }
    s->mft_real = mft_real;
    sr = 3u * (9u + s->CS) + 9u + 520u;
    scanring = (unsigned char *)malloc(sr);
    if (!scanring) { msg(s->api, 110, 0, 0); return -1; }
    if (rst_dbg) msg(s->api, 196, 0, 0);
    s->nneed = (unsigned long)s->skip + 512UL;  /* phase 0: header junk + VBR copy */
    s->nphase = 0;
    s->clusbuf = clusbuf;
    s->prevclus = 0xFFFFFFFFUL;      /* lcn 0 is a valid first record */
    return 0;
}

/* scatter blob bytes to the active run list through the staged writer.
   Handles arbitrarily-sized input via a 512B sector accumulator (blob
   lengths are cluster multiples, so no partial sector survives a phase). */
static int sink_blob(sink_t *s, const unsigned char **pbuf, unsigned *plen)
{
    nrun *rr = (s->nphase == 1) ? s->r_mft : s->r_bmp;
    int nr = (s->nphase == 1) ? s->n_mft : s->n_bmp;
    while (*plen && s->nneed) {
        unsigned long take = *plen < s->nneed ? *plen : s->nneed;
        const unsigned char *p = *pbuf;
        while (take) {
            unsigned long runbytes, slot, n;
            if (s->cur_ri >= nr) {          /* blob longer than runs: drop */
                s->nneed -= take; s->total_out += take;
                p += take; *plen -= take; *pbuf = p;
                break;
            }
            runbytes = rr[s->cur_ri].len * (unsigned long)s->CS;
            if (rr[s->cur_ri].lcn == 0xFFFFFFFFUL) {   /* sparse: consume */
                n = runbytes - s->r_off;
                if (n > take) n = take;
                s->r_off += n; s->nneed -= n;
                s->total_out += n; p += n; take -= n;
                *plen -= n; *pbuf = p;
                if (s->r_off == runbytes) { s->cur_ri++; s->r_off = 0; }
                continue;
            }
            slot = s->r_off % 512UL;
            n = 512UL - slot;
            if (n > take) n = take;
            memcpy(s->cursec + slot, p, n);
            if (slot + n == 512UL) {
                unsigned long outsec = rr[s->cur_ri].lcn * (unsigned long)s->spc
                                     + s->r_off / 512UL;
                if (sink_put_sect(s, outsec, s->cursec) != 0)
                    return -1;
            }
            s->r_off += n; s->nneed -= n;
            s->total_out += n; p += n; take -= n;
            *plen -= n; *pbuf = p;
            if (s->r_off == runbytes) { s->cur_ri++; s->r_off = 0; }
        }
    }
    return 0;
}

static int sink_ntfs_finish_head(sink_t *s)
{
    unsigned char *mh = mfthead;
    unsigned rs = s->RS;
    if (s->mh_i < 9u * rs) {
        #ifdef RT_TRACE
        DBGF( "FH mh_i=%u need=%u\n", s->mh_i, 9u * rs);
        #endif
        msg(s->api, 215, 0, 0); return -1; }
    memcpy(mirrraw, mh, 4u * rs <= sizeof mirrraw ? 4u * rs : sizeof mirrraw);
    mft_fixup(mh + 1 * rs, rs); mft_fixup(mh + 6 * rs, rs);
    mft_fixup(mh + 7 * rs, rs); mft_fixup(mh + 8 * rs, rs);
    if (memcmp(mh + 1 * rs, "FILE", 4) || memcmp(mh + 6 * rs, "FILE", 4) ||
        memcmp(mh + 7 * rs, "FILE", 4) || memcmp(mh + 8 * rs, "FILE", 4)) {
        #ifdef RT_TRACE
        DBGF( "FH sigs: r1=%.4s r6=%.4s r7=%.4s r8=%.4s\n",
                mh+1*rs, mh+6*rs, mh+7*rs, mh+8*rs);
        #endif
        msg(s->api, 215, 0, 0); return -1;
    }
    {
        unsigned long dummy = 0;
        s->n_mirr = nrd_data(mh + 1 * rs, rs, "", s->r_mirr, NTFS_MAXRUNS, &dummy);
        s->n_bmp  = nrd_data(mh + 6 * rs, rs, "", s->r_bmp,  NTFS_MAXRUNS, &s->bmp_real);
        s->n_boot = nrd_data(mh + 7 * rs, rs, "", s->r_boot, NTFS_MAXRUNS, &dummy);
        s->n_bad  = nrd_data(mh + 8 * rs, rs, "$Bad", s->r_bad, NTFS_MAXRUNS, &dummy);
    }
    if (!s->n_bmp || !s->bmp_real) {
        #ifdef RT_TRACE
        DBGF( "FH bmp n=%d real=%lu\n", s->n_bmp, s->bmp_real);
        #endif
        msg(s->api, 215, 0, 0); return -1; }
    /* $MFTMirr: first 4 MFT records, zero-padded to its runs */
    {
        int i;
        for (i = 0; i < s->n_mirr; i++) {
            unsigned long l = s->r_mirr[i].lcn, n = s->r_mirr[i].len, k;
            if (l == 0xFFFFFFFFUL) continue;
            for (k = 0; k < n; k++) {
                memset(clusbuf, 0, s->CS);
                memcpy(clusbuf, mirrraw + k * s->CS, 4u * rs <= s->CS ? 4u * rs : s->CS);
                if (l * s->spc + k * s->spc + s->spc > s->part_sect ||
                    s->api->bwrite_(s->drive, s->part_lba + l * s->spc + k * s->spc,
                                    clusbuf, s->spc) != (int)s->spc) {
                    msg(s->api, 110, 0, 0);
                    return -1;
                }
            }
        }
    }
    /* $Bitmap blob length is NOT derivable from metadata: v10 finds it by
       scanning for the first 3 cluster-record headers at exact REC spacing
       with ascending lcn. Stream it through a sliding window while
       scattering speculatively; on detection, zero the over-scattered tail
       and replay the ring into the record parser. */
    s->nneed = s->bmp_real;
    s->bm_pos = 0; s->swk = 0; s->nmatch = 0; s->scanned = 0; s->blen = 0;
    {
        unsigned long BM = (unsigned long)s->skip + 512UL + s->mft_real;
        unsigned REC = 9u + s->CS;
        s->scan_lb = (s->ntfs_fsz >= BM) ? ((s->ntfs_fsz - BM) % REC) : 0;
        #ifdef RT_TRACE
        DBGF( "SCANLB fsz=%lu BM=%lu lb=%lu\n", s->ntfs_fsz, BM, s->scan_lb);
        #endif
    }
    #ifdef RT_TRACE
    DBGF( "HEADOK n_mft=%d bmp_real=%lu n_bmp=%d mirr=%d boot=%d\n",
            s->n_mft, s->bmp_real, s->n_bmp, s->n_mirr, s->n_boot);
    #endif
    s->cur_ri = 0; s->r_off = 0;
    s->nphase = 2;
    return 0;
}

static int sink_ntfs(sink_t *s, const unsigned char **pbuf, unsigned *plen)
{
    while (*plen) {
        if (s->nphase == 0) {               /* VBR copy: consume */
            unsigned n = (unsigned)(*plen < s->nneed ? *plen : s->nneed);
            *pbuf += n; *plen -= n; s->nneed -= n; s->total_out += n;
            if (s->nneed) break;
            s->nneed = 0;
            /* $MFT blob size from record 0: re-read real size */
            {
                unsigned long real = 0;
                nrun tmp[NTFS_MAXRUNS]; int t;
                t = nrd_data(s->bootwin + s->skip + 512, s->RS, "", tmp, NTFS_MAXRUNS, &real);
                (void)t;
                s->nneed = real;
            }
            s->nphase = 1; s->cur_ri = 0; s->r_off = 0; s->mh_i = 0;
            #ifdef RT_TRACE
            DBGF( "PHASE1 nneed=%lu skip=%d\n", s->nneed, s->skip);
            #endif
            continue;
        }
        if (s->nphase == 1) {
            unsigned head = *plen;
            unsigned long room = NTFS_MFTHEAD - s->mh_i;
            if (head > s->nneed) head = (unsigned)s->nneed;
            if (head > room) head = (unsigned)room;
            if (head) { memcpy(mfthead + s->mh_i, *pbuf, head); s->mh_i += head; }
            if (sink_blob(s, pbuf, plen) != 0) return -1;
            if (!s->nneed && sink_ntfs_finish_head(s) != 0) return -1;
            #ifdef RT_TRACE
            else if (!s->nneed) DBGF( "PHASE1 DONE mh_i=%u\n", s->mh_i);
            #endif
            continue;
        }
        if (s->nphase == 2 && !s->scanned) {
            /* speculative scatter + full sliding scan of every byte of this
               call (scan continues past detection so the ring stays whole) */
            const unsigned char *p0 = *pbuf;
            unsigned n0 = *plen, i;
            unsigned consumed;
            unsigned REC = 9u + s->CS;
            if (sink_blob(s, pbuf, plen) != 0) return -1;
            consumed = n0 - *plen;
            for (i = 0; i < n0 && !s->scanned; i++) {
                unsigned long g = s->bm_pos++;
                unsigned k;
                unsigned char hb[9];
                unsigned long v;
                scanring[g % sr] = p0[i];
                s->swin[s->swk] = p0[i];
                s->swk = (s->swk + 1u) % 9u;
                if (g < 8 || s->scanned)
                    continue;
                for (k = 0; k < 9; k++)
                    hb[k] = s->swin[(s->swk + k) % 9u];
                if (hb[4] || hb[5] || hb[6] || hb[7] || hb[8])
                    continue;
                v = hb[0] | ((unsigned long)hb[1] << 8) |
                    ((unsigned long)hb[2] << 16) | ((unsigned long)hb[3] << 24);
                if (v >= s->NC)
                    continue;
                {
                    unsigned long pos = g - 8;
                    /* verify directly from the ring: headers at pos-REC and
                       pos-2*REC (older, resident) with ascending lcn;
                       all-zero triples fail the ascending test */
                    /* four consecutive spaced headers: a false straddle
                       triple cannot extend to a fourth valid header */
                    if (pos >= 3u * REC) {
                        unsigned long v1 = 0, v2 = 0, va = 0;
                        int a, good = 1;
                        for (a = 0; a < 9; a++) {
                            unsigned char b1 = scanring[(pos - REC + a) % sr];
                            unsigned char b2 = scanring[(pos - 2u * REC + a) % sr];
                            unsigned char b3 = scanring[(pos - 3u * REC + a) % sr];
                            if (a >= 4) { if (b1 || b2 || b3) { good = 0; break; } }
                            else { v1 |= (unsigned long)b1 << (8 * a);
                                   v2 |= (unsigned long)b2 << (8 * a);
                                   va |= (unsigned long)b3 << (8 * a); }
                        }
                        if (good && v1 < s->NC && v2 < s->NC &&
                            va == 0UL && va < v2 && v2 < v1 && v1 < v) {
                            /* oldest header must be LCN 0 whose cluster is a
                               real NTFS boot cluster (kills shifted lattices) */
                            unsigned long b0 = pos - 3u * REC + 9u;
                            int bgood = 1, a2;
                            for (a2 = 0; a2 < 8; a2++)
                                if (scanring[(b0 + 3 + a2) % sr] != (unsigned char)"NTFS    "[a2])
                                { bgood = 0; break; }
                            if (bgood && scanring[b0 % sr] == 0xEB &&
                                scanring[(b0 + 2) % sr] == 0x90 &&
                                scanring[(b0 + 510) % sr] == 0x55 &&
                                scanring[(b0 + 511) % sr] == 0xAA) {
                            s->blen = pos - 3u * REC;
                            s->scanned = 1;
                            #ifdef RT_TRACE
                            DBGF( "SCAN blen=%lu bm_pos=%lu\n", s->blen, s->bm_pos);
                            #endif
                            }
                        }
                    }
                }
            }
            /* everything in this call is consumed (scatter or scan) */
            *pbuf = p0 + n0; *plen = 0;
            (void)consumed;
            if (!s->scanned)
                continue;
            /* bitmap tail: zero [blen, bmp_real) on disk (record bytes were
               speculatively scattered there) */
            {
                nrun *rr = s->r_bmp;
                unsigned long off = 0, rb;
                int ri = 0;
                while (ri < s->n_bmp) {
                    rb = rr[ri].len * (unsigned long)s->CS;
                    if (off + rb > s->blen) break;
                    off += rb; ri++;
                }
                if (sink_flush(s) != 0) return -1;
                s->cur_ri = ri; s->r_off = s->blen - off;
                s->nneed = s->bmp_real - s->blen;
                if (s->r_off % 512UL && rr[ri].lcn != 0xFFFFFFFFUL) {
                    unsigned long outsec = rr[ri].lcn * (unsigned long)s->spc
                                         + (s->r_off & ~511UL) / 512UL;
                    if (s->api->bread_(s->drive, s->part_lba + outsec,
                                       s->cursec, 1) != 1) {
                        msg(s->api, 82, 0, 0);
                        return -1;
                    }
                }
                while (s->nneed) {
                    const unsigned char *zp = zerosec;
                    unsigned zn = s->nneed < 512u ? (unsigned)s->nneed : 512u;
                    unsigned before = s->nneed;
                    if (sink_blob(s, &zp, &zn) != 0) return -1;
                    if (s->nneed >= before) break;   /* true stall guard */
                }
            }
            #ifdef RT_TRACE
            DBGF( "ZF done nneed=%lu cur_ri=%d r_off=%lu\n", s->nneed, s->cur_ri, s->r_off);
            #endif
            /* replay record bytes already consumed during the scan */
            s->nphase = 3; s->hdrlen = 0; s->cluslen = 0;
            s->prevclus = 0xFFFFFFFFUL;
            {
                unsigned long span = s->bm_pos - s->blen;
                unsigned long start = s->blen % sr;
                unsigned long first = sr - start;
                #ifdef RT_TRACE
                DBGF( "REPLAY span=%lu start=%lu sr=%u ring[0..11]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                        span, start, sr,
                        scanring[start],scanring[start+1],scanring[start+2],scanring[start+3],
                        scanring[start+4],scanring[start+5],scanring[start+6],scanring[start+7],
                        scanring[start+8],scanring[start+9],scanring[start+10],scanring[start+11]);
                #endif
                const unsigned char *pp;
                unsigned ln;
                if (first > span) first = span;
                pp = scanring + start; ln = (unsigned)first;
                if (ln && sink_ntfs(s, &pp, &ln) != 0) return -1;
                ln = (unsigned)(span - first); pp = scanring;
                if (ln && sink_ntfs(s, &pp, &ln) != 0) return -1;
                #ifdef RT_TRACE
                DBGF( "REPLAY done span=%lu rec_count=%lu\n", span, s->rec_count);
                #endif
            }
            {   /* record bytes in this call past the detection point were
                   never scanned/ringed: feed them straight to phase 3 */
                const unsigned char *tp = p0 + i;   /* i = first unscanned (loop post-increment) */
                unsigned tn = (i < n0) ? (unsigned)(n0 - i) : 0;
                #ifdef RT_TRACE
                DBGF( "TAIL i=%u n0=%u tn=%u tail[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x ringlast=%02x %02x %02x\n",
                        i, n0, tn, tp[0],tp[1],tp[2],tp[3],tp[4],tp[5],tp[6],tp[7],
                        scanring[(s->blen % sr + (s->bm_pos - s->blen) - 3) % sr],
                        scanring[(s->blen % sr + (s->bm_pos - s->blen) - 2) % sr],
                        scanring[(s->blen % sr + (s->bm_pos - s->blen) - 1) % sr]);
                #endif
                if (tn && sink_ntfs(s, &tp, &tn) != 0) return -1;
            }
            continue;
        }
        /* phase 3: per-cluster records */
        while (*plen) {
            if (s->hdrlen < REC_HDR_SIZE) {
                unsigned n = REC_HDR_SIZE - s->hdrlen;
                if (n > *plen) n = *plen;
                memcpy(s->hdr + s->hdrlen, *pbuf, n);
                s->hdrlen += n;
                *pbuf += n; *plen -= n;
                if (s->hdrlen < REC_HDR_SIZE)
                    break;
                {
                    static const unsigned char z5[5] = { 0, 0, 0, 0, 0 };
                    if (memcmp(s->hdr + 4, z5, 5) != 0) {
                        #ifdef RT_TRACE
                        DBGF( "RECBAD rec=%u hdr=%02x %02x %02x %02x %02x %02x %02x %02x %02x prevclus=%lu total_out=%lu\n",
                                s->rec_count, s->hdr[0], s->hdr[1], s->hdr[2], s->hdr[3],
                                s->hdr[4], s->hdr[5], s->hdr[6], s->hdr[7], s->hdr[8],
                                s->prevclus, (unsigned long)s->total_out);
                        #endif
                        msg(s->api, 215, 0, 0);
                        return -1;
                    }
                }
                s->curclus = rd32(s->hdr);
                if (s->curclus >= s->NC && s->prevclus != 0xFFFFFFFFUL) {
                    /* out-of-target cluster: still legal if ascending (a
                       larger capture into a smaller partition) -> skip */
                    #ifdef RT_STATS
                    if (!s->skip_logged) {
                        s->skip_logged = 1;
                        DBGF( "SKIPSTART curclus=%lu rec=%lu total_out=%lu\n",
                                s->curclus, s->rec_count, (unsigned long)s->total_out);
                    }
                    #endif
                }
                if (s->curclus <= s->prevclus && s->prevclus != 0xFFFFFFFFUL) {
                    msg(s->api, 83, 0, 0);
                    return -1;
                }
                s->cluslen = 0;
            }
            {
                unsigned n = s->CS - s->cluslen;
                if (n > *plen) n = *plen;
                memcpy(s->clusbuf + s->cluslen, *pbuf, n);
                s->cluslen += n;
                *pbuf += n; *plen -= n;
                s->total_out += n;
                if (s->cluslen < s->CS)
                    break;
            }
            if (s->curclus < s->NC) {
                unsigned long out = s->curclus * (unsigned long)s->spc;
                if (s->curclus == 0) {
                    wr32(s->clusbuf + 0x1C, s->part_lba);
                    wr32(s->clusbuf + 0x28, s->part_sect - 1u);
                    wr32(s->clusbuf + 0x2C, 0u);
                    memcpy(s->vbrsec, s->clusbuf, 512);
                    s->have_vbr0 = 1;
                }
                if (s->seclen && s->stage_out + s->seclen / 512UL != out) {
                    if (sink_flush(s) != 0) return -1;
                }
                if (!s->seclen)
                    s->stage_out = out;
                if ((unsigned long)s->seclen + s->CS <= (unsigned long)STAGE_SECTS * 512UL) {
                    memcpy(s->stage + s->seclen, s->clusbuf, s->CS);
                    s->seclen += s->CS;
                } else {
                    if (s->seclen && sink_flush(s) != 0) return -1;
                    if (out + s->spc > s->part_sect ||
                        s->api->bwrite_(s->drive, s->part_lba + out,
                                        s->clusbuf, s->spc) != (int)s->spc) {
                        msg(s->api, 110, 0, 0);
                        return -1;
                    }
                }
            }
            s->prevclus = s->curclus;
            s->rec_count++;
            s->hdrlen = 0;
            s->cluslen = 0;
        }
    }
    return 0;
}

/* map metadata sector idx -> partition-relative output sector; 0 = drop */
static int sink_map_sect(sink_t *s, unsigned long idx, unsigned long *out)
{
    if (idx < s->res) {
        *out = idx;
        return 1;
    }
    if (idx < (unsigned long)s->res + (unsigned long)s->nfat * s->fatsz_stored) {
        unsigned long j = idx - s->res;
        unsigned long fatno = j / s->fatsz_stored;
        unsigned long k = j % s->fatsz_stored;
        if (k >= s->fatsz_new)
            return 0;                       /* truncated FAT tail */
        *out = s->res + fatno * s->fatsz_new + k;
        return 1;
    }
    #ifdef RT_TRACE
    DBGF( "SINKRET line %d\n", __LINE__);
    #endif
    return -1;
}

static void sink_patch_sect(sink_t *s, unsigned long idx, unsigned char *sect)
{
    if (idx == 0 || idx == s->bbs) {
        wr32(sect + 0x1C, s->part_lba);      /* hidden sectors */
        wr32(sect + 0x20, s->part_sect);     /* totSec32 */
        wr32(sect + 0x24, s->fatsz_new);     /* FATsz32 */
    } else if (idx == s->fsi || idx == s->fsi_bak) {
        wr32(sect + 0x1E8, 0xFFFFFFFFUL);              /* free count: finalized at close */
        wr32(sect + 0x1EC, 2);
    }
}

/* write zero padding for grown FATs (once, at the metadata/record boundary) */
static int sink_fatpad(sink_t *s)
{
    static const unsigned char zeros[512] = { 0 };
    unsigned f;
    if (s->fatpad_done || s->fatsz_new <= s->fatsz_stored) {
        s->fatpad_done = 1;
        return 0;
    }
    if (s->seclen && sink_flush(s) != 0)
    {
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    for (f = 0; f < s->nfat; f++) {
        unsigned long k, out = s->res + f * s->fatsz_new + s->fatsz_stored;
        for (k = s->fatsz_stored; k < s->fatsz_new; k++)
            if (sink_put_sect(s, out++, zeros) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
    }
    s->fatpad_done = 1;
    return 0;
}

static int sink_meta(sink_t *s, const unsigned char **pbuf, unsigned *plen)
{
    while (*plen) {
        unsigned long idx = s->inpos / 512UL;
        unsigned off = (unsigned)(s->inpos % 512UL);
        unsigned take = 512u - off;
        if (take > *plen)
            take = *plen;
        memcpy(s->cursec + off, *pbuf, take);
        s->inpos += take;
        *pbuf += take;
        *plen -= take;
        s->total_out += take;
        if (off + take < 512u)
            break;                            /* partial sector; need more input */
        {
            unsigned long out;
            int keep = sink_map_sect(s, idx, &out);
            if (keep < 0) {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
            if (keep) {
                sink_patch_sect(s, idx, s->cursec);
                if (sink_put_sect(s, out, s->cursec) != 0)
                {
                    #ifdef RT_TRACE
                    DBGF( "SINKRET line %d\n", __LINE__);
                    #endif
                    return -1;
                }
            }
        }
        if (s->inpos >= s->datastart_stored) {
            if (sink_fatpad(s) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
            break;                            /* metadata complete */
        }
    }
    return 0;
}

static int sink_recs(sink_t *s, const unsigned char **pbuf, unsigned *plen)
{
    while (*plen) {
        if (s->hdrlen < REC_HDR_SIZE) {
            unsigned n = REC_HDR_SIZE - s->hdrlen;
            if (n > *plen)
                n = *plen;
            memcpy(s->hdr + s->hdrlen, *pbuf, n);
            s->hdrlen += n;
            *pbuf += n;
            *plen -= n;
            if (s->hdrlen < REC_HDR_SIZE)
                break;
            {
                static const unsigned char z5[5] = { 0, 0, 0, 0, 0 };
                if (memcmp(s->hdr + 4, z5, 5) != 0) {
                    msg(s->api, 215, 0, 0);
                    #ifdef RT_TRACE
                    DBGF( "SINKRET line %d\n", __LINE__);
                    #endif
                    return -1;
                }
            }
            s->curclus = rd32(s->hdr) + 2UL;
            if (s->curclus < 2UL || s->curclus - 2UL >= s->numclus ||
                s->curclus <= s->prevclus) {
                #ifdef RT_TRACE
                DBGF( "REJ clus=%lu prev=%lu numclus=%lu recs=%lu inpos=%lu\n",
                        s->curclus, s->prevclus, s->numclus, s->rec_count, s->inpos);
                #endif
                msg(s->api, 83, 0, 0);        /* out-of-range cluster: too small / corrupt */
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
            s->cluslen = 0;
        }
        {
            unsigned n = s->cluster_size - s->cluslen;
            if (n > *plen)
                n = *plen;
            memcpy(s->clusbuf + s->cluslen, *pbuf, n);
            s->cluslen += n;
            *pbuf += n;
            *plen -= n;
            s->total_out += n;
            if (s->cluslen < s->cluster_size)
                break;
        }
        {
            unsigned long out = s->datastart_new / 512UL +
                                (s->curclus - 2UL) * s->spc;
            /* coalesce consecutive clusters into the staged run (fewer,
             * larger INT13 transfers); flush first when the run breaks */
            if (s->seclen && s->stage_out + s->seclen / 512UL != out) {
                if (sink_flush(s) != 0)
                {
                    #ifdef RT_TRACE
                    DBGF( "SINKRET line %d\n", __LINE__);
                    #endif
                    return -1;
                }
            }
            if (!s->seclen)
                s->stage_out = out;
            if ((unsigned long)s->seclen + s->cluster_size <= (unsigned long)STAGE_SECTS * 512UL) {
                memcpy(s->stage + s->seclen, s->clusbuf, s->cluster_size);
                s->seclen += s->cluster_size;
            } else {
                if (s->seclen && sink_flush(s) != 0)
                {
                    #ifdef RT_TRACE
                    DBGF( "SINKRET line %d\n", __LINE__);
                    #endif
                    return -1;
                }
                if (out + s->spc > s->part_sect ||
                    s->api->bwrite_(s->drive, s->part_lba + out,
                                    s->clusbuf, s->spc) != (int)s->spc) {
                    msg(s->api, 110, 0, 0);
                    #ifdef RT_TRACE
                    DBGF( "SINKRET line %d\n", __LINE__);
                    #endif
                    return -1;
                }
            }
        }
        s->prevclus = s->curclus;
        s->rec_count++;
        s->hdrlen = 0;
        s->cluslen = 0;
    }
    return 0;
}

static int sink_write(sink_t *s, const unsigned char *buf, unsigned len)
{
    if (!s->detected) {
        unsigned take = len;
        if (take > BOOTWIN_SIZE - s->bootlen)
            take = BOOTWIN_SIZE - s->bootlen;
        memcpy(s->bootwin + s->bootlen, buf, take);
        s->bootlen += take;
        buf += take;
        len -= take;
        if (s->bootlen < BOOTWIN_SIZE)
            return 0;                       /* window took everything (len == 0) */
        if (sink_detect(s) != 0)
        {
            #ifdef RT_TRACE
            DBGF( "SINKRET line %d\n", __LINE__);
            #endif
            return -1;
        }
        #ifdef RT_STATS
        if (!s->total_out) { if (rst_dbg) msg(s->api, 194, 0, 0); }
        #endif
        /* image format must match the target partition type (no conversion) */
        #ifdef RT_TRACE
        DBGF( "DETECTED ntfs=%d ptype=%02x skip=%ld\n", s->ntfs, s->part_type, s->skip);
        #endif
        if (s->part_type &&
            ((s->ntfs && s->part_type != 0x07) ||
             (!s->ntfs && s->part_type == 0x07))) {
            msg(s->api, 217, 0, 0);
            return -1;
        }
        if (s->ntfs ? sink_geom_ntfs(s) != 0 : sink_geom(s) != 0)
        {
            #ifdef RT_TRACE
            DBGF( "SINKRET line %d\n", __LINE__);
            #endif
            return -1;
        }
        {
            /* NTFS phase 0 consumes the header junk before the VBR itself
               (nneed = skip + 512), so it gets the window from offset 0;
               FAT32's sink_meta keeps its historical start at the VBR. */
            const unsigned char *p = s->ntfs ? s->bootwin : s->bootwin + s->skip;
            unsigned n = s->ntfs ? s->bootlen : s->bootlen - (unsigned)s->skip;
            if (s->ntfs ? sink_ntfs(s, &p, &n) != 0 : sink_meta(s, &p, &n) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
            /* fall through with any remaining caller bytes */
        }
    }
    while (len) {
        if (s->ntfs) {
            if (sink_ntfs(s, &buf, &len) != 0)
                return -1;
        } else if (s->inpos < s->datastart_stored) {
            if (sink_meta(s, &buf, &len) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
        } else {
            if (sink_recs(s, &buf, &len) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
        }
    }
    return 0;
}

/* finalize: NTFS tail work (bitmap RMW, backup boot) */
static int in_runs(unsigned long c, const nrun *rr, int nr)
{
    int i;
    for (i = 0; i < nr; i++)
        if (rr[i].lcn != 0xFFFFFFFFUL && c >= rr[i].lcn && c < rr[i].lcn + rr[i].len)
            return 1;
    return 0;
}

static int sink_close_ntfs(sink_t *s)
{
    if (s->nphase != 3 || s->hdrlen || s->cluslen || !s->rec_count || !s->have_vbr0) {
        msg(s->api, 215, 0, 0);
        return -1;
    }
    {
        unsigned long fo_c = 0;
        int i;
        unsigned long k;
        for (i = 0; i < s->n_bmp; i++) {
            unsigned long l = s->r_bmp[i].lcn, n = s->r_bmp[i].len;
            if (l == 0xFFFFFFFFUL) { fo_c += n; continue; }
            for (k = 0; k < n; k++, fo_c++) {
                unsigned long j;
                if (l * s->spc + k * s->spc + s->spc > s->part_sect ||
                    s->api->bread_(s->drive, s->part_lba + l * s->spc + k * s->spc,
                                   s->clusbuf, s->spc) != (int)s->spc) {
                    msg(s->api, 82, 0, 0);
                    return -1;
                }
                for (j = 0; j < s->CS; j++) {
                    unsigned long bitbase = (fo_c * s->CS + j) * 8UL;
                    unsigned b = s->clusbuf[j], m;
                    for (m = 0; m < 8; m++) {
                        unsigned long c = bitbase + m;
                        if (c >= s->NC)
                            b &= (unsigned)~(1u << m);
                        else if (in_runs(c, s->r_mft, s->n_mft) ||
                                 in_runs(c, s->r_mirr, s->n_mirr) ||
                                 in_runs(c, s->r_bmp, s->n_bmp) ||
                                 in_runs(c, s->r_boot, s->n_boot))
                            b |= 1u << m;
                    }
                    s->clusbuf[j] = (unsigned char)b;
                }
                if (s->api->bwrite_(s->drive, s->part_lba + l * s->spc + k * s->spc,
                                    s->clusbuf, s->spc) != (int)s->spc) {
                    msg(s->api, 110, 0, 0);
                    return -1;
                }
            }
        }
    }
    if (s->api->bwrite_(s->drive, s->part_lba + s->part_sect - 1u, s->vbrsec, 1) != 1) {
        msg(s->api, 110, 0, 0);
        return -1;
    }
    return 0;
}

/* finalize: FSInfo free counts from the actual record count */
static int sink_close(sink_t *s)
{
    if (!s->detected) {
        if (sink_detect(s) != 0)
        {
            #ifdef RT_TRACE
            DBGF( "SINKERR line %d\n", __LINE__);
            #endif
            return -1;
        }
        if (s->ntfs ? sink_geom_ntfs(s) != 0 : sink_geom(s) != 0)
        {
            #ifdef RT_TRACE
            DBGF( "SINKERR line %d\n", __LINE__);
            #endif
            return -1;
        }
        {
            const unsigned char *p = s->bootwin + s->skip;
            unsigned n = s->bootlen - (unsigned)s->skip;
            if (s->ntfs) {
                if (sink_ntfs(s, &p, &n) != 0)
                    return -1;
            } else {
            if (sink_meta(s, &p, &n) != 0)
            {
                #ifdef RT_TRACE
                DBGF( "SINKERR line %d\n", __LINE__);
                #endif
                return -1;
            }
            if (n) {
                if (sink_recs(s, &p, &n) != 0)
                {
                    #ifdef RT_TRACE
                    DBGF( "SINKERR line %d\n", __LINE__);
                    #endif
                    return -1;
                }
            }
            }
        }
    }
    if (s->seclen && sink_flush(s) != 0)
    {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        return -1;
    }
    if (s->ntfs)
        return sink_close_ntfs(s);
    /* final cluster may be complete but never flushed (stream ended at its
     * boundary with no further input to trigger the write) */
    if (s->cluslen == s->cluster_size && s->cluster_size) {
        unsigned long out = s->datastart_new / 512UL +
                            (s->curclus - 2UL) * s->spc;
        if (out + s->spc > s->part_sect ||
            s->api->bwrite_(s->drive, s->part_lba + out,
                            s->clusbuf, s->spc) != (int)s->spc) {
            msg(s->api, 110, 0, 0);
            #ifdef RT_TRACE
            DBGF( "SINKRET line %d\n", __LINE__);
            #endif
            return -1;
        }
        s->prevclus = s->curclus;
        s->rec_count++;
        s->cluslen = 0;
        s->hdrlen = 0;
    }
    if (s->inpos < s->datastart_stored) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 215, 0, 0);             /* stream ended inside metadata */
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    if (s->hdrlen != 0 || s->cluslen != 0) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 215, 0, 0);             /* truncated record */
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    if (!s->rec_count) {
        #ifdef RT_TRACE
        DBGF( "SINKERR line %d\n", __LINE__);
        #endif
        msg(s->api, 215, 0, 0);
        #ifdef RT_TRACE
        DBGF( "SINKRET line %d\n", __LINE__);
        #endif
        return -1;
    }
    /* rewrite both FSInfo sectors with the true free-cluster count */
    {
        unsigned idxs[2];
        int i;
        idxs[0] = s->fsi; idxs[1] = s->fsi_bak;
        for (i = 0; i < 2; i++) {
            unsigned char sect[512];
            unsigned long lba = (unsigned long)idxs[i];
            if (lba >= s->res)
                continue;
            if (s->api->bread_(s->drive, s->part_lba + lba, sect, 1) != 1)
                continue;
            if (i == 0 && memcmp(sect, "RRaA", 4) != 0)
                continue;
            if (i == 1 && memcmp(sect, "rrAa", 4) != 0)
                continue;
            wr32(sect + 0x1E8, (unsigned)(s->numclus - s->rec_count));
            wr32(sect + 0x1EC, 2);
            if (s->api->bwrite_(s->drive, s->part_lba + lba, sect, 1) != 1) {
                msg(s->api, 110, 0, 0);
                #ifdef RT_TRACE
                DBGF( "SINKRET line %d\n", __LINE__);
                #endif
                return -1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* main restore algorithm                                              */
/* ------------------------------------------------------------------ */

#ifdef RT_STATS
static unsigned long st_read_ms, st_inf_ms, st_wri_ms;
static unsigned long long st_next_mb;
static int st_marked;
static int st_calls;
static void st_note(const rt_api *api, unsigned long long done_bytes)
{
    if (!rst_dbg) return;
    if (api->now_ms_ && done_bytes >= st_next_mb) {
        char b[96];
        sprintf(b, "\rSTATS MB=%lu read=%lu inf=%lu wri=%lu ms   ",
                (unsigned long)(done_bytes >> 20), st_read_ms, st_inf_ms, st_wri_ms);
        api->print_(b);
        while (st_next_mb <= done_bytes) st_next_mb += 128ULL << 20;
    }
}
#endif

/* ------------------------------------------------------------------ */
/* Make the disk bootable after a successful restore. The image only
 * carries the partition's own boot sector; the MBR boot code is whatever
 * the disk had: normally FDISK's (RESTOR-CD partitions with fdisk first),
 * but a table-only partitioner or a wiped disk leaves none. Only when the
 * boot-code area (bytes 0..0x1B7) is entirely zero do we install our own
 * loader (mbr/svrpmbr.S); existing code is never replaced. Likewise only
 * missing pieces are filled in: a zero disk signature gets "SVRP", and the
 * restored primary is marked active only if no partition is active.
 * Non-fatal: the data restore already succeeded. */
static void mbr_finalize(const rt_api *api, unsigned drive,
                         unsigned long part_lba)
{
    unsigned char mbr[512];
    int i, any_active = 0, mine = -1, dirty = 0;

    if (api->bread_(drive, 0, mbr, 1) != 1 ||
        mbr[510] != 0x55 || mbr[511] != 0xAA) {
        msg(api, 124, 0, 0);
        return;
    }
    for (i = 0; i < 0x1B8 && !mbr[i]; i++)
        ;
    if (i == 0x1B8) {           /* no boot code at all: install ours. Any
                                   existing code (FDISK's, Sony's MBR.DAT,
                                   a boot manager) is left untouched. */
        memcpy(mbr, svrp_mbr, SVRP_MBR_LEN);
        memset(mbr + SVRP_MBR_LEN, 0, 0x1B8 - SVRP_MBR_LEN);
        dirty = 1;
        msg(api, 122, 0, 0);
    }
    if (!mbr[0x1B8] && !mbr[0x1B9] && !mbr[0x1BA] && !mbr[0x1BB]) {
        memcpy(mbr + 0x1B8, "SVRP", 4);           /* same as v10 */
        dirty = 1;
    }
    for (i = 0; i < 4; i++) {
        unsigned char *e = mbr + 0x1BE + i * 16;
        if (e[0] == 0x80) any_active = 1;
        if (e[4] && rd32(e + 8) == part_lba) mine = i;
    }
    if (!any_active && mine >= 0) {             /* logical drives can't be */
        mbr[0x1BE + mine * 16] = 0x80;
        dirty = 1;
        msg(api, 123, 0, 0);
    }
    if (dirty && api->bwrite_(drive, 0, mbr, 1) != 1)
        msg(api, 124, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Pre-flight image probe (M6 blank-disk chain). Inflate just the head
 * of the first part's stream to learn the image's filesystem type and
 * volume size BEFORE touching the target disk: partitioning and the
 * NTFS pre-format must be decided from the image, not from the user.
 * Detection uses the same boot-sector scan as the streaming sink, so
 * the two can never disagree. */
static int probe_image(const rt_api *api, const char *imgpath,
                       unsigned long *sect_out, int *ntfs_out)
{
    static unsigned char pin[4096];
    static unsigned char pout[32768];
    static tinfl_decompressor pd;
    part_src ps;
    unsigned long in_pos = 0, in_len = 0;
    size_t out_ofs = 0;

    ps.api = api;
    if (part_open(&ps, imgpath, 0) != 0)
        return -1;
    tinfl_init(&pd);
    for (;;) {
        size_t insz, outsz;
        int st;
        if (in_pos >= in_len) {
            in_len = part_read(&ps, pin, sizeof pin);
            in_pos = 0;
            if (!in_len)
                break;              /* EOF: partial window is enough */
        }
        insz = in_len - in_pos;
        outsz = sizeof pout - out_ofs;
        st = tinfl_decompress(&pd, pin + in_pos, &insz, pout,
                              pout + out_ofs, &outsz,
                              TINFL_FLAG_PARSE_ZLIB_HEADER |
                              TINFL_FLAG_HAS_MORE_INPUT);
        in_pos += insz;
        out_ofs += outsz;
        if (st == TINFL_STATUS_DONE || st == TINFL_STATUS_FAILED)
            break;
        if (outsz == 0 && insz == 0)
            break;
        if (out_ofs + 512 >= sizeof pout)
            break;                  /* window full */
    }
    part_close(&ps);
    {
        int ntfs = 0;
        long sk = find_boot(pout, (unsigned)out_ofs, &ntfs);
        if (sk < 0)
            return -1;
        if (ntfs) {
            /* Partition must hold the image's real $MFT extent, which can
             * run one cluster past the VBR's own total (bz570n: runs end
             * at the last cluster, VBR total is sector-rounded). Same
             * parse as sink_geom_ntfs: record 0 sits right after the VBR
             * in the stream. */
            const unsigned char *v = pout + sk;
            unsigned long part = rd32(v + 0x28) + 1;
            unsigned spc = v[0x0D];
            int r = (int)(signed char)v[0x40];
            if (spc && spc <= 128 && r) {
                unsigned CS = spc * 512u;
                unsigned rs = (r < 0) ? (1u << -r) : (unsigned)r * CS;
                if (rs >= 16 && rs <= 1024 &&
                    (unsigned long)(sk + 512 + (long)rs) <= out_ofs) {
                    static unsigned char prec[1024];
                    static nrun pruns[NTFS_MAXRUNS];
                    unsigned long dummy, mend = 0;
                    int n, i;
                    memcpy(prec, v + 512, rs);
                    mft_fixup(prec, rs);
                    n = nrd_data(prec, rs, "", pruns, NTFS_MAXRUNS, &dummy);
                    for (i = 0; n > 0 && i < n; i++)
                        if (pruns[i].lcn != 0xFFFFFFFFUL &&
                            pruns[i].lcn + pruns[i].len > mend)
                            mend = pruns[i].lcn + pruns[i].len;
                    if (mend && mend * (unsigned long)spc + 2 > part)
                        part = mend * (unsigned long)spc + 2;
                }
            }
            *sect_out = part;
        } else {
            unsigned long s16 = rd16(pout + sk + 0x13);
            unsigned long tot = s16 ? s16 : rd32(pout + sk + 0x20);
            if (!tot)
                return -1;
            *sect_out = tot + 1;
        }
        *ntfs_out = ntfs;
        return *sect_out ? 0 : -1;
    }
}

/* Blank-disk partitioning: create primary entry P sized from the image.
 * Only ever touches a table with NO volume entries at all (raw disk, or
 * a disk whose entries are all empty) -- a disk with any existing
 * partition keeps the classic "unknown partition" error instead.
 * Installs the SVRP loader + signature when absent and marks the new
 * entry active: on a blank disk there is nothing to steal the flag from,
 * and the restored volume is the intended boot target. */
static int create_partition(const rt_api *api, unsigned drive, int P,
                            unsigned long part_sect, int ntfs)
{
    unsigned char mbr[512];
    unsigned char *e;
    unsigned long start = 2048, nsect = part_sect;
    int i, z;

    if (P < 1 || P > 4)
        return -1;
    if (api->bread_(drive, 0, mbr, 1) != 1)
        return -1;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        memset(mbr, 0, 446);        /* raw disk: build the table fresh */
    for (i = 0; i < 4; i++)
        if (mbr[446 + i * 16 + 4]) {
            msg(api, 126, 0, 0);
            return -1;              /* not blank: hands off */
        }
    e = mbr + 446 + (P - 1) * 16;
    /*
     * Some images' boot.ini names ARC partition(P) -- NTLDR counts MBR
     * entries, and the core counts DOS volumes, so when asked for volume
     * P > 1 we must also create P-1 preceding primary partitions. They
     * are 16 MB placeholders parked at the front of the disk; the real
     * volume starts after them.
     */
    if (P > 1) {
        unsigned long ph_start = 2048, ph_sect = 32768;
        for (i = 0; i < P - 1; i++) {
            unsigned char *q = mbr + 446 + i * 16;
            q[4] = 0x07;
            q[1] = 0x01; q[2] = 0x01; q[3] = 0x00;
            q[5] = 0xFE; q[6] = 0xFF; q[7] = 0xFF;
            for (z = 0; z < 4; z++) {
                q[8 + z]  = (unsigned char)(ph_start >> (8 * z));
                q[12 + z] = (unsigned char)(ph_sect  >> (8 * z));
            }
            ph_start += ph_sect;
        }
        start = ph_start;
    }
    e[0] = 0x80;
    e[1] = 0x01; e[2] = 0x01; e[3] = 0x00;          /* legacy CHS 0/1/1 */
    e[4] = ntfs ? 0x07 : 0x0C;                      /* NTFS / FAT32-LBA */
    e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;          /* LBA-assist end */
    for (z = 0; z < 4; z++) {
        e[8 + z]  = (unsigned char)(start  >> (8 * z));
        e[12 + z] = (unsigned char)(nsect >> (8 * z));
    }
    for (i = 0; i < 0x1B8 && !mbr[i]; i++)
        ;
    if (i == 0x1B8) {
        memcpy(mbr, svrp_mbr, SVRP_MBR_LEN);
        memset(mbr + SVRP_MBR_LEN, 0, 0x1B8 - SVRP_MBR_LEN);
    }
    if (!mbr[0x1B8] && !mbr[0x1B9] && !mbr[0x1BA] && !mbr[0x1BB])
        memcpy(mbr + 0x1B8, "SVRP", 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (api->bwrite_(drive, 0, mbr, 1) != 1) {
        msg(api, 124, 0, 0);
        return -1;
    }
    {
        mval v[2];
        v[0] = mv_d(P);
        v[1] = mv_d((long)nsect);
        msg(api, 125, v, 2);
    }
    return 0;
}

/* ================================================================== */
/* Interactive RESTOR-CD UI: SONY/VAIO splash + menu. Entered when    */
/* RESTORER runs with no arguments (autoexec.bat). The classic        */
/* command line is untouched for argv callers.                        */
/* ================================================================== */

#include "logo_art.h"

static char ui_buf[160];
static char ui_szbuf[24];

static void ui_line(const rt_api *api, const char *s)
{
    api->print_(s);
    api->print_("\r\n");
}
static void ui_cls(const rt_api *api)
{
    if (api->clrscr_) api->clrscr_();
}
static int ui_key(const rt_api *api)
{
    int c = api->getkey_();
    if (c == 0) c = api->getkey_();      /* extended key: eat the code */
    return c;
}
static void ui_pause(const rt_api *api)
{
    ui_line(api, "");
    ui_line(api, "            Press any key to return to the menu");
    ui_key(api);
}

/* decimal GB string for a sector count (2 TB disks fit in unsigned long) */
static const char *ui_sz(unsigned long sect)
{
    unsigned long g = sect / 1953125UL;
    unsigned f = (unsigned)((sect % 1953125UL) * 10UL / 1953125UL);
    sprintf(ui_szbuf, "%lu.%u GB", g, f);
    return ui_szbuf;
}

static const char *ui_typename(unsigned t)
{
    switch (t) {
    case 0x01: case 0x04: case 0x06: return "FAT";
    case 0x07: return "NTFS";
    case 0x0B: case 0x0C: case 0x0E: return "FAT32";
    default:   return "other";
    }
}

static void ui_art(const rt_api *api, const char *const *lines)
{
    int w = 0, i, pad;
    for (i = 0; lines[i]; i++) {
        int l = (int)strlen(lines[i]);
        if (l > w) w = l;
    }
    pad = (80 - w) / 2;
    if (pad < 0) pad = 0;
    for (i = 0; lines[i]; i++) {
        sprintf(ui_buf, "%*s%s", pad, "", lines[i]);
        ui_line(api, ui_buf);
    }
}

/* Whole-disk sector count. EDD AH=48h is unreliable on some BIOSes
 * (SeaBIOS returns CF=0 but a garbage DAP), so fall back to a probe
 * search using plain LBA reads, which every BIOS gets right. */
static unsigned long ui_disk_sectors(const rt_api *api, unsigned drive)
{
    static unsigned char probe[512];
    unsigned long lo, hi;
    if (api->dsize_) {
        unsigned long n = api->dsize_(drive);
        if (n) return n;
    }
    if (api->bread_(drive, 0, probe, 1) != 1) return 0;
    for (hi = 1024UL; hi < 0x80000000UL; hi *= 2)
        if (api->bread_(drive, hi, probe, 1) != 1) break;
    lo = hi / 2;                          /* lo readable, hi not */
    while (lo + 1 < hi) {
        unsigned long mid = lo + (hi - lo) / 2;
        if (api->bread_(drive, mid, probe, 1) == 1) lo = mid;
        else hi = mid;
    }
    return hi;                            /* first unreadable = count */
}

static int ui_disks(const rt_api *api, unsigned long *sz)
{
    static unsigned char probe[512];
    int n = 0, i;
    for (i = 0; i < 2; i++) {
        sz[i] = 0;
        if (api->bread_((unsigned)(0x80 + i), 0, probe, 1) == 1) {
            n = i + 1;
            sz[i] = ui_disk_sectors(api, (unsigned)(0x80 + i));
        }
    }
    return n;
}

/* list + select a BIOS drive; 0 = ok */
static int ui_pick_disk(const rt_api *api, unsigned *drive)
{
    unsigned long sz[2];
    int n = ui_disks(api, sz), k, i;
    if (!n) { ui_line(api, " No hard disk detected."); return -1; }
    if (n == 1) { *drive = 0x80; return 0; }
    ui_line(api, " Hard disks:");
    for (i = 0; i < n; i++) {
        sprintf(ui_buf, "   %d) %s", i + 1,
                sz[i] ? ui_sz(sz[i]) : "size unknown");
        ui_line(api, ui_buf);
    }
    ui_line(api, " Select disk (1/2):");
    k = ui_key(api);
    if (k == '1')      *drive = 0x80;
    else if (k == '2') *drive = 0x81;
    else return -1;
    return 0;
}

static void ui_table(const rt_api *api, unsigned drive)
{
    static unsigned char mbr[512];
    int i;
    if (api->bread_(drive, 0, mbr, 1) != 1) {
        ui_line(api, " Cannot read MBR.");
        return;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        ui_line(api, " No partition table (raw disk).");
        return;
    }
    ui_line(api, "  Boot  Type   Start        Size");
    for (i = 0; i < 4; i++) {
        const unsigned char *e = mbr + 446 + i * 16;
        if (!e[4]) continue;
        sprintf(ui_buf, "   %c   0x%02X %-6s %10lu  %s",
                e[0] == 0x80 ? '*' : ' ', e[4], ui_typename(e[4]),
                rd32(e + 8), ui_sz(rd32(e + 12)));
        ui_line(api, ui_buf);
    }
}

static int ui_count_vols(const rt_api *api, unsigned drive)
{
    static unsigned char mbr[512];
    int i, n = 0;
    if (api->bread_(drive, 0, mbr, 1) != 1) return -1;
    for (i = 0; i < 4; i++) {
        unsigned t = mbr[446 + i * 16 + 4];
        if (t == 0x07 || t == 0x0B || t == 0x0C) n++;
    }
    return n;
}

/* first SONY.IMG on the CD/data drives (staging layout: <d>:\IMG\SONY.IMG) */
static int ui_find_image(const rt_api *api, char *out)
{
    static const char drv[] = "CDEF";
    int i;
    for (i = 0; i < 4; i++) {
        void *h;
        sprintf(out, "%c:\\IMG\\SONY.IMG", drv[i]);
        h = api->fopen_(out);
        if (h) { api->fclose_(h); return 0; }
        sprintf(out, "%c:\\SONY.IMG", drv[i]);
        h = api->fopen_(out);
        if (h) { api->fclose_(h); return 0; }
    }
    out[0] = 0;
    return -1;
}

/* Blank the MBR: no boot code, no table, no signature. */
static int ui_wipe(const rt_api *api, unsigned drive)
{
    static unsigned char mbr[512];
    memset(mbr, 0, sizeof mbr);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (api->bwrite_(drive, 0, mbr, 1) != 1) {
        msg(api, 124, 0, 0);
        return -1;
    }
    return 0;
}

/* One or two primaries filling the disk, split pct1/(100-pct1).
 * Installs the SVRP loader + signature like create_partition(). */
static int create_table(const rt_api *api, unsigned drive, int ntfs,
                        int nparts, int pct1)
{
    static unsigned char mbr[512];
    unsigned long total, free_sect, sz[2], st[2];
    int i, z;
    total = ui_disk_sectors(api, drive);
    if (!total) {
        ui_line(api, " Cannot read disk size -- use fdisk instead.");
        return -1;
    }
    free_sect = total - 2048;
    sz[1] = 0;
    if (nparts > 1) {
        if (pct1 < 1 || pct1 > 99) pct1 = 50;
        sz[0] = free_sect / 100 * (unsigned long)pct1;
        sz[1] = free_sect - sz[0];
    } else {
        sz[0] = free_sect;
    }
    st[0] = 2048;
    st[1] = 2048 + sz[0];
    memset(mbr, 0, sizeof mbr);
    memcpy(mbr, svrp_mbr, SVRP_MBR_LEN);
    for (i = 0; i < nparts; i++) {
        unsigned char *e = mbr + 446 + i * 16;
        e[0] = (i == 0) ? 0x80 : 0x00;
        e[1] = 0x01; e[2] = 0x01; e[3] = 0x00;
        e[4] = ntfs ? 0x07 : 0x0C;
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
        for (z = 0; z < 4; z++) {
            e[8 + z]  = (unsigned char)(st[i] >> (8 * z));
            e[12 + z] = (unsigned char)(sz[i] >> (8 * z));
        }
    }
    memcpy(mbr + 0x1B8, "SVRP", 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (api->bwrite_(drive, 0, mbr, 1) != 1) {
        msg(api, 124, 0, 0);
        return -1;
    }
    for (i = 0; i < nparts; i++) {
        sprintf(ui_buf, "  Partition %d: %s%s", i + 1, ui_sz(sz[i]),
                i == 0 ? " (active)" : "");
        ui_line(api, ui_buf);
    }
    return 0;
}

static void ui_format(const rt_api *api, unsigned drive, int ntfs, int nparts)
{
    char ds[8], pn[8], a1[8];
    int p;
    if (ntfs) {
        sprintf(ds, "%02X", drive);
        for (p = 1; p <= nparts; p++) {
            sprintf(pn, "%d", p);
            ui_line(api, " Creating NTFS volume (MKENTFS)...");
            api->spawn_("MKENTFS.EXE", ds, pn, "SVRP", "/F");
            ui_cls(api);
        }
    } else {
        for (p = 0; p < nparts; p++) {
            ui_line(api, " Formatting FAT32 -- press ENTER at the label prompt.");
            sprintf(a1, "%c:", 'C' + p);
            api->spawn_("FORMAT.COM", a1, "/U", "/F:32", "/Y");
            ui_cls(api);
        }
    }
}

/* re-enter the classic pipeline with a built command line; returns
 * the restorer's exit code (0 = partition fully written) */
static int ui_restore(const rt_api *api, unsigned drive, int P,
                      const char *img)
{
    static char tgt[8], a0[] = "RESTORER";
    char *argv[3];
    sprintf(tgt, "%d:%d", (int)(drive - 0x80u) + 1, P);
    argv[0] = a0; argv[1] = tgt; argv[2] = (char *)img;
    return rt_main(3, argv, api);
}

/* successful menu-driven recovery: white completion prompt, then a
 * keypress hard-resets the machine (the CLI/INSTALL4 flow keeps its
 * plain exit-code contract and never lands here). */
static void ui_complete(const rt_api *api)
{
    if (api->attr_) api->attr_(0x0F);           /* bright white */
    ui_line(api, " VAIO Recovery complete. Please remove boot disk and restart.");
    ui_line(api, "");
    ui_line(api, " Press any key to restart...");
    if (api->attr_) api->attr_(0x07);
    ui_key(api);
    if (api->reset_)
        api->reset_();                          /* never returns */
}

static void ui_recovery(const rt_api *api)
{
    static char img[512];
    unsigned long img_sect;
    unsigned drive;
    int img_ntfs, k, nv;
    ui_cls(api);
    ui_line(api, " BEGIN RECOVERY");
    if (ui_find_image(api, img) != 0) {
        ui_line(api, " No SONY.IMG found (C:-F:, \\IMG\\SONY.IMG).");
        ui_pause(api);
        return;
    }
    ui_line(api, img);
    if (probe_image(api, img, &img_sect, &img_ntfs) != 0) {
        ui_line(api, " Cannot read the image's boot sector.");
        ui_pause(api);
        return;
    }
    sprintf(ui_buf, " Image volume: %s  %s", ui_sz(img_sect),
            img_ntfs ? "NTFS" : "FAT32");
    ui_line(api, ui_buf);
    if (ui_pick_disk(api, &drive) != 0) { ui_pause(api); return; }
    ui_line(api, "");
    ui_line(api, "  E  restore into EXISTING partition");
    ui_line(api, "  R  RECREATE partition table, then restore");
    ui_line(api, "  any other key: cancel");
    k = ui_key(api);
    if (k == 'E' || k == 'e') {
        nv = ui_count_vols(api, drive);
        if (nv <= 0) {
            ui_line(api, " No NTFS/FAT32 volume on this disk -- choose R.");
            ui_pause(api);
            return;
        }
        sprintf(ui_buf, " Volume number 1-%d (default 1):", nv);
        ui_line(api, ui_buf);
        k = ui_key(api);
        if (k < '1' || k > '0' + nv) k = '1';
        if (ui_restore(api, drive, k - '0', img) == 0) {
            ui_complete(api);
            return;
        }
    } else if (k == 'R' || k == 'r') {
        /* Wipe the table, then rt_main's blank-disk chain does the rest:
         * create_partition + MKENTFS pre-format + restore. Sony XP NTFS
         * images' boot.ini names ARC partition(2), so the volume lands in
         * MBR slot 2 behind a placeholder; FAT32 images are slot-free. */
        int P = img_ntfs ? 2 : 1;
        ui_line(api, " This ERASES the partition table. Type Y to confirm:");
        k = ui_key(api);
        if (k != 'Y' && k != 'y') return;
        if (ui_wipe(api, drive) == 0) {
            if (ui_restore(api, drive, P, img) == 0) {
                ui_complete(api);
                return;
            }
        }
    }
    ui_pause(api);
}

static void ui_partition(const rt_api *api)
{
    unsigned drive;
    int ntfs = 1, nparts = 1, pct = 25, k;
    ui_cls(api);
    ui_line(api, " PARTITION AND FORMAT");
    if (ui_pick_disk(api, &drive) != 0) { ui_pause(api); return; }
    ui_line(api, " Filesystem:  N) NTFS (default)   F) FAT32");
    k = ui_key(api);
    ntfs = (k == 'F' || k == 'f') ? 0 : 1;
    ui_line(api, " Partitions:  1) one (default)    2) two");
    k = ui_key(api);
    nparts = (k == '2') ? 2 : 1;
    if (nparts == 2) {
        ui_line(api, " Split:  1) 10/90   2) 25/75 (default)   3) 50/50");
        k = ui_key(api);
        pct = (k == '1') ? 10 : (k == '3') ? 50 : 25;
    }
    ui_line(api, " This ERASES the whole disk. Type Y to confirm:");
    k = ui_key(api);
    if (k != 'Y' && k != 'y') return;
    if (create_table(api, drive, ntfs, nparts, pct) == 0) {
        ui_format(api, drive, ntfs, nparts);
        ui_line(api, " Done.");
    }
    ui_pause(api);
}

static void ui_boot(const rt_api *api)
{
    ui_cls(api);
    ui_line(api, " Booting from hard disk...");
    if (api->boot_) {
        api->boot_(0x80);          /* never returns on success */
        api->boot_(0x81);
    }
    ui_line(api, " No bootable hard disk found.");
    ui_pause(api);
}

static void ui_credits(const rt_api *api)
{
    static const char *const lines[] = {
        " CREDITS",
        "",
        " SVRP recovery toolchain: design, image research,",
        " NTFS reconstruction, MKENTFS, RESTORER, SVRP MBR",
        " loader and test harnesses by",
        "",
        "    Nikita Ostrander  <ikostra@protonmail.com>",
        "",
        "    Design assistance and test automation:",
        "    qwen3.8-flash-next  (Nous Research Hermes)",
        "",
        " With thanks to:",
        "   Sony Corp.        VAIO recovery media and images",
        "   FreeDOS project   FreeCOM, FDISK, FORMAT, ATAPI stack",
        "   Open Watcom       16-bit C toolchain",
        "   Rich Geldreich    tiny-inflate decompression",
        "   ntfs-3g project   NTFS on-disk documentation",
        "",
        " Command quick reference (quit to DOS prompt):",
        "   restorer <disk:part> <image>      write image",
        "   mkentfs <disk:hex> <part> [lbl]   build NTFS",
        "   fdisk, format                     DOS tools",
        0 };
    int i;
    ui_cls(api);
    for (i = 0; lines[i]; i++) ui_line(api, lines[i]);
    ui_pause(api);
}

static void ui_splash(const rt_api *api)
{
    ui_cls(api);
    if (api->setfont_)
        api->setfont_(LOGO_FONTS, LOGO_NFONTS);
    if (api->attr_) api->attr_(0x0A);           /* bright green SONY/VAIO */
    ui_art(api, LOGO_LINES);
    if (api->attr_) api->attr_(0x07);
    ui_line(api, "        Unlocked Sony Vaio Recovery Tool");
    ui_line(api, "             For Windows XP systems");
    ui_line(api, "");
    if (api->attr_) api->attr_(0x0F);           /* bright white prompt */
    ui_line(api, "              Press a key to continue");
    if (api->attr_) api->attr_(0x07);
    ui_key(api);
}

int rt_menu(const rt_api *api)
{
    static const char *const items[] = {
        "  1  Begin recovery (restore image to hard disk)",
        "  2  Partition and format a hard disk",
        "  3  Show partition table",
        "  4  Credits",
        "  5  Continue booting from hard disk",
        "  6  Quit to DOS prompt",
        0 };
    int k, i;
    ui_splash(api);
    for (;;) {
        ui_cls(api);
        ui_line(api, " ================ SVRP RESTOR-CD ================");
        ui_line(api, "");
        for (i = 0; items[i]; i++) ui_line(api, items[i]);
        ui_line(api, "");
        ui_line(api, " Select 1-6:");
        k = ui_key(api);
        if (k == -1) return 1;         /* EOF: non-interactive input */
        switch (k) {
        case '1': ui_recovery(api); break;
        case '2': ui_partition(api); break;
        case '3': {
            unsigned d;
            if (ui_pick_disk(api, &d) == 0) ui_table(api, d);
            ui_pause(api);
            break;
        }
        case '4': ui_credits(api); break;
        case '5': ui_boot(api); break;
        case '6': case 27: return 0;
        default: break;
        }
    }
}

int rt_main(int argc, char **argv, const rt_api *api)
{
    int firstreaddone = 0;
    const char *target = 0, *imgpath = 0;
    unsigned drive;
    int P, i, argi;
    unsigned long part_lba, part_sect;
    unsigned long img_sect = 0;
    int img_ntfs = 0, created = 0;
    unsigned char part_type;
    static unsigned char inbuf[IN_BUF_SIZE];
    static mz_uint8 dict[TINFL_LZ_DICT_SIZE];
    static tinfl_decompressor decomp;   /* ~11 KB: keep off the real-mode stack */
    static sink_t sink;   /* ~67KB: must not live on the 4KB default DOS stack */
    part_src ps;
    char partpath[512];
    unsigned long in_pos = 0, in_len = 0, section_payload = 0, t0 = 0;
    size_t dict_ofs = 0;
    tinfl_status status = TINFL_STATUS_FAILED;
    int part_no = 0;
    int disc_no = 1;

    if (getenv("RSTDEBUG")) rst_dbg = 1;
    DBG(api, "CP: rt_main start\n");
    /* no arguments at all: interactive RESTOR-CD menu */
    if (argc < 2)
        return rt_menu(api);
    /* 1. arguments: positional <drive:partition> <image-path>, ignore '-flags' */
    for (i = 1, argi = 0; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--debug"))
                rst_dbg = 1;
            continue;
        }
        if (argi == 0)      target = argv[i];
        else if (argi == 1) imgpath = argv[i];
        argi++;
    }
    if (!target || !imgpath) {
        msg(api, 370, 0, 0);
        return 2;
    }
    {
        const char *c = strchr(target, ':');
        if (!c || c == target || !c[1] || target[0] < '0' || target[0] > '9') {
            msg(api, 4, 0, 0);
            return 2;
        }
        drive = 0x80u + (unsigned)(target[0] - '0') - 1u;
        P = atoi(c + 1);
        if (P < 1) {
            msg(api, 4, 0, 0);
            return 2;
        }
    }

    /* messages come from the on-disc catalog when present (spec §6.1) */
    DBG(api, "CP: args parsed\n");
    lng_load(api, argc > 0 ? argv[0] : 0, imgpath);
    DBG(api, "CP: lng loaded\n");
    t0 = api->now_ms_ ? api->now_ms_() : 0;

    /* diagnostic breadcrumb: prove the image file is readable through
     * MSCDEX BEFORE any INT13 traffic (real-hardware critical-error hunt) */
    {
        void *tf = api->fopen_(imgpath);
        static unsigned char tbuf[2048];
        int n = tf ? (int)api->fread_(tf, tbuf, sizeof tbuf) : -1;
        if (tf) api->fclose_(tf);
        {
            char db[96];
            sprintf(db, "CP: preflight open=%s fread=%d\n",
                    tf ? "ok" : "FAIL", n);
            DBG(api, db);
        }
    }

    /* 2. target partition. Probe the image first (cheap: first 32 KiB of
     * stream): a blank disk gets partitioned -- and for NTFS images
     * pre-formatted with MKENTFS -- from the image's own geometry, so
     * the whole chain runs from one command for either filesystem type. */
    DBG(api, "CP: probing image\n");
    if (probe_image(api, imgpath, &img_sect, &img_ntfs) != 0)
        img_sect = 0;       /* unprobeable: classic flow, partition must exist */
    DBG(api, "CP: resolving partition\n");
    if (resolve_partition(api, drive, P, &part_lba, &part_sect, &part_type) != 0) {
        if (!img_sect ||
            create_partition(api, drive, P, img_sect, img_ntfs) != 0 ||
            resolve_partition(api, drive, P, &part_lba, &part_sect, &part_type) != 0) {
            mval v = mv_s(target);
            msg(api, 300, 0, 0);
            msg(api, 62, &v, 1);
            return 3;
        }
        created = 1;
    }
    if (created && img_ntfs) {
        /* The NTFS scatter remaps the image onto the target volume, so the
         * volume must exist first (FAT32 images carry their own metadata
         * and need no pre-format). MKENTFS.EXE ships next to RESTORER on
         * the CD; run it as a child with the force flag so this partition
         * becomes the boot target. */
        char ds[8], pn[8];
        sprintf(ds, "%02X", drive);
        sprintf(pn, "%d", P);
        if (!api->spawn_ ||
            api->spawn_("MKENTFS.EXE", ds, pn, "RESTORE", "/F") != 0) {
            msg(api, 127, 0, 0);
            return 9;
        }
    }
    {
        mval v[2];
        v[0] = mv_d((long)(drive - 0x80u + 1u));
        v[1] = mv_d(P);
        msg(api, 100, v, 2);
    }

    /* 3. first part */
    ps.api = api;
    if (strlen(imgpath) + 4 >= sizeof(partpath)) {
        msg(api, 4, 0, 0);
        return 2;
    }
    strcpy(partpath, imgpath);
    {
        int prc = part_open(&ps, partpath, 0);
        if (prc == -1) {
            mval v = mv_s(partpath);
            msg(api, 300, 0, 0);
            msg(api, 80, &v, 1);
            return 4;
        }
        if (prc == -2) {
            mval v = mv_s(partpath);
            msg(api, 300, 0, 0);
            msg(api, 210, &v, 1);
            return 5;
        }
        DBG(api, "CP: img open ok\n");
        {
            mval vn = mv_s(partpath);
            msg(api, 197, &vn, 1);
        }
    }

    /* 4/5. inflate loop */
    memset(&sink, 0, sizeof(sink));
    sink.stage = stagebuf;
    sink.api = api;
    sink.drive = drive;
    sink.part_lba = part_lba;
    sink.part_type = part_type;
    sink.part_sect = part_sect;
    sink.skip = -1;

    tinfl_init(&decomp);

    for (;;) {
        if (in_pos >= in_len) {
            unsigned n;
            #ifdef RT_STATS
            { unsigned long t0 = api->now_ms_ ? api->now_ms_() : 0;
              n = part_read(&ps, inbuf, IN_BUF_SIZE);
              st_read_ms += (api->now_ms_ ? api->now_ms_() : 0) - t0; }
            #else
            n = part_read(&ps, inbuf, IN_BUF_SIZE);
            #endif
            if (n == 0 && ps.fsize >= 100UL && ps.nextpct > 5u && !ps.done100) {
                char pb[40];
                ps.done100 = 1;
                sprintf(pb, "\r%-15s 100%%\r\n", ps.name);
                if (api->attr_) api->attr_(0x0F);   /* bright white */
                api->print_(pb);
                if (api->attr_) api->attr_(0x07);
            }
            if (!firstreaddone++) {
                char db[64]; sprintf(db, "CP: img first read=%u\n", n);
                DBG(api, db);
            }
            if (n == 0) {
                /* Drain output tinfl owes us from already-consumed input:
                   the last calls may have stopped NEEDS_MORE_OUTPUT with the
                   input buffer exhausted; without this the stream tail
                   (whole records) is silently lost at EOF. */
                while (status != TINFL_STATUS_DONE &&
                       status != TINFL_STATUS_FAILED) {
                    size_t insz0 = 0;
                    size_t outsz0 = TINFL_LZ_DICT_SIZE - dict_ofs;
                    int rc;
                    if (outsz0 == 0)
                        dict_ofs = 0, outsz0 = TINFL_LZ_DICT_SIZE;  /* ring wrap */
                    status = tinfl_decompress(&decomp, inbuf + in_pos, &insz0,
                                              dict, dict + dict_ofs, &outsz0,
                                              TINFL_FLAG_PARSE_ZLIB_HEADER |
                                              TINFL_FLAG_HAS_MORE_INPUT);
                    if (!outsz0)
                        break;              /* nothing owed: needs real input */
                    rc = sink_write(&sink, dict + dict_ofs, (unsigned)outsz0);
                    if (rc != 0) { part_close(&ps); return 8; }
                    dict_ofs += (unsigned)outsz0;
                }
                #ifdef RT_TRACE
                DBGF( "PUMP: part %u EOF, status=%d\n", part_no, (int)status);
                #endif
                /* Commit staged sectors at every part boundary: the user may
                   abandon at the disc prompt (or the chain may end
                   incomplete), and up to STAGE_SECTS sectors of already-
                   inflated records would otherwise never reach the disk. */
                if (sink.seclen && sink_flush(&sink) != 0) {
                    part_close(&ps);
                    return 8;
                }
                part_close(&ps);
                section_payload += (unsigned long)ps.taglen;
                ps.taglen = 0;
                if (status == TINFL_STATUS_DONE)
                    break;
                if (next_part_name(partpath, sizeof(partpath)) != 0) {
                    /* naming chain exhausted but the zlib stream is not
                       finished: the recovery data is incomplete, not corrupt
                       -- more part files must exist on some disc */
                    mval v = mv_s(partpath);
                    msg(api, 300, 0, 0);
                    msg(api, 216, &v, 1);
                    return 6;
                }
                part_no++;
                {
                    int asked = 0;
                    for (;;) {
                        mval vs = mv_s(partpath);
                        int prc = part_open(&ps, partpath, section_payload);
                        if (prc == 0) {
                            msg(api, 197, &vs, 1);
                            break;      /* already on the current disc: no prompt */
                        }
                        if (prc == -2) {
                            msg(api, 300, 0, 0);
                            msg(api, 210, &vs, 1);
                            return 7;
                        }
                        if (!asked) {
                            mval vd = mv_d(++disc_no);
                            msg(api, 190, &vd, 1);
                            if (api->getkey_() < 0) {
                                msg(api, 216, &vs, 1);
                                return 6;   /* no user (host/EOF): stop */
                            }
                            msg(api, 191, 0, 0);
                            asked = 1;
                        } else {
                            /* wrong disc: same slot, ask again */
                            msg(api, 192, &vs, 1);
                            if (api->getkey_() < 0) {
                                msg(api, 216, &vs, 1);
                                return 6;   /* no user (host/EOF): stop */
                            }
                            msg(api, 191, 0, 0);
                        }
                    }
                }
                in_pos = in_len = 0;
                continue;
            }
            in_pos = 0;
            in_len = n;
            section_payload += n;
            #ifdef RT_STATS
            if (rst_dbg && section_payload == (unsigned long)n) msg(api, 193, 0, 0);
            #endif
        }

        if (in_len == in_pos)
            continue;      /* no buffered input: refill first (tinfl with
                              insz=0 can spin in the 16-bit build) */
        {
            size_t insz = in_len - in_pos;
            #ifdef RT_STATS
            #endif
            size_t outsz = TINFL_LZ_DICT_SIZE - dict_ofs;
            #ifdef RT_STATS
            {
                unsigned long t0 = api->now_ms_ ? api->now_ms_() : 0;
                status = tinfl_decompress(&decomp, inbuf + in_pos, &insz,
                                          dict, dict + dict_ofs, &outsz,
                                          TINFL_FLAG_PARSE_ZLIB_HEADER |
                                          TINFL_FLAG_HAS_MORE_INPUT);
                st_inf_ms += (api->now_ms_ ? api->now_ms_() : 0) - t0;
            }
            #else
            status = tinfl_decompress(&decomp, inbuf + in_pos, &insz,
                                      dict, dict + dict_ofs, &outsz,
                                      TINFL_FLAG_PARSE_ZLIB_HEADER |
                                      TINFL_FLAG_HAS_MORE_INPUT);
            #endif
            in_pos += (unsigned)insz;
            if (outsz) {
                int rc;
                #ifdef RT_STATS
                unsigned long t0 = api->now_ms_ ? api->now_ms_() : 0;
                rc = sink_write(&sink, dict + dict_ofs, (unsigned)outsz);
                st_wri_ms += (api->now_ms_ ? api->now_ms_() : 0) - t0;
                #else
                rc = sink_write(&sink, dict + dict_ofs, (unsigned)outsz);
                #endif
                if (rc != 0) {
                    part_close(&ps);
                    return 8;
                }
                dict_ofs += outsz;
                #ifdef RT_STATS
                st_note(api, sink.total_out);
                #endif
                if (dict_ofs == TINFL_LZ_DICT_SIZE)
                    dict_ofs = 0;
            }
        }

        if (status == TINFL_STATUS_DONE)
            break;
        #ifdef RT_TRACE
        DBGF( "PUMP: after tinfl status=%d in_pos=%u in_len=%u\n",
                (int)status, in_pos, in_len);
        #endif
        if (status == TINFL_STATUS_FAILED) {
            mval v = mv_s(partpath);
            msg(api, 300, 0, 0);
            msg(api, 210, &v, 1);
            part_close(&ps);
            return 9;
        }
        /* NEEDS_MORE_INPUT -> outer loop refills/swaps;
           NEEDS_MORE_OUTPUT -> outer loop calls again */
    }

    /* The last part's zlib stream usually hits DONE before the FILE hits
     * EOF (Sony pads part files), so the EOF-triggered 100% line above
     * never fires for it and 'Normal end' would glue onto the 95% line.
     * Close the meter out here too. */
    if (!ps.done100 && ps.fsize >= 100UL && ps.nextpct > 5u) {
        char pb[40];
        sprintf(pb, "\r%-15s 100%%\r\n", ps.name);
        if (api->attr_) api->attr_(0x0F);           /* bright white */
        api->print_(pb);
        if (api->attr_) api->attr_(0x07);
    }
    part_close(&ps);
    if (sink_close(&sink) != 0) {
        msg(api, 300, 0, 0);
        msg(api, 83, 0, 0);
        return 10;
    }
    mbr_finalize(api, drive, part_lba);
    /* Post-restore readback: the scatter is self-consistent only if the
     * VBR at part_lba actually points at a live $MFT.  One RZ46G run
     * latched find_boot onto the wrong VBR (transient bad media read on
     * first cold use of fresh media): MBR, VBR and blobs each looked
     * valid in isolation but referenced three different bases, and the
     * recovery "completed" onto an unbootable disk.  Two sector reads
     * catch every base-mismatch variant: VBR must self-declare its own
     * start, and its $MFT cluster must hold a FILE record. */
    if (img_ntfs && part_lba && part_sect) {
        static unsigned char pc[512];
        int ok = 0;
        if (api->bread_(drive, part_lba, pc, 1) == 1 &&
            memcmp(pc + 3, "NTFS", 4) == 0 &&
            rd32(pc + 0x1C) == part_lba) {
            unsigned long mcl = rd32(pc + 0x30);
            unsigned spc = pc[0x0D];
            if (spc && spc <= 128 && mcl && mcl < part_sect / spc &&
                api->bread_(drive, part_lba + mcl * (unsigned long)spc,
                            pc, 1) == 1 &&
                memcmp(pc, "FILE", 4) == 0)
                ok = 1;
        }
        if (!ok) {
            DBGF("POSTCHECK bad part_lba=%lu part_sect=%lu skip=%ld\n",
                 part_lba, part_sect, sink.skip);
            msg(api, 300, 0, 0);
            msg(api, 111, 0, 0);
            return 11;
        }
    }
    {
        mval v[2];
        v[0].kind = 'f'; v[0].s = 0; v[0].n = 0;
        v[0].f = (double)sink.total_out / 1048576.0;
        msg(api, 3, 0, 0);
        msg(api, 120, v, 1);
        if (api->now_ms_ && t0) {
            unsigned long t1 = api->now_ms_();
            if (t1 > t0) {
                v[1].kind = 'f'; v[1].s = 0; v[1].n = 0;
                v[1].f = v[0].f / ((double)(t1 - t0) / 60000.0);
                msg(api, 121, v + 1, 1);
            }
        }
    }
    return 0;
}
