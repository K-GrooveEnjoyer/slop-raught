/*
 * Input spy: a copy of what the console is being told, out of a spare pin.
 *
 * The puck's one USB port belongs to the console and its one radio to the
 * Steam Controller, so a PC that wants to show the inputs (an OBS overlay, a
 * log) gets them over a UART instead: TX on pin 006, 460800 8N1, into any
 * 3.3 V USB-serial adapter. tools/input-spy/ holds the PC side. With no
 * adapter attached the bytes go nowhere.
 *
 * An optional second wire, the adapter's TX to pin 008, carries the config
 * page's commands the other way, in play and in every controller type:
 *
 *   $<command>*<crc>\n    the console's $ commands, with the CRC-16 of the
 *                         text between $ and * as four hex digits
 *
 * A line that fails its CRC is dropped. The reply is the text the console
 * would print, cut into packets between the frames below:
 *
 *   0     0xA5
 *   1     0x5C
 *   2     length     1..PUCK_WIRE_MAX
 *   3     seq        counts packets
 *   4..   text
 *   last two         CRC-16 over bytes 2 to the end of the text
 */

#ifndef PUCK_SPY_H
#define PUCK_SPY_H

#include <stdbool.h>
#include <stdint.h>

/*
 * One frame, PUCK_SPY_FRAME_LEN bytes, little-endian:
 *
 *   0     0xA5
 *   1     0x5A
 *   2     flags      PUCK_SPY_F_*
 *   3..5  pad        JC_BTN_* word, as mapped for the console (switch_pro.h)
 *   6..9  steam      TB_* word, the controller's own buttons (puck_input.h)
 *   10..17 lx ly rx ry   s16 each, the sticks the console is given
 *   18    lt         analog trigger, 0..255
 *   19    rt
 *   20    seq        counts frames, so the PC can see a gap
 *   21..22 crc16     CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over
 *                    bytes 2..20. Sixteen bits because the PC may start
 *                    listening mid-frame, and a payload can contain the
 *                    header bytes: an 8-bit check let one such false frame
 *                    in 256 through.
 *
 * Sent when anything changes, at most every PUCK_SPY_PERIOD_MS, and every
 * PUCK_SPY_KEEPALIVE_MS regardless so a late listener gets the state.
 */
#define PUCK_SPY_FRAME_LEN    23
#define PUCK_WIRE_MAX         64
#define PUCK_SPY_PERIOD_MS    4
#define PUCK_SPY_KEEPALIVE_MS 2000

#define PUCK_SPY_F_LIVE 0x01	/* a controller is connected and reporting */
#define PUCK_SPY_F_GL   0x02	/* Pro Controller 2 grip buttons */
#define PUCK_SPY_F_GR   0x04

/* True on the thread that runs commands from the wire. */
bool puck_spy_is_wire(void);

/* Print whether the UART came up and how many frames have gone out. */
void puck_spy_dump(void);

#endif /* PUCK_SPY_H */
