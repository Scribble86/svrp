/* svrpmbr.S - SVRP master boot record loader (original code, public domain).
 * Classic MBR contract: BIOS loads us at 0:7C00 with DL = boot drive. We
 * relocate to 0:0600, find the active (0x80) partition, load its first
 * sector to 0:7C00 (EDD AH=42h when available, else CHS AH=02h from the
 * entry's CHS fields), check 55AA and jump to it with DL = drive and
 * DS:SI -> the partition entry. Must assemble to <= 440 bytes (0x1B8):
 * the disk signature and partition table follow and are never touched.
 * Build: ./gen_mbr.sh (as --32; ld -Ttext=0x600; objcopy -O binary -j .text)
 */
        .code16
        .text
        .globl _start
_start:
        cli
        xorw    %ax, %ax
        movw    %ax, %ss
        movw    $0x7C00, %sp
        movw    %ax, %ds
        movw    %ax, %es
        sti
        cld
        movw    $0x7C00, %si
        movw    $0x0600, %di
        movw    $256, %cx
        rep movsw
        ljmp    $0, $reloc

reloc:
        movb    %dl, drive
        movw    $0x07BE, %si            /* 0x600 + 0x1BE: partition table */
        movw    $4, %cx
find:
        cmpb    $0x80, (%si)
        je      found
        addw    $16, %si
        loop    find
        movw    $msg_noact, %si
        jmp     fail

found:
        movw    %si, %bp                /* bp -> active entry */
        movb    $4, retries
try:
        movb    drive, %dl
        movw    $0x55AA, %bx
        movb    $0x41, %ah
        int     $0x13
        jc      chs
        cmpw    $0xAA55, %bx
        jne     chs
        testb   $1, %cl                 /* fixed-disk access subset */
        jz      chs
        movw    8(%bp), %ax             /* LBA from the entry */
        movw    %ax, dap_lba
        movw    10(%bp), %ax
        movw    %ax, dap_lba+2
        movw    $dap, %si
        movb    drive, %dl
        movb    $0x42, %ah
        int     $0x13
        jnc     loaded
        jmp     retry
chs:
        movb    drive, %dl
        movb    1(%bp), %dh             /* head */
        movw    2(%bp), %cx             /* sector | cyl */
        movw    $0x7C00, %bx
        movw    $0x0201, %ax
        int     $0x13
        jnc     loaded
retry:
        xorb    %ah, %ah                /* reset and try again */
        movb    drive, %dl
        int     $0x13
        decb    retries
        jnz     try
        movw    $msg_ioerr, %si
        jmp     fail

loaded:
        cmpw    $0xAA55, 0x7DFE
        jne     nosig
        movw    %bp, %si                /* DS:SI -> partition entry */
        movb    drive, %dl
        ljmp    $0, $0x7C00
nosig:
        movw    $msg_nosys, %si
fail:
        lodsb
        testb   %al, %al
        jz      reboot
        movb    $0x0E, %ah
        movw    $0x0007, %bx
        int     $0x10
        jmp     fail
reboot:
        /* Never hlt here: when chain-loaded from DOS (restorer option 5)
         * the IVT still points at live DOS handlers and a halt loop
         * cascades into Invalid Opcode crashes. Wait for a key, then
         * INT 19 (BIOS bootstrap: retries boot order, clean under both
         * BIOS boot and the DOS chain-load path). */
        xorb    %ah, %ah
        int     $0x16
        int     $0x19
halt:
        hlt
        jmp     halt

        .p2align 2
dap:    .byte   0x10, 0
        .word   1                       /* sectors */
        .word   0x7C00, 0               /* buffer 0:7C00 */
dap_lba:
        .long   0, 0
drive:  .byte   0x80
retries: .byte  0
msg_noact: .asciz "SVRP MBR: no active partition"
msg_ioerr: .asciz "SVRP MBR: disk read error"
msg_nosys: .asciz "SVRP MBR: partition not bootable"
