/*
 * VERAFLSH.C - back up, program and verify the VERA module's flash from
 *              the Mini-M68k (a port of the X16's FLASHVERA procedure)
 *
 * Build on the board with Sozobon C:
 *   cc veraflsh.c -o veraflsh.ttp
 * Run from EmuCON (not under fVDI, not from the desktop):
 *   veraflsh id                 flash chip ID, status, VERA version
 *   veraflsh backup FILE        save the flash's first 128K to FILE
 *   veraflsh program FILE       write FILE (a VERA bitstream) and verify
 *   veraflsh verify FILE        compare the flash with FILE
 *   veraflsh test               how reliable flash reads are, in 3 modes
 *
 * The VERA's SPI controller (registers 0x1E SPI_DATA, 0x1F SPI_CTRL) is
 * normally wired to the SD card socket. With jumper JP1 on the VERA
 * module fitted, its chip select goes to the flash chip that holds the
 * FPGA bitstream (a Winbond W25Q16, JEDEC ID EF 40 15). The FPGA keeps
 * running from the bitstream it loaded at power-on while the flash is
 * rewritten; the new one is loaded at the next power-on.
 *
 * Steps for "program":
 *   1. check the file: size and the iCE40 bitstream signature 7E AA 99 7E
 *   2. ask for JP1 to be fitted; check the flash's JEDEC ID
 *   3. back up the flash to VERAOLD.BIN, unless that file already exists
 *   4. ask for confirmation
 *   5. erase 64K blocks from address 0, program 256-byte pages, verify
 *   6. ask for JP1 to be removed; power-cycle to load the new bitstream
 *
 * If anything fails after the erase has started, the VERA still runs,
 * but it will not start again after power-off until the flash holds a
 * good bitstream: retry, or restore VERAOLD.BIN. Only an external SPI
 * programmer can recover it if the system is switched off first.
 */

#include <stdio.h>
#include <osbind.h>

#define IO_BASE     0xffff8000L
#define VERA        0x80
#define IO(r)       (*(unsigned char *)(IO_BASE + VERA + (r)))

#define V_CTRL      0x05
#define V_DC0       0x09            /* 0x09-0x0c depend on DCSEL */
#define SPI_DATA    0x1e
#define SPI_CTRL    0x1f
#define SPI_BUSY    0x80
#define SPI_SELECT  0x01            /* chip select asserted; fast clock */

/* W25Q16 commands */
#define F_WREN      0x06
#define F_RDSR      0x05
#define F_READ      0x03
#define F_PAGE      0x02
#define F_ERASE64   0xd8
#define F_JEDEC     0x9f
#define F_UNIQUE    0x4b

#define PAGE        256L
#define BLOCK       0x10000L
#define BACKUP_SIZE 0x20000L        /* the bitstream area: two 64K blocks */
#define MIN_SIZE    0x19601L        /* FLASHVERA's minimum: 0x197 pages */
#define MAX_SIZE    0x20000L
#define BACKUP_NAME "VERAOLD.BIN"
#define TRIES       8               /* reads of a chunk until two agree */

static int spi_ok = 1;              /* cleared if a transfer never ends */
static int spi_slow = 0;            /* 1: the 390 kHz SPI clock */
static int mask_ints = 1;           /* 1: interrupts off during transfers */
static long retries;                /* chunk re-reads, since the last reset */

/*
 * Interrupts off and on, as machine code (Sozobon C has no inline
 * assembler): ORI.W #$0700,SR / MOVE.W #$2000,SR; RTS. The program runs
 * in supervisor mode with the interrupt mask at 0.
 */
static short code_off[3] = { 0x007c, 0x0700, 0x4e75 };
static short code_on[3] = { 0x46fc, 0x2000, 0x4e75 };

static void ints_off()
{
    void (*fn)();

    if (mask_ints) {
        fn = (void (*)())code_off;
        (*fn)();
    }
}

static void ints_on()
{
    void (*fn)();

    if (mask_ints) {
        fn = (void (*)())code_on;
        (*fn)();
    }
}

/* EmuTOS's 'VERA' cookie: while *busy is non-zero, EmuTOS leaves the
 * VERA alone (see VERATEST.C) */
