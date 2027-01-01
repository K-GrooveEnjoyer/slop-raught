/*
 * Everything about the puck that a person might reasonably want to change.
 *
 * ONE VERSIONED STRUCT, ONE NVS ID. Settings arrive in batches over time, and a
 * cell-per-setting scheme means a growing pile of ids, partial writes, and no
 * way to tell a missing setting from a zero one. A single record with a version
 * byte upgrades cleanly: an older struct is recognised, its known fields kept,
 * and the rest filled from defaults.
 *
 * These exist because the alternative is a serial console, which this project's
 * own notes call a developer affordance rather than a product one. Someone
 * building a puck for another person needs to set the wake behaviour and put it
 * in pairing mode without a terminal.
 *
 * Defaults started as the values the firmware shipped with as constants.
 * Version 7 shortened the wake timing; see puck_settings_defaults().
 */

#ifndef PUCK_SETTINGS_H
#define PUCK_SETTINGS_H

#include <stdint.h>
#include <stdbool.h>

/*
 * New fields come out of reserved[], since a record is only read back if its
 * length matches. An older record reads 0 in them, so loading sets defaults.
 *
 *   3 to 5  wake_sound, chime_volume, mode_sound
 *   6       usb_pro2
 *   7       faster press timing, settle and QAM hold; old defaults move over
 *   8       back paddles and QAM mapped by default where still unmapped
 *   9       face_by_position, zero by default
 *   10      usb_pro2_mouse, the last reserved byte. The next field grows
 *           the record, which needs a load that accepts the shorter one.
 *   11      usb_type in that byte, usb_pro2_mouse unused again
 *   12      the reported firmware versions, in the old unlock_mask
 *   13      the Pro Controller 2's major version, in the byte before them
 *   14      all three moved to struct puck_fw, the bytes unused
 *   15      rf_channel in the old usb_pro2_mouse byte
 *   16      gyro_gain in the bytes 14 left unused
 *   17      pad_sticks in the padding byte at the end
 *   18      gyro_gain in tenths over a 1.25 base, the old defaults moved
 *   19      pad_sticks a bit per side; a stored 1 (both) becomes 3. The gl
 *           and gr targets, placed before c, whose stored index moves.
 */
#define PUCK_SETTINGS_VERSION 19

struct puck_settings {
	uint8_t version;

	/* --- waking a sleeping console ------------------------------------ */
	uint8_t wake_enabled;		/* 0 = the chord does nothing */
	uint8_t unlock_enabled;		/* 0 = wake, but do not press anything,
					 * 1 = press over BLE, 2 and 3 = the
					 * wake test, press over USB */
	/*
	 * Versions 12 and 13 kept the reported firmware here, where unlock_mask
	 * was. It moved to struct puck_fw in 14, which needed more room.
	 * From 16, the gyro gain over USB, pitch, roll and yaw, for the
	 * Pro Controller 2 and the Joy-Con pair's right half. In tenths from 18.
	 */
	uint8_t gyro_gain[3];
	uint8_t unlock_presses;		/* how many times to press it */
	uint8_t unlock_delay;		/* reports to wait for the lock screen */
	uint8_t unlock_down;		/* reports a press is held */
	uint8_t unlock_up;		/* reports between presses */
	uint8_t unlock_settle;		/* reports to hold before letting go */
	uint8_t wake_giveup_s;		/* give up and return to RF after this */

	/* --- chords ------------------------------------------------------- */
	uint16_t chord_hold_ms;		/* power-off and mode chords */
	uint16_t wake_hold_ms;		/* the QAM wake button */

	/* --- trackpad mouse ----------------------------------------------- */
	uint8_t mouse_div;		/* pad units per pixel; lower = faster */
	uint8_t mouse_fric;		/* % glide kept per pass after release */

	/* --- haptics ------------------------------------------------------ */
	uint8_t rumble_enabled;
	uint8_t rumble_scale_pct;	/* 200 = the Arduino build's default */

	/*
	 * --- how the pad LOOKS on the console -----------------------------
	 *
	 * The console reads these during its handshake, from the SPI block at
	 * 0x6050, and the device-info reply points it there. Four RGB triples:
	 * body, buttons, left grip, right grip.
	 */
	uint8_t col_body[3];
	uint8_t col_buttons[3];
	uint8_t col_grip_l[3];
	uint8_t col_grip_r[3];

