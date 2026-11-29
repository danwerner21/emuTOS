/*
 * DSKYTEST.C - test the 8279 DSKY front panel board on the Mini-M68k
 *
 * Build on the board with Sozobon C:
 *   cc dskytest.c -o dskytest.ttp
 * Run from EmuCON. The argument is the board's port in hex (default 06):
 *   dskytest 06
 *
 * The board, on the ECB bus (port p is at 0xffff8000 + p):
 *   base + 0   8279 data (A0 = 0)
 *   base + 1   8279 command (write) / status (read) (A0 = 1)
 * The 74LS688 compares A7-A1 with DIP switches 1-7 (on = 0). Switches 1-5
 * on and 6-7 off give A7-A3 = 0, A2-A1 = 1: base 0x06.
 *
 * 8279 set-up: encoded scan, 16-character display, left entry, keyboard
 * with 2-key lockout. Scan lines 0-15 drive LC0-LC15 through the two
 * 74ACT138s:
 *   0-7    the 7-segment digits U7-U14 (bit 0 = segment a ... bit 6 = g,
 *          bit 7 = decimal point)
 *   8-15   LEDs D1-D32 (LA0-LA5 against LC8-LC14) and the buzzer
 *          (LA5 against LC15)
 * The keyboard uses scan 0-4 (COL1-COL5) and return lines RL0-RL5
 * (ROW1-ROW6). A key code is CNTL (bit 7), SHIFT (bit 6), scan (bits 5-3),
 * return (bits 2-0). CNTL and SHIFT are the pin levels: 0 = switch closed.
 *
 * The segment and LED anodes are switched by PNP transistors, whose bases
 * U15 (74ACT244, not inverting) drives: a 1 in the display RAM turns a
 * segment off. SEG_ACTIVE_LOW handles that; set it to 0 if U15 becomes an
 * inverting 74ACT240.
 */

#include <stdio.h>
#include <osbind.h>

#define SEG_ACTIVE_LOW  1

#define IO_BASE         0xffff8000L

static long port_data, port_cmd;

#define DATA_REG        (*(unsigned char *)port_data)
#define CMD_REG         (*(unsigned char *)port_cmd)

/* 8279 commands */
#define K_MODE          0x08    /* 000 01 000: 16 chars, left entry, encoded, 2-key lockout */
#define K_CLOCK         (0x20 | 20)     /* 2 MHz / 20 = 100 kHz internal clock */
#define K_READ_FIFO     0x40    /* 010 0 0000 */
#define K_READ_DISP     0x70    /* 011 1 aaaa: auto-increment from address aaaa */
#define K_WRITE_DISP    0x90    /* 100 1 aaaa: auto-increment from address aaaa */
/*
 * Clear: 110 CD2 CD1 CD0 CF CA. CD1-CD0 also set the blanking code, which
 * the 8279 puts on its outputs between digits (while BD is low) and keeps
 * using until the next Clear. Every Clear must carry the blank code for
 * this board's segment polarity, even one that only clears the FIFO;
 * otherwise all segments, LEDs and the buzzer light between digits.
 */
#if SEG_ACTIVE_LOW
#define K_CLEAR         0xde    /* 110 1 11 1 0: display to all ones, clear FIFO */
#define K_CLEAR_FIFO    0xce    /* 110 0 11 1 0: FIFO only, blank code all ones */
#else
#define K_CLEAR         0xd2    /* 110 1 00 1 0: display to all zeros, clear FIFO */
#define K_CLEAR_FIFO    0xc2    /* 110 0 00 1 0: FIFO only, blank code all zeros */
#endif

/* 8279 status */
#define ST_DU           0x80    /* display unavailable (a clear in progress) */
#define ST_SE           0x40
#define ST_OVERRUN      0x20
#define ST_UNDERRUN     0x10
#define ST_FULL         0x08
#define ST_COUNT        0x07

#define SEG_DP          0x80
#define BUZZER_POS      15
#define BUZZER_BIT      0x20

static unsigned char disp[16];          /* 1 = segment / LED on */

static unsigned char hex_seg[16] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07,
    0x7f, 0x6f, 0x77, 0x7c, 0x39, 0x5e, 0x79, 0x71
};

static char seg_name[8] = { 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'p' };

/* Key names by scan (COL1-COL5) and return line (ROW1-ROW6) */
static char *key_name[5][6] = {
    { "D",  "A",  "7",  "4",  "1",  "FW" },
    { "E",  "B",  "8",  "5",  "2",  "0"  },
    { "F",  "C",  "9",  "6",  "3",  "BW" },
    { "BO", "GO", "EX", "DE", "EN", "CL" },
    { "F1", "F2", "F3", "F4", 0,    0    }
};