#define COOKIE_VERA 0x56455241L
struct vera_cookie {
    int version;
    int reserved;
    unsigned char *busy;
};
static struct vera_cookie *cookie;

static void find_cookie()
{
    long *jar = *(long **)0x5a0L;

    cookie = 0;
    if (jar == 0)
        return;
    for ( ; jar[0] != 0; jar += 2)
        if (jar[0] == COOKIE_VERA) {
            cookie = (struct vera_cookie *)jar[1];
            return;
        }
}

static long ticks()                     /* 200 Hz */
{
    return *(long *)0x4baL;
}

static int get_key()
{
    return (int)(Bconin(2) & 0xff);
}

/*
 * SPI
 */
static int spi_xfer(b)
int b;
{
    unsigned char c;
    int n;

    IO(SPI_DATA) = b;
    for (n = 0; n < 2000; n++)
        if (!(IO(SPI_CTRL) & SPI_BUSY)) {
            c = IO(SPI_DATA);
            return c & 0xff;
        }
    spi_ok = 0;
    return 0xff;
}

static void spi_select()
{
    IO(SPI_CTRL) = spi_slow ? 0x02 : 0;
    IO(SPI_CTRL) = SPI_SELECT | (spi_slow ? 0x02 : 0);
}

static void spi_deselect()
{
    IO(SPI_CTRL) = spi_slow ? 0x02 : 0;
    (void)spi_xfer(0xff);               /* clocks with the chip released */
}

static void send_addr(cmd, addr)
int cmd;
long addr;
{
    spi_select();
    (void)spi_xfer(cmd);
    (void)spi_xfer((int)(addr >> 16) & 0xff);
    (void)spi_xfer((int)(addr >> 8) & 0xff);
    (void)spi_xfer((int)addr & 0xff);
}

static int read_status()
{
    int s;

    spi_select();
    (void)spi_xfer(F_RDSR);
    s = spi_xfer(0xff);
    spi_deselect();
    return s;
}

/* Wait while the flash is busy; 0 on a timeout */
static int wait_ready(timeout_ticks)
long timeout_ticks;
{
    long end = ticks() + timeout_ticks;

    while (read_status() & 0x01)
        if (ticks() > end || !spi_ok)
            return 0;
    return 1;
}

static void write_enable()
{
    spi_select();
    (void)spi_xfer(F_WREN);
    spi_deselect();
}

static void read_flash(addr, buf, count)
long addr, count;
char *buf;
{
    long i;

    ints_off();
    send_addr(F_READ, addr);
    for (i = 0; i < count; i++)
        buf[i] = spi_xfer(0xff);
    spi_deselect();
    ints_on();
}

/*
 * Reads a chunk until two reads in a row agree (at most TRIES reads);
 * 0 if they never did. Re-reads are counted in 'retries'.
 */
static int read_checked(addr, buf, count)
long addr, count;
char *buf;
{
    static char again[4096];
    long i;
    int t, same;

    read_flash(addr, buf, count);
    for (t = 1; t < TRIES; t++) {
        read_flash(addr, again, count);
        same = 1;
        for (i = 0; i < count; i++)
            if (again[i] != buf[i]) {
                same = 0;
                buf[i] = again[i];
            }
        if (same)
            return 1;
        retries++;
    }
    return 0;
}

/* JEDEC ID into id[3]; 1 if it is the W25Q16 */
static int read_jedec(id)
int id[];
{
    spi_select();
    (void)spi_xfer(F_JEDEC);
    id[0] = spi_xfer(0xff);
    id[1] = spi_xfer(0xff);
    id[2] = spi_xfer(0xff);
    spi_deselect();
    return spi_ok && id[0] == 0xef && id[1] == 0x40 && id[2] == 0x15;
}

/* Check the flash is there; prints what it finds */
static int check_flash()
{
    int id[3], s;

    spi_ok = 1;
    if (!read_jedec(id)) {
        if (!spi_ok)
            printf("The VERA's SPI controller never finished a transfer.\n");
        else
            printf("JEDEC ID %02x %02x %02x, expected ef 40 15 (W25Q16).\n",
                   id[0], id[1], id[2]);
        printf("Is JP1 on the VERA module fitted?\n");
        return 0;
    }
    s = read_status();
    printf("Flash: W25Q16 (JEDEC ef 40 15), status %02x\n", s);
    if (s & 0x1c) {
        printf("The flash's block protection bits are set (status bits 2-4):\n");
        printf("it is write protected. Nothing was changed.\n");
        return 0;
    }
    return 1;
}

