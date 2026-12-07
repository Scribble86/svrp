/*
 * restorer.h — lock-free replacement for Sony BLITTER RESTORER.EXE
 *
 * Portable core shared by the DOS build (restorer_dos.c) and the host
 * test harness (restorer_host.c). All environment interaction goes
 * through the rt_api callback table.
 *
 * Interface (per RESTORER_REPLACEMENT_SPEC.md §2):
 *     RESTORER.EXE <drive:partition> <image-path> [ignored -flags]
 * Exit: 0 = partition fully written; non-zero = abort.
 *
 * User-visible messages come from the on-disc Blitter.lng catalog
 * (numbered `N,text` lines, ';' comments, single-byte codepage) so the
 * replacement speaks the recovery media's language; built-in English
 * fallbacks apply when no catalog is found.
 */
#ifndef RESTORER_H
#define RESTORER_H

typedef struct {
    /* File ops on the CD (Q:) side. */
    void *(*fopen_)(const char *path);
    unsigned (*fread_)(void *h, void *buf, unsigned len); /* bytes read, 0=EOF (unsigned: 32K reads fit) */
    void  (*fclose_)(void *h);

    /* Block ops: drive is the BIOS number (0x80 = first HDD). LBA-based.
     * Return sectors transferred (fewer than requested = failure). */
    int   (*bread_)(unsigned drive, unsigned long lba, void *buf, unsigned nsect);
    int   (*bwrite_)(unsigned drive, unsigned long lba, void *buf, unsigned nsect);

    /* UI. */
    void  (*print_)(const char *msg);
    int   (*getkey_)(void);

    /* monotonic time in ms; NULL or 0 result suppresses the rate message. */
    unsigned long (*now_ms_)(void);

    /* size of an open file in bytes; NULL disables per-disc progress %. */
    unsigned long (*fsize_)(void *h);

    /* Run a helper program to completion (exec-style: prog + up to 4
     * args, NULL-padded). Returns the child's exit code, or -1 if it
     * could not start. NULL = this environment has no child processes. */
    int (*spawn_)(const char *prog, const char *a1, const char *a2,
                  const char *a3, const char *a4);

    /* Whole-disk LBA count for BIOS drive 0x80+n; 0 = unknown. NULL ok. */
    unsigned long (*dsize_)(unsigned drive);

    /* Clear the text screen (menu UI). NULL = no-op. */
    void (*clrscr_)(void);

    /* Chain-load the disk's MBR boot code and transfer control (never
     * returns on success). -1 = no boot sector. NULL ok. */
    int (*boot_)(unsigned drive);

    /* Redefine font cells for the braille splash: npairs (codepoint,
     * braille-pattern) byte pairs. The front end rasterizes each dot of
     * the pattern (2x4 dot grid) into that codepoint's character cell.
     * NULL = no font control; the splash prints raw codes. */
    int (*setfont_)(const unsigned char *pairs, int npairs);

    /* Set the text attribute (CP437-mode color byte, e.g. 0x0A bright
     * green, 0x0F bright white) for all subsequent print_ output;
     * 0x07 restores the default. NULL = monochrome, ignore. */
    void (*attr_)(unsigned char attr);

    /* Hard system reset (jump to the CPU reset vector). Never returns
     * on real hardware; NULL or a returning implementation falls back
     * to the normal menu flow. */
    void (*reset_)(void);
} rt_api;

/* Interactive splash/menu entry (RESTORER with no arguments). */
int rt_menu(const rt_api *api);
int rt_dbg_enabled(void);

/* Returns exit code. argc/argv in exec(2) style (argv[0]=program). */
int rt_main(int argc, char **argv, const rt_api *api);

#endif