	/*
	 * --- extra buttons ------------------------------------------------
	 *
	 * The four back paddles and QAM have no Pro Controller equivalent, so
	 * each carries a target instead: an index into PAD_TARGETS (0 = leave
	 * it unmapped). This is what the Arduino build resolves through
	 * per-user remap codes; here the choice is simply stored.
	 */
	uint8_t map_l4, map_r4, map_l5, map_r5, map_qam;

	/*
	 * --- chimes, versions 3 to 5 --------------------------------------
	 *
	 * Their notes are records of their own: see puck_melody.h.
	 */
	uint8_t wake_sound;		/* 1 = the wake chime before a wake */
	uint8_t chime_volume;		/* 0..100 for every chime, 100 the
					 * loudest that played clean */
	uint8_t mode_sound;		/* 1 = a chime before the mode chord
					 * reboots into another identity */

	/*
	 * --- version 11 (the byte that was usb_pro2 from version 6) --------
	 *
	 * The controller type, PUCK_TYPE_*, kept until a chord or the config
	 * page picks another. A version 10 usb_pro2 = 1 becomes the Pro
	 * Controller 2, and 0 the Pro Controller with its mouse.
	 */
	uint8_t usb_type;

	/*
	 * --- version 9 ----------------------------------------------------
	 *
	 * How the face buttons reach the console. 0, BY LABEL, A is A. 1, BY
	 * POSITION, each does what the button in its place on a Nintendo
	 * controller does, so the bottom one is B.
	 */
	uint8_t face_by_position;

	/*
	 * --- version 15 (the byte that was usb_pro2_mouse in 10) -----------
	 *
	 * The RF session channel, 2400 + N MHz, which the beacon hands the
	 * Steam Controller. 18 is inside Wi-Fi channel 1, so a busy network
	 * there costs replies; another channel can be clearer.
	 */
	uint8_t rf_channel;

	/*
	 * --- version 17 (the record's padding byte, so its size holds) -----
	 *
	 * As the Pro Controller 2, a touched trackpad moves its side's stick
	 * to where the thumb is. From 18 a bit for each side, PAD_STICK_LEFT
	 * and PAD_STICK_RIGHT, so one pad can stand in for its stick while
	 * the other stays inert. 0 by default.
	 *
	 * The byte's top bit is a switch of its own, CFG_SPY_OFF: set, the
	 * input spy (puck_spy.c) sends nothing. It lives here because the
	 * record has to keep its size; clear, as in every older record, the
	 * spy runs.
	 *
	 * CFG_LOW_LATENCY, the next bit down: set, the RF thread polls the
	 * controller and services USB every RF_FAST_PERIOD_MS on a fixed
	 * deadline instead of sleeping 10 ms after each pass. Only in the
	 * Pro Controller and Pro Controller 2 types; dongle mode, where the
	 * config page and console live, keeps the 10 ms loop. Clear in every
	 * older record.
	 */
	uint8_t pad_sticks;
};

#define PAD_STICK_LEFT	0x01
#define PAD_STICK_RIGHT	0x02
#define CFG_SPY_OFF	0x80
#define CFG_LOW_LATENCY	0x40

/* The controller types, g_cfg.usb_type. */
#define PUCK_TYPE_PRO1		0	/* Switch 1 Pro Controller */
#define PUCK_TYPE_PRO1_MOUSE	1	/* the same, with the trackpad as a USB mouse */
#define PUCK_TYPE_PRO2		2	/* Switch 2 Pro Controller */
#define PUCK_TYPE_PAIR		3	/* Joy-Con pair: right on USB, left on BLE */
#define PUCK_TYPE_MAX		PUCK_TYPE_PAIR

/* A type's name for logs and the console. */
const char *puck_settings_type_name(uint8_t type);

/*
 * THE COLORS OF THE NEWER TYPES, a record of their own (the settings record
 * is full). Each is the four triples a Switch 2 controller's info block
 * carries at 0x13000 + 25: body, buttons, then a highlight (the accent bar
 * on a Joy-Con) and the grips. The Switch 1 Pro Controller's are col_body
 * and col_buttons above: the console uses only those two of its four.
 */
#define PUCK_COLORS_VERSION 2

#define COL_BODY	0
#define COL_BUTTONS	1
#define COL_HIGHLIGHT	2
#define COL_GRIP	3

/*
 * pro2x, since version 2: the five further triples of design format 0x04
 * (ndeadly's design_info.md), which the Pro Controller 2 is now sent as. In it
 * the third of the first four is the backplate, drawn as the band along the
 * icon's top edge, and each stick's ring has its own color. Format 0x01 drew
 * both rings and the band from that one highlight.
 */