static void show_version()
{
    int v[4], i;

    IO(V_CTRL) = 63 << 1;               /* DCSEL = 63: version */
    for (i = 0; i < 4; i++)
        v[i] = IO(V_DC0 + i) & 0xff;
    IO(V_CTRL) = 0;
    if (v[0] == 'V')
        printf("Running VERA firmware: %d.%d.%d\n", v[1], v[2], v[3]);
    else
        printf("Running VERA firmware: no version registers\n");
}

static void ask_jp1(fit)
int fit;
{
    if (fit)
        printf("\nFit jumper JP1 on the VERA module now, then press a key.\n");
    else
        printf("\nRemove jumper JP1 from the VERA module now, then press a key.\n");
    (void)get_key();
}

static int confirm(question)
char *question;
{
    int c;

    printf("%s (y/n) ", question);
    c = get_key();
    printf("%c\n", c);
    return c == 'y' || c == 'Y';
}

/*
 * Files
 */
static int file_exists(name)
char *name;
{
    int h = (int)Fopen(name, 0);

    if (h < 0)
        return 0;
    Fclose(h);
    return 1;
}

/* Reads a whole file into a new buffer; *size gets its length */
static char *load_file(name, size)
char *name;
long *size;
{
    int h;
    long n;
    char *buf;

    h = (int)Fopen(name, 0);
    if (h < 0) {
        printf("Cannot open %s\n", name);
        return 0;
    }
    n = Fseek(0L, h, 2);
    Fseek(0L, h, 0);
    if (n < MIN_SIZE || n > MAX_SIZE) {
        printf("%s is %ld bytes; a VERA bitstream is %ld to %ld bytes.\n",
               name, n, MIN_SIZE, MAX_SIZE);
        Fclose(h);
        return 0;
    }
    buf = (char *)Malloc(n);
    if (buf == 0) {
        printf("Not enough memory for %ld bytes\n", n);
        Fclose(h);
        return 0;
    }
    if (Fread(h, n, buf) != n) {
        printf("Cannot read %s\n", name);
        Fclose(h);
        Mfree(buf);
        return 0;
    }
    Fclose(h);
    *size = n;
    return buf;
}

/* The iCE40 bitstream preamble 7E AA 99 7E within the first 256 bytes */
static int check_signature(buf)
char *buf;
{
    int i;

    for (i = 0; i < 252; i++)
        if ((buf[i] & 0xff) == 0x7e && (buf[i + 1] & 0xff) == 0xaa &&
            (buf[i + 2] & 0xff) == 0x99 && (buf[i + 3] & 0xff) == 0x7e)
            return 1;
    return 0;
}

/* Saves the flash's first BACKUP_SIZE bytes to a file */
static int backup(name)
char *name;
{
    static char chunk[4096];
    long addr;
    int h;

    h = (int)Fcreate(name, 0);
    if (h < 0) {
        printf("Cannot create %s\n", name);
        return 0;
    }
    printf("Backing up %ldK of flash to %s ", BACKUP_SIZE / 1024, name);
    retries = 0;
    for (addr = 0; addr < BACKUP_SIZE; addr += 4096L) {
        if (!read_checked(addr, chunk, 4096L)) {
            printf("\nReads of %06lx-%06lx never agreed: backup abandoned\n",
                   addr, addr + 4095L);
            Fclose(h);
            return 0;
        }
        if (Fwrite(h, 4096L, chunk) != 4096L) {
            printf("\nCannot write %s (disk full?)\n", name);
            Fclose(h);
            return 0;
        }
        if ((addr & 0x3fffL) == 0)
            printf(".");
    }
    Fclose(h);
    printf(" done (%ld chunks re-read)\n", retries);
    return spi_ok;
}