static int key_hex[5][6] = {
    { 13, 10,  7,  4,  1, -1 },
    { 14, 11,  8,  5,  2,  0 },
    { 15, 12,  9,  6,  3, -1 },
    { -1, -1, -1, -1, -1, -1 },
    { -1, -1, -1, -1, -1, -1 }
};

static long ticks()                     /* 200 Hz system timer */
{
    return *(long *)0x4baL;
}

static void wait_ticks(n)
long n;
{
    long end = ticks() + n;

    while (ticks() < end)
        ;
}

static int key_waiting()                /* a key on the serial console */
{
    return Bconstat(2) != 0;
}

static int get_key()
{
    return (int)(Bconin(2) & 0xff);
}

/* Wait n ticks; returns 1 (and eats the key) if a console key came in */
static int pause_or_key(n)
long n;
{
    long end = ticks() + n;

    while (ticks() < end)
        if (key_waiting()) {
            (void)get_key();
            return 1;
        }
    return 0;
}

static void kcmd(c)
int c;
{
    CMD_REG = c;
}

static int kstatus()
{
    unsigned char c;

    c = CMD_REG;
    return c & 0xff;
}

static void kwrite(d)
int d;
{
    DATA_REG = d;
}

static int kread()
{
    unsigned char c;

    c = DATA_REG;
    return c & 0xff;
}

static int seg_out(x)                   /* logical segments to RAM bits */
int x;
{
#if SEG_ACTIVE_LOW
    return ~x & 0xff;
#else
    return x & 0xff;
#endif
}

/* Wait for a clear to finish; returns 0 if DU never goes away */
static int wait_du()
{
    long end = ticks() + 20;            /* 100 ms; a clear takes ~160 us */

    while (kstatus() & ST_DU)
        if (ticks() > end)
            return 0;
    return 1;
}

static void show()
{
    int i;

    kcmd(K_WRITE_DISP | 0);
    for (i = 0; i < 16; i++)
        kwrite(seg_out(disp[i]));
}

static void disp_clear()
{
    int i;

    for (i = 0; i < 16; i++)
        disp[i] = 0;
}

static void dsky_init()
{
    kcmd(K_CLOCK);
    kcmd(K_MODE);
    kcmd(K_CLEAR);
    if (!wait_du())
        printf("  8279 still busy (DU) 100 ms after a clear\n");
    disp_clear();
    show();
}

/* LED D1-D32: LA0-LA4 carry D1-D25 in fives (LC8-LC12), LA5 D26-D32 (LC8-LC14) */
static void led_where(n, pos, bit)
int n, *pos, *bit;
{
    if (n <= 25) {
        *pos = 8 + (n - 1) % 5;
        *bit = 1 << ((n - 1) / 5);
    } else {
        *pos = 8 + (n - 26);
        *bit = BUZZER_BIT;
    }
}

static void buzzer(on)
int on;
{
    if (on)
        disp[BUZZER_POS] |= BUZZER_BIT;
    else
        disp[BUZZER_POS] &= ~BUZZER_BIT;
    show();
}

static void beep(n)
long n;
{
    buzzer(1);
    wait_ticks(n);
    buzzer(0);
}

/*
 * 1. Is it there? The display RAM is written and read back. Nothing on the
 * bus reads back as the same byte in all patterns.
 */
static void test_presence()
{
    static int pattern[5] = { 0x00, 0xff, 0x55, 0xaa, -1 };
    int p, i, v, want, errors, total = 0;

    printf("\nStatus %02x (expected 00: FIFO empty, no errors)\n", kstatus());

    for (p = 0; p < 5; p++) {
        kcmd(K_WRITE_DISP | 0);
        for (i = 0; i < 16; i++)
            kwrite(pattern[p] >= 0 ? pattern[p] : (i * 0x11 + 0x0f) & 0xff);
        kcmd(K_READ_DISP | 0);
        errors = 0;
        for (i = 0; i < 16; i++) {
            want = pattern[p] >= 0 ? pattern[p] : (i * 0x11 + 0x0f) & 0xff;
            v = kread();
            if (v != want) {
                if (errors < 4)
                    printf("  RAM %2d: wrote %02x, read %02x\n", i, want, v);
                errors++;
            }
        }
        if (pattern[p] >= 0)
            printf("  Pattern %02x: %s\n", pattern[p], errors ? "FAILED" : "ok");
        else
            printf("  Pattern by address: %s\n", errors ? "FAILED" : "ok");
        total += errors;
    }

    if (total)
        printf("Display RAM read back wrong in %d places. The same byte everywhere\n", total);
    else
        printf("8279 answers and its display RAM is good\n");
    show();
}