#define COLX_TRIG_L	0
#define COLX_TRIG_R	1
#define COLX_CAPS	2
#define COLX_SKIRT_L	3
#define COLX_SKIRT_R	4

struct puck_colors {
	uint8_t version;
	uint8_t pro2[4][3];
	uint8_t jc_l[4][3];
	uint8_t jc_r[4][3];
	uint8_t pro2x[5][3];
};
#define PUCK_COLORS_V1_LEN offsetof(struct puck_colors, pro2x)

extern struct puck_colors g_col;

/*
 * The firmware version the console is told, major, minor and build, over
 * USB and BLE. Accepting a console's update offer raises it. A record of
 * its own, as the colors.
 */
#define PUCK_FW_VERSION 1

struct puck_fw {
	uint8_t version;
	uint8_t pro2[3];
	uint8_t jc[3];
};

extern struct puck_fw g_fw;

/*
 * STICK TUNING, a record of its own (the settings record is full).
 *
 * dz_l, dz_r: a radial deadzone per stick, in % of full travel, 0 for none.
 * See deadzone() in puck_input.c.
 *
 * snap_ms: the snap-back filter's window, 0 for off. A stick let go from far
 * out springs through the middle to the other side for a few milliseconds,
 * and a game reads that as a press the other way. For snap_ms after such a
 * release, readings on the far side are held at the middle. A real move gets
 * through held past snap_pct, or once a thumb has been felt on the stick for
 * snap_thumb_ms of it. See snap_filter().
 *
 * Version 2 kept version 1's two bytes where they were and added the rest.
 * Version 3 made snap_touch, a switch, into snap_thumb_ms. From 4 snap_pct
 * is how far a move has to be held rather than reach, so it starts over.
 * Version 5 turned the logs byte round, set for on, and starts every log off.
 * Version 6 added curve_l and curve_r on the end, so a shorter record is an
 * older one; see switch2_store_load_tune().
 *
 * Version 7 made those the output at half travel, from an exponent.
 *
 * curve_l, curve_r: the response curve per stick, as its output at half
 * travel, in %. See stick_curve() in puck_input.c.
 *
 * Version 8 added everything from trig_l on:
 *
 * trig_l, trig_r: how far a trigger is pulled, in %, before ZL or ZR presses.
 * odz_l, odz_r: an outer deadzone per stick, in %: full output is reached
 * that far short of the stick's edge.
 * axes: AXES_*, a stick's axis inverted, or the two sticks swapped.
 * pad_l, pad_r: PAD_BTN_*, a trackpad as a d-pad or as the face buttons.
 * map2_l4, map2_r4: what L4 and R4 press as a Pro Controller 2, GL and GR
 * by default. In the other types map_l4 and map_r4 apply, as before.
 * turbo_hz: presses a second of a button with turbo on; see switch_pro.c.
 * idle_min: minutes put down and untouched before the controller is turned
 * off, 0 for never.
 * flags: TUNE_SYNC, the RF pass timed against the console's reads, and
 * TUNE_PROFILE_KEYS, the chord that picks a profile from the controller.
 * profile: which of the PUCK_PROFILES is in use.
 */
#define PUCK_TUNE_VERSION 8
#define PUCK_TRIG_PCT 16	/* 40 of 255, the fixed point up to version 7 */
#define PUCK_TURBO_HZ 10
#define PUCK_CURVE_LINEAR 50
#define PUCK_SNAP_PCT 30
#define PUCK_SNAP_THUMB_MS 40

struct puck_tune {
	uint8_t version;
	uint8_t snap_ms;	/* 0 = off */
	uint8_t snap_pct;	/* far-side travel that counts as meant */
	uint8_t snap_thumb_ms;	/* the most to hold with a thumb still felt */
	uint8_t dz_l;		/* left stick deadzone, % */
	uint8_t dz_r;		/* right stick deadzone, % */
	uint8_t record;		/* 1 = the in-game recorder runs; 0 by default */
	uint8_t logs;		/* LOG_*, set to run one. None by default. */
	uint8_t curve_l;	/* left stick, output at half travel, % */
	uint8_t curve_r;	/* right stick, output at half travel, % */
	uint8_t trig_l, trig_r;	/* trigger point, % of the pull */
	uint8_t odz_l, odz_r;	/* outer deadzone, % */
	uint8_t axes;		/* AXES_* */
	uint8_t pad_l, pad_r;	/* PAD_BTN_* */
	uint8_t map2_l4, map2_r4; /* L4 and R4 as a Pro Controller 2 */
	uint8_t turbo_hz;
	uint8_t idle_min;	/* 0 = never */
	uint8_t flags;		/* TUNE_* */
	uint8_t profile;	/* 0..PUCK_PROFILES-1 */
};