/* Compares the flash with buf; returns the number of bytes that differ */
static long verify(buf, size)
char *buf;
long size;
{
    static char chunk[4096];
    long addr, n, i, bad = 0;

    printf("Verifying ");
    retries = 0;
    for (addr = 0; addr < size; addr += n) {
        n = size - addr > 4096L ? 4096L : size - addr;
        if (!read_checked(addr, chunk, n))
            printf("\nReads of %06lx-%06lx never agreed\n", addr, addr + n - 1);
        for (i = 0; i < n; i++)
            if (chunk[i] != buf[addr + i]) {
                if (bad == 0)
                    printf("\nFirst difference at %06lx: flash %02x, file %02x\n",
                           addr + i, chunk[i] & 0xff, buf[addr + i] & 0xff);
                bad++;
            }
        if ((addr & 0x3fffL) == 0)
            printf(".");
    }
    printf(" %s (%ld chunks re-read)\n", bad ? "FAILED" : "OK", retries);
    if (bad)
        printf("%ld bytes differ\n", bad);
    return bad;
}

/* Erases, programs and verifies; 1 on success */
static int write_flash(buf, size)
char *buf;
long size;
{
    long addr, n, i, blocks;

    blocks = (size + BLOCK - 1) / BLOCK;
    printf("Erasing %ld x 64K ", blocks);
    for (i = 0; i < blocks; i++) {
        write_enable();
        send_addr(F_ERASE64, i * BLOCK);
        spi_deselect();
        if (!wait_ready(800L)) {        /* 4 s; typically 0.15 s */
            printf("\nErase of block %ld timed out\n", i);
            return 0;
        }
        printf(".");
    }
    printf(" done\n");

    printf("Programming %ld bytes ", size);
    for (addr = 0; addr < size; addr += n) {
        n = size - addr > PAGE ? PAGE : size - addr;
        write_enable();
        ints_off();
        send_addr(F_PAGE, addr);
        for (i = 0; i < n; i++)
            (void)spi_xfer(buf[addr + i] & 0xff);
        spi_deselect();
        ints_on();
        if (!wait_ready(20L)) {         /* 100 ms; typically 0.7 ms */
            printf("\nProgramming the page at %06lx timed out\n", addr);
            return 0;
        }
        if ((addr & 0x3fffL) == 0)
            printf(".");
    }
    printf(" done\n");

    return verify(buf, size) == 0 && spi_ok;
}

/*
 * Commands
 */

/* Reads the bitstream area twice and counts the bytes that differ */
static long read_twice()
{
    static char a[4096], b[4096];
    long addr, i, diff = 0;

    for (addr = 0; addr < BACKUP_SIZE; addr += 4096L) {
        read_flash(addr, a, 4096L);
        read_flash(addr, b, 4096L);
        for (i = 0; i < 4096L; i++)
            if (a[i] != b[i])
                diff++;
    }
    return diff;
}

/* t: how reliable are reads, and what makes a difference? */
static int cmd_test()
{
    static char *name[3] = {
        "interrupts on,  12.5 MHz SPI",
        "interrupts off, 12.5 MHz SPI",
        "interrupts off, 390 kHz SPI "
    };
    int m;
    long d;

    ask_jp1(1);
    if (check_flash()) {
        printf("Reading %ldK twice in each mode; bytes that differ:\n",
               BACKUP_SIZE / 1024);
        for (m = 0; m < 3; m++) {
            mask_ints = (m > 0);
            spi_slow = (m == 2);
            d = read_twice();
            printf("  %s  %6ld\n", name[m], d);
        }
        mask_ints = 1;
        spi_slow = 0;
        printf("All 0: reads are reliable. Only the first non-zero: the\n");
        printf("timer interrupt's VERA accesses upset SPI reads.\n");
    }
    ask_jp1(0);
    return 0;
}
static int cmd_id()
{
    int i, b;

    show_version();
    ask_jp1(1);
    if (check_flash()) {
        spi_select();
        (void)spi_xfer(F_UNIQUE);
        for (i = 0; i < 4; i++)
            (void)spi_xfer(0xff);
        printf("Unique ID: ");
        for (i = 0; i < 8; i++) {
            b = spi_xfer(0xff);
            printf("%02x", b);
        }
        spi_deselect();
        printf("\n");
    }
    ask_jp1(0);
    return 0;
}

static int cmd_backup(name)
char *name;
{
    int ok;

    if (file_exists(name) && !confirm("The file exists. Overwrite it?"))
        return 1;
    ask_jp1(1);
    ok = check_flash() && backup(name);
    ask_jp1(0);
    return !ok;
}