/* 2. Segments: each segment on all digits, then 8. on each digit in turn */
static void test_segments()
{
    int s, d;

    printf("\nEach segment on all 8 digits (any key stops)\n");
    disp_clear();
    for (s = 0; s < 8; s++) {
        printf("  segment %c\n", seg_name[s]);
        for (d = 0; d < 8; d++)
            disp[d] = 1 << s;
        show();
        if (pause_or_key(160L))
            goto done;
    }

    printf("8. on each digit, left (U7, LC0) to right (U14, LC7)\n");
    for (d = 0; d < 8; d++) {
        disp_clear();
        disp[d] = 0xff;
        printf("  digit %d (U%d)\n", d, 7 + d);
        show();
        if (pause_or_key(120L))
            goto done;
    }

    printf("All segments of all digits on; any key ends\n");
    for (d = 0; d < 8; d++)
        disp[d] = 0xff;
    show();
    (void)get_key();
done:
    disp_clear();
    show();
}

/* 3. Hex digits */
static void test_hex()
{
    int d;

    printf("\nDigits show 01234567; any key for 89AbCdEF\n");
    disp_clear();
    for (d = 0; d < 8; d++)
        disp[d] = hex_seg[d];
    show();
    (void)get_key();
    printf("Digits show 89AbCdEF with all decimal points; any key ends\n");
    for (d = 0; d < 8; d++)
        disp[d] = hex_seg[8 + d] | SEG_DP;
    show();
    (void)get_key();
    disp_clear();
    show();
}

/* 4. LEDs D1-D32 one at a time; the digits show the LED number */
static void test_leds()
{
    int n, pos, bit;

    printf("\nLEDs D1-D32 in turn (any key stops)\n");
    for (n = 1; n <= 32; n++) {
        disp_clear();
        led_where(n, &pos, &bit);
        disp[pos] = bit;
        disp[0] = 0x38;                 /* L */
        disp[1] = 0x5e;                 /* d */
        disp[6] = hex_seg[n / 10];
        disp[7] = hex_seg[n % 10];
        printf("  D%-2d  (LA%d, LC%d)\n", n, n <= 25 ? (n - 1) / 5 : 5, pos);
        show();
        if (pause_or_key(80L))
            break;
    }
    if (n > 32) {
        printf("All LEDs on; any key ends\n");
        disp_clear();
        for (pos = 8; pos < 13; pos++)
            disp[pos] = 0x3f;
        for (pos = 13; pos < 15; pos++)
            disp[pos] = BUZZER_BIT;
        show();
        (void)get_key();
    }
    disp_clear();
    show();
}

/* 5. Buzzer */
static void test_buzzer()
{
    int i;

    printf("\nBuzzer: three beeps, then on until a key\n");
    disp_clear();
    show();
    for (i = 0; i < 3; i++) {
        beep(60L);
        wait_ticks(60L);
    }
    buzzer(1);
    (void)get_key();
    buzzer(0);
}

/* 6. Keyboard: key codes from the FIFO; hex keys scroll into digits 0-5 */
static void test_keyboard()
{
    int st, code, scan, ret, hex, d;
    long last;
    char *name;

    printf("\nPress keys on the panel; a console key ends\n");
    printf("Digits 0-5: hex keys entered (CL clears), digits 6-7: last key code\n");
    kcmd(K_CLEAR_FIFO);
    disp_clear();
    show();

    /*
     * Poll the status once per 200 Hz tick: the 8279 debounces for about
     * 10 ms, so polling faster gains nothing.
     */
    last = ticks();
    while (!key_waiting()) {
        if (ticks() == last)
            continue;
        last = ticks();
        st = kstatus();
        if (st & (ST_OVERRUN | ST_UNDERRUN)) {
            printf("  status %02x:%s%s\n", st,
                   st & ST_OVERRUN ? " FIFO overrun" : "",
                   st & ST_UNDERRUN ? " FIFO underrun" : "");
            kcmd(K_CLEAR_FIFO);
            continue;
        }
        if ((st & ST_COUNT) == 0)
            continue;

        kcmd(K_READ_FIFO);
        code = kread();
        scan = (code >> 3) & 7;
        ret = code & 7;
        name = (scan < 5 && ret < 6) ? key_name[scan][ret] : 0;
        hex = name ? key_hex[scan][ret] : -1;

        printf("  code %02x  COL%d ROW%d  %-3s%s%s\n", code, scan + 1, ret + 1,
               name ? name : "?",
               code & 0x40 ? "" : " +SHIFT",
               code & 0x80 ? "" : " +CTRL");

        if (hex >= 0) {
            for (d = 0; d < 5; d++)
                disp[d] = disp[d + 1];
            disp[5] = hex_seg[hex];
        } else if (scan == 3 && ret == 5) {     /* CL */
            for (d = 0; d < 6; d++)
                disp[d] = 0;
        }
        disp[6] = hex_seg[(code >> 4) & 15];
        disp[7] = hex_seg[code & 15];
        show();
        beep(4L);
    }
    (void)get_key();
    disp_clear();
    show();
}

