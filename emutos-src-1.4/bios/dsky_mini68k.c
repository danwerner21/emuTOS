/*
 * dsky_mini68k.c - DSKY front panel boot messages on the Mini-M68k
 *
 * Copyright (C) 2026 The EmuTOS development team
 *
 * This file is distributed under the GPL, version 2 or at your
 * option any later version.  See doc/license.txt for details.
 */

/*
 * The DSKY front panel is an 8279 keyboard/display controller on the ECB
 * bus, with 8 seven-segment digits, LEDs D1-D32, a beeper and a keypad.
 * If it is there, EmuTOS shows each boot stage on it, so a boot that
 * hangs leaves the stage it stopped in on the panel. LED D31 is lit
 * while EmuTOS boots.
 *
 * The board BIOS has DSKY calls (TRAP #8, 24-31), but EmuTOS replaces the
 * board BIOS, so it drives the 8279 itself, set up the same way:
 *   scan 0-7    the digits, left to right
 *               (bit 0 = segment a ... bit 6 = g, bit 7 = point)
 *   scan 8-15   LEDs D1-D32 and the beeper (bit 5 of scan 15)
 *
 * Two things specific to this board:
 *  - the segment and LED drivers are active low: a 1 in the 8279's
 *    display RAM is off;
 *  - every 8279 Clear command also sets the blanking code, shown between
 *    digits; an all-zero code lights everything (and sounds the beeper),
 *    so each Clear here carries the all-ones code.
 */

/* #define ENABLE_KDEBUG */

#include "emutos.h"
#include "mini68k.h"
#include "version.h"
#include "string.h"

#ifdef MACHINE_MINI68K

#define DSKY_DATA       (*(volatile UBYTE *)MINI68K_ECB_IO(MINI68K_DSKY_PORT))
#define DSKY_CMD        (*(volatile UBYTE *)MINI68K_ECB_IO(MINI68K_DSKY_PORT + 1))

/* 8279 commands */
#define K_MODE          0x08    /* 16 chars, left entry, encoded scan, 2-key lockout */
#define K_CLOCK         (0x20 | 20)     /* 2 MHz oscillator / 20 = 100 kHz */
#define K_READ_DISP     0x70    /* auto-increment from address 0 */
#define K_WRITE_DISP    0x90    /* auto-increment from address 0 */
#define K_CLEAR         0xde    /* display and FIFO; blanking code all ones */

#define ST_DU           0x80    /* display unavailable: a Clear is running */

#define SEG_DP          0x80
#define LED_BUSY_POS    13      /* LED D31: LA5 against LC13 */
#define LED_BUSY_BIT    0x20

/* 7-segment shapes for ' ' .. '_'; lower case is shown as upper case */
static const UBYTE font[64] = {
    0x00, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x20,     /*  !"#$%&' */
    0x39, 0x0f, 0x00, 0x00, 0x00, 0x40, 0x00, 0x52,     /* ()*+,-./ */
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07,     /* 01234567 */
    0x7f, 0x6f, 0x00, 0x00, 0x00, 0x48, 0x00, 0x53,     /* 89:;<=>? */
    0x00, 0x77, 0x7c, 0x39, 0x5e, 0x79, 0x71, 0x3d,     /* @ABCDEFG */
    0x76, 0x30, 0x1e, 0x75, 0x38, 0x37, 0x54, 0x3f,     /* HIJKLMNO */
    0x73, 0x67, 0x50, 0x6d, 0x78, 0x3e, 0x1c, 0x2a,     /* PQRSTUVW */
    0x76, 0x6e, 0x5b, 0x39, 0x64, 0x0f, 0x23, 0x08      /* XYZ[\]^_ */
};

static BOOL dsky_found;
static BOOL dsky_busy;          /* LED D31 lit */

/* Write the 8 digits; LEDs off except the busy LED, beeper off */
static void dsky_show(const UBYTE *digits)
{
    int i;

    DSKY_CMD = K_WRITE_DISP;
    for (i = 0; i < 16; i++) {
        UBYTE b = (i < 8) ? digits[i] : 0;

        if (i == LED_BUSY_POS && dsky_busy)
            b |= LED_BUSY_BIT;
        DSKY_DATA = (UBYTE)~b;  /* active low */
    }
}

/* Up to 8 characters on the digits; a '.' lights the point of the
 * character before it. Text ends at a NUL or, if stop_at_dot, at a '.'.
 */
static void dsky_put(const char *text, BOOL stop_at_dot)
{
    UBYTE digits[8];
    int d = 0, c;

    for (c = 0; c < 8; c++)
        digits[c] = 0;

    for ( ; *text; text++) {
        c = *text;
        if (c == '.') {
            if (stop_at_dot)
                break;
            if (d == 0)
                d = 1;
            digits[d - 1] |= SEG_DP;
            continue;
        }
        if (d == 8)
            break;
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        digits[d++] = (c >= ' ' && c <= '_') ? font[c - ' '] : 0;
    }
    dsky_show(digits);
}

/*
 * Find the panel by writing the 8279's display RAM and reading it back,
 * then set the 8279 up and show the first message.
 */
BOOL mini68k_dsky_init(void)
{
    char msg[9];
    int i, p;
    BOOL ok = TRUE;

    dsky_found = FALSE;
    DSKY_CMD = K_CLOCK;
    DSKY_CMD = K_MODE;
    for (p = 0x55; p <= 0xaa && ok; p += 0x55) {
        DSKY_CMD = K_WRITE_DISP;
        for (i = 0; i < 16; i++)
            DSKY_DATA = (UBYTE)(p ^ i);
        DSKY_CMD = K_READ_DISP;
        for (i = 0; i < 16; i++)
            if (DSKY_DATA != (UBYTE)(p ^ i))
                ok = FALSE;
    }
    KDEBUG(("mini68k_dsky_init(): panel %s\n", ok ? "found" : "not found"));
    if (!ok)
        return FALSE;

    DSKY_CMD = K_CLEAR;
    for (i = 0; i < 30000 && (DSKY_CMD & ST_DU); i++)
        ;
    dsky_found = TRUE;
    dsky_busy = TRUE;

    /* "EtoS 1.4" */
    strcpy(msg, "EtoS ");
    for (i = 0; version[i] && i < 3; i++)
        msg[5 + i] = version[i];
    msg[5 + i] = '\0';
    dsky_put(msg, FALSE);
    return TRUE;
}

BOOL mini68k_dsky_present(void)
{
    return dsky_found;
}

/* A boot stage message; the busy LED stays lit */
void mini68k_dsky_text(const char *text)
{
    if (dsky_found)
        dsky_put(text, FALSE);
}

/* A file name, without its extension (AUTO programs) */
void mini68k_dsky_file(const char *name)
{
    if (dsky_found)
        dsky_put(name, TRUE);
}

/* The end of the boot: a last message, and the busy LED off */
void mini68k_dsky_done(const char *text)
{
    if (dsky_found) {
        dsky_busy = FALSE;
        dsky_put(text, FALSE);
    }
}

/* Panic: "PAnIC" for panic(), "Err" and the number for an exception */
void mini68k_dsky_panic(WORD exception)
{
    char msg[9];

    if (!dsky_found)
        return;
    if (exception <= 0) {
        mini68k_dsky_done("PAnIC");
        return;
    }
    strcpy(msg, "Err     ");
    msg[7] = '0' + exception % 10;
    if (exception >= 10)
        msg[6] = '0' + (exception / 10) % 10;
    if (exception >= 100)
        msg[5] = '0' + exception / 100;
    mini68k_dsky_done(msg);
}

#endif /* MACHINE_MINI68K */