static int cmd_verify(name)
char *name;
{
    char *buf;
    long size, bad = 1;

    buf = load_file(name, &size);
    if (buf == 0)
        return 1;
    ask_jp1(1);
    if (check_flash())
        bad = verify(buf, size);
    ask_jp1(0);
    Mfree(buf);
    return bad != 0;
}

static int cmd_program(name)
char *name;
{
    char *buf;
    long size;
    int ok = 0, c;

    buf = load_file(name, &size);
    if (buf == 0)
        return 1;
    if (!check_signature(buf)) {
        printf("%s has no iCE40 bitstream signature (7E AA 99 7E).\n", name);
        Mfree(buf);
        return 1;
    }
    printf("%s: %ld bytes, iCE40 bitstream signature found\n", name, size);
    show_version();

    ask_jp1(1);
    if (!check_flash()) {
        ask_jp1(0);
        Mfree(buf);
        return 1;
    }

    if (file_exists(BACKUP_NAME)) {
        /* only trust an old backup that matches the flash now */
        char *old;
        long old_size, bad = 1;

        printf("%s exists: checking it against the flash\n", BACKUP_NAME);
        old = load_file(BACKUP_NAME, &old_size);
        if (old) {
            bad = verify(old, old_size);
            Mfree(old);
        }
        if (bad) {
            printf("%s does not match the flash: delete it and run\n", BACKUP_NAME);
            printf("'program' again to make a new backup. Nothing was changed.\n");
            ask_jp1(0);
            Mfree(buf);
            return 1;
        }
    } else if (!backup(BACKUP_NAME)) {
        printf("Backup failed: nothing was changed.\n");
        ask_jp1(0);
        Mfree(buf);
        return 1;
    }

    printf("\nThe flash will be erased and rewritten. Don't switch off or\n");
    printf("reset until this program says it is finished.\n");
    if (!confirm("Write the new firmware now?")) {
        printf("Nothing was changed.\n");
        ask_jp1(0);
        Mfree(buf);
        return 1;
    }

    for (;;) {
        spi_ok = 1;
        ok = write_flash(buf, size);
        if (ok)
            break;
        printf("\n*** The flash does NOT hold a good bitstream. ***\n");
        printf("Do NOT switch off or reset: the VERA would not start again.\n");
        printf("r = retry, q = quit (then restore %s with 'program'): ", BACKUP_NAME);
        do
            c = get_key();
        while (c != 'r' && c != 'R' && c != 'q' && c != 'Q');
        printf("%c\n", c);
        if (c == 'q' || c == 'Q')
            break;
    }

    ask_jp1(0);
    if (ok) {
        printf("Finished: the new firmware is in the flash and verified.\n");
        printf("Switch the system off and on to load it; VERATEST test 1\n");
        printf("then shows its version.\n");
    }
    Mfree(buf);
    return !ok;
}

static void usage()
{
    printf("Usage: veraflsh id\n");
    printf("       veraflsh backup FILE\n");
    printf("       veraflsh program FILE\n");
    printf("       veraflsh verify FILE\n");
    printf("       veraflsh test\n");
}

main(argc, argv)
int argc;
char *argv[];
{
    long ssp;
    int r, c;

    if (argc < 2 || (argc < 3 && argv[1][0] != 'i' && argv[1][0] != 'I'
                  && argv[1][0] != 't' && argv[1][0] != 'T')) {
        usage();
        return 1;
    }

    ssp = Super(0L);                    /* the ECB I/O space is supervisor only */
    find_cookie();
    if (cookie)
        (*cookie->busy)++;              /* keep EmuTOS off the VERA */

    c = argv[1][0];
    if (c == 'i' || c == 'I')
        r = cmd_id();
    else if (c == 'b' || c == 'B')
        r = cmd_backup(argv[2]);
    else if (c == 'p' || c == 'P')
        r = cmd_program(argv[2]);
    else if (c == 'v' || c == 'V')
        r = cmd_verify(argv[2]);
    else if (c == 't' || c == 'T')
        r = cmd_test();
    else {
        usage();
        r = 1;
    }

    IO(SPI_CTRL) = 0;
    if (cookie)
        (*cookie->busy)--;
    Super(ssp);
    return r;
}