/*
 * s. Scope loop: status reads and mode writes at the command port, data
 * reads at the data port, nonstop, for a logic probe or scope on the
 * select chain: U22 pin 19, U18 pin 19, 8279 pins 22 (CS), 10 (RD),
 * 11 (WR), 21 (A0).
 */
static void test_scope_loop()
{
    long passes = 0;
    int i;

    printf("\nReading and writing ports %02x-%02x in a loop; any console key stops\n",
           (int)(port_data & 0xff), (int)(port_cmd & 0xff));
    while (!key_waiting()) {
        for (i = 0; i < 64; i++) {
            (void)kstatus();
            kcmd(K_MODE);
            (void)kread();
        }
        passes++;
    }
    (void)get_key();
    printf("  %ld passes; last status %02x\n", passes, kstatus());
}

/*
 * r. Status reads only: nothing is written, so after a reset (and starting
 * the program with -n) this shows whether reads work whatever the writes do.
 * Just after a reset the status should be 00.
 */
static void test_status_only()
{
    int i;

    printf("\nStatus, read 8 times with no writes:");
    for (i = 0; i < 8; i++)
        printf(" %02x", kstatus());
    printf("\n");
}

static int parse_hex(s)
char *s;
{
    int v = 0;

    for ( ; *s; s++) {
        if (*s >= '0' && *s <= '9')
            v = v * 16 + *s - '0';
        else if (*s >= 'a' && *s <= 'f')
            v = v * 16 + *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F')
            v = v * 16 + *s - 'A' + 10;
        else
            return -1;
    }
    return v;
}

main(argc, argv)
int argc;
char *argv[];
{
    long ssp;
    int c, i, port = 0x06, no_init = 0;

    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && (argv[i][1] == 'n' || argv[i][1] == 'N')) {
            no_init = 1;
            continue;
        }
        port = parse_hex(argv[i]);
        if (port < 0 || port > 0xfe || (port & 1)) {
            printf("Usage: dskytest [-n] [port]\n");
            printf("  port: even hex number, 00-fe (default 06)\n");
            printf("  -n:   do not set up the 8279 at the start\n");
            return 1;
        }
    }
    port_data = IO_BASE + port;
    port_cmd = IO_BASE + port + 1;

    ssp = Super(0L);                    /* the ECB I/O space is supervisor only */
    printf("DSKY board at ports %02x (data) and %02x (command/status)\n",
           port, port + 1);
    if (no_init)
        test_status_only();
    else
        dsky_init();

    for (;;) {
        printf("\nDSKY board test\n");
        printf("  1  8279 present: status and display RAM\n");
        printf("  2  Segments\n");
        printf("  3  Hex digits\n");
        printf("  4  LEDs D1-D32\n");
        printf("  5  Buzzer\n");
        printf("  6  Keyboard\n");
        printf("  r  Status reads only (no writes)\n");
        printf("  s  Scope loop: port accesses nonstop\n");
        printf("  i  Initialise the 8279 again\n");
        printf("  q  Quit\n");
        printf("Choice: ");
        c = get_key();
        printf("%c\n", c);

        switch (c) {
        case '1': test_presence(); break;
        case '2': test_segments(); break;
        case '3': test_hex(); break;
        case '4': test_leds(); break;
        case '5': test_buzzer(); break;
        case '6': test_keyboard(); break;
        case 'r': case 'R': test_status_only(); break;
        case 's': case 'S': test_scope_loop(); break;
        case 'i': case 'I': dsky_init(); break;
        case 'q': case 'Q':
            disp_clear();
            show();
            Super(ssp);
            return 0;
        }
    }
}