#define AXES_INV_LX	0x01
#define AXES_INV_LY	0x02
#define AXES_INV_RX	0x04
#define AXES_INV_RY	0x08
#define AXES_SWAP	0x10

#define PAD_BTN_OFF	0
#define PAD_BTN_DPAD	1	/* a d-pad, on a click */
#define PAD_BTN_FACE	2	/* A, B, X and Y by position, on a click */
#define PAD_BTN_DPAD_TOUCH 3	/* a d-pad, on a touch */
#define PAD_BTN_MAX	3

#define TUNE_SYNC	0x01
#define TUNE_PROFILE_KEYS 0x02	/* the profile chord; off by default */
#define TUNE_BATTERY_FIXED 0x04	/* tell the console "full, on USB power" whatever the controller's battery */

/* Indexes into PAD_TARGETS that the code names; see puck_settings.c. */
#define PAD_TARGET_GL	19
#define PAD_TARGET_GR	20
#define PAD_TARGET_TURBO 22

/*
 * PROFILES: PUCK_PROFILES sets of the settings that change how the controller
 * plays, a record of their own. The live settings are the profile in use;
 * picking another puts them away and takes that one's out. One never used
 * starts as a copy of the one left. Picked from the config page, and with
 * TUNE_PROFILE_KEYS set also with all four back paddles and a d-pad
 * direction: up, right, down, left for 1 to 4.
 */
#define PUCK_PROFILES 4
#define PUCK_PROFILES_VERSION 1

struct puck_prof {
	uint8_t snap_ms, snap_pct, snap_thumb_ms;
	uint8_t dz_l, dz_r, curve_l, curve_r;
	uint8_t trig_l, trig_r, odz_l, odz_r;
	uint8_t axes, pad_l, pad_r;
	uint8_t map_l4, map_r4, map_l5, map_r5, map_qam;
	uint8_t map2_l4, map2_r4;
	uint8_t face_by_position;
	uint8_t pad_sticks;	/* PAD_STICK_LEFT and PAD_STICK_RIGHT only */
	uint8_t turbo_hz;
};

struct puck_profiles {
	uint8_t version;
	uint8_t used;		/* a bit per profile that has been stored */
	struct puck_prof p[PUCK_PROFILES];
};

/*
 * Make profile n the one in use. Applied at once and saved as any setting
 * changed in play is. Returns 0, -EINVAL, or -EBUSY while a command from the
 * config page is running. Safe from the RF thread.
 */
int puck_settings_profile_pick(uint8_t n);

#define PUCK_TUNE_MIN_LEN 8	/* the record up to version 5 */

#define LOG_LATENCY	0x01	/* the latency readout, $lag */
#define LOG_RADIO	0x02	/* the radio link log, $link */
#define LOG_GYRO	0x04	/* the gyro meter's saved session */

extern struct puck_tune g_tune;

static inline bool puck_log_on(uint8_t log)
{
	return (g_tune.logs & log) != 0;
}

/* The live settings. Read freely; change through puck_settings_save(). */
extern struct puck_settings g_cfg;

/*
 * Load from NVS into g_cfg, falling back to defaults for anything a older
 * version did not have. Call once at boot, before anything reads g_cfg.
 */
void puck_settings_init(void);

/* Persist g_cfg. Returns 0 on success. */
int puck_settings_save(void);

/*
 * A setting changed over the input spy's wire in play is only applied: a
 * flash write can hold everything up for tens of ms. It is saved by $save,
 * by an action that restarts the puck, or here, called when the controller
 * turns off or changes type.
 */
void puck_settings_save_pending(void);

/* Restore every field to its shipped default (does not save). */
void puck_settings_defaults(struct puck_settings *s);

/* Print the current settings. Bound to console key 'c'. */
void puck_settings_dump(void);

/*
 * Handle one .$. command line (without the .$.). Replies are wrapped in
 * <<<CFG / CFG>>> markers so a UI can find them among the running firmware.s
 * log output, which never stops.
 */
void puck_settings_command(char *line);

/*
 * The Pro Controller button bit a mapping target selects, or 0 for "none".
 * Targets are indices into the table the config surface offers, so the
 * firmware stays the single authority on what a mapping may be set to.
 */
uint32_t puck_settings_pad_bit(uint8_t target);

#endif /* PUCK_SETTINGS_H */
