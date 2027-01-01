/*
 * Persisted settings. See puck_settings.h for why this is one struct.
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <errno.h>
#include <math.h>

#include "puck_settings.h"
#include "switch2_store.h"
#include "switch2_usb.h"

/* The version bytes took unlock_mask's place, so nothing after them moved. */
BUILD_ASSERT(offsetof(struct puck_settings, gyro_gain) == 3 &&
	     offsetof(struct puck_settings, unlock_presses) == 6,
	     "the settings record's layout moved");
/* A stored record has to keep its exact length to load. */
BUILD_ASSERT(sizeof(struct puck_settings) == 44,
	     "the settings record changed size");
#include <zephyr/sys/reboot.h>
#include "puck_hid.h"
#include "puck_usb.h"
#include "rf_link.h"
#include "switch_pro_usb.h"
#include "switch2_gatt.h"
#include "puck_melody.h"
#include "puck_wake_timing.h"
#include "puck_input.h"
#include "puck_spy.h"

struct puck_settings g_cfg;
struct puck_colors g_col;
struct puck_fw g_fw;
struct puck_tune g_tune;
static struct puck_profiles g_profs;
static void profiles_load(void);

/* What version 8 added, at its defaults. */
static void puck_tune_v8(struct puck_tune *t)
{
	t->trig_l = PUCK_TRIG_PCT;
	t->trig_r = PUCK_TRIG_PCT;
	t->odz_l = 0;
	t->odz_r = 0;
	t->axes = 0;
	t->pad_l = PAD_BTN_OFF;
	t->pad_r = PAD_BTN_OFF;
	t->map2_l4 = PAD_TARGET_GL;
	t->map2_r4 = PAD_TARGET_GR;
	t->turbo_hz = PUCK_TURBO_HZ;
	t->idle_min = 0;
	t->flags = 0;
	t->profile = 0;
}

static void puck_tune_defaults(struct puck_tune *t)
{
	memset(t, 0, sizeof(*t));
	t->version = PUCK_TUNE_VERSION;
	t->snap_pct = PUCK_SNAP_PCT;
	t->snap_thumb_ms = PUCK_SNAP_THUMB_MS;
	t->curve_l = PUCK_CURVE_LINEAR;
	t->curve_r = PUCK_CURVE_LINEAR;
	puck_tune_v8(t);
}

/* 2.2.0 is the lowest Pro Controller 2 version a console took without
 * offering an update, and the Joy-Con's captured 2.1.4 was offered one.
 * Both start at 3.0.0, where the update offer last left them.
 */
static void puck_fw_defaults(struct puck_fw *f)
{
	static const uint8_t PRO2[3] = { 3, 0, 0 };
	static const uint8_t JC[3] = { 3, 0, 0 };

	f->version = PUCK_FW_VERSION;
	memcpy(f->pro2, PRO2, sizeof(PRO2));
	memcpy(f->jc, JC, sizeof(JC));
}

/*
 * The newer types' colors, body, buttons, highlight and grip. A highlight or
 * grip matching the body draws the controller with no sticks.
 */
/* The format 0x04 colors a version 1 record lacks, so it draws as it did:
 * triggers and both stick rings in the highlight, caps as a real one's.
 */
static void puck_colors_extend(struct puck_colors *c)
{
	static const uint8_t CAPS[3] = { 0x28, 0x28, 0x28 };

	memcpy(c->pro2x[COLX_TRIG_L], c->pro2[COL_HIGHLIGHT], 3);
	memcpy(c->pro2x[COLX_TRIG_R], c->pro2[COL_HIGHLIGHT], 3);
	memcpy(c->pro2x[COLX_CAPS], CAPS, 3);
	memcpy(c->pro2x[COLX_SKIRT_L], c->pro2[COL_HIGHLIGHT], 3);
	memcpy(c->pro2x[COLX_SKIRT_R], c->pro2[COL_HIGHLIGHT], 3);
}

static void puck_colors_defaults(struct puck_colors *c)
{
	static const uint8_t PRO2[4][3] = {
		{ 74, 22, 133 }, { 234, 203, 81 }, { 4, 232, 62 }, { 10, 23, 90 },
	};
	static const uint8_t JC_L[4][3] = {
		{ 48, 74, 180 }, { 67, 176, 42 }, { 232, 192, 34 }, { 74, 61, 128 },
	};
	static const uint8_t JC_R[4][3] = {
		{ 92, 75, 153 }, { 67, 176, 42 }, { 232, 192, 34 }, { 74, 61, 128 },
	};

	c->version = PUCK_COLORS_VERSION;
	memcpy(c->pro2, PRO2, sizeof(PRO2));
	puck_colors_extend(c);
	memcpy(c->jc_l, JC_L, sizeof(JC_L));
	memcpy(c->jc_r, JC_R, sizeof(JC_R));
}

static uint8_t pad_target_index(const char *name);

const char *puck_settings_type_name(uint8_t type)
{
	switch (type) {
	case PUCK_TYPE_PRO1:		return "Pro Controller";
	case PUCK_TYPE_PRO1_MOUSE:	return "Pro Controller + mouse";
	case PUCK_TYPE_PRO2:		return "Pro Controller 2";
	case PUCK_TYPE_PAIR:		return "Joy-Con pair";
	default:			return "unknown";
	}
}

void puck_settings_defaults(struct puck_settings *s)
{
	memset(s, 0, sizeof(*s));
	s->version = PUCK_SETTINGS_VERSION;

	/*
	 * The wake sequence, measured rather than chosen. The lock screen wants
	 * the SAME button pressed repeatedly, B (0x0001) worked first try,
	 * and setting every bit at once does NOT work, because that reads as
	 * many different buttons at once. The delay matters as much: pressing
	 * immediately achieved nothing, because the console had barely woken
	 * and the lock screen was not up yet.
	 */
	s->wake_enabled = 1;
	s->unlock_enabled = 1;
	s->unlock_presses = 4;
	s->unlock_delay = 101;		/* ~3 s */

	/*
	 * Version 7 shortened these, which were 6, 10 and 60. A press of four
	 * reports is still eight reports for the console to see at its 5 ms
	 * link, and the settle only has to cover the last release reaching it.
	 * Together they take about 2.2 s off a wake. The delay above is the
	 * one value measured to fail when shortened.
	 */
	s->unlock_down = 4;		/* ~120 ms, a quick human press */
	s->unlock_up = 5;		/* ~150 ms between presses */
	s->unlock_settle = 15;		/* ~450 ms before releasing the link */
	s->wake_giveup_s = 15;

	/* The chime before a wake. On, because a hold that does something
	 * silent for seconds is indistinguishable from a hold that did nothing.
	 */
	s->wake_sound = 1;

	/* 100 is the loudest a chime is allowed, tuned by ear; see
	 * CHIME_GAIN_MAX in puck_melody.c.
	 */
	s->chime_volume = 100;

	/* A chime before the mode chord reboots, for the same reason as the
	 * wake's: the reboot itself is silent, and the controller drops out.
	 */
	s->mode_sound = 1;

	/* The Pro Controller 2, with the Steam Controller's A where B sits. */
	s->usb_type = PUCK_TYPE_PRO2;
	s->face_by_position = 1;

	/* Chords. The wake is a single button so it needs less of a hold than
	 * a two-handed combination, but not none, waking takes the radio off
	 * RF for seconds, and an accidental brush would drop the controller.
	 */
	s->chord_hold_ms = 2000;
	s->wake_hold_ms = 500;		/* 1000 before version 7 */

	/* The channel the puck has always used. */
	s->rf_channel = 18;

	/* Gyro over USB, in tenths. Yaw at the old 4 felt a little fast. */
	s->gyro_gain[0] = 10;
	s->gyro_gain[1] = 10;
	s->gyro_gain[2] = 27;

	/* Mouse. Lower divisor is faster; friction is the coast after release
	 * only, since the cursor tracks one-to-one while a finger is down.
	 */
	s->mouse_div = 4;
	s->mouse_fric = 85;

	/* Haptics: the decoded amplitude doubled, which is what the Arduino
	 * build shipped as its default rumble strength.
	 */
	s->rumble_enabled = 1;
	s->rumble_scale_pct = 200;

	/*
	 * How the Switch 1 Pro Controller looks on the console, a blue body
	 * with red buttons.
	 */
	s->col_body[0] = 47;
	s->col_body[1] = 75;
	s->col_body[2] = 189;
	s->col_buttons[0] = 255;
	s->col_buttons[1] = 9;
	s->col_buttons[2] = 9;
	s->col_grip_l[0] = s->col_grip_l[1] = s->col_grip_l[2] = 0x32;
	s->col_grip_r[0] = s->col_grip_r[1] = s->col_grip_r[2] = 0x32;

	/* Extra buttons. QAM is Capture. Unmapped before version 8. */
	s->map_l4 = pad_target_index("x");
	s->map_r4 = pad_target_index("a");
	s->map_l5 = pad_target_index("l");
	s->map_r5 = pad_target_index("zr");
	s->map_qam = pad_target_index("capture");
}

/* Version 6 kept an exponent in twentieths. Its presets keep their names. */
static uint8_t curve_from_exponent(uint8_t e20)
{
	switch (e20) {
	case 14: return 75;	/* Aggressive */
	case 20: return PUCK_CURVE_LINEAR;
	case 30: return 35;	/* Relaxed */
	case 40: return 30;	/* Wide */
	case 60: return 25;	/* Extra Wide */
	default:
		return (uint8_t)CLAMP(lroundf(100.0f * powf(0.5f, e20 / 20.0f)),
				      10, 90);
	}
}

void puck_settings_init(void)
{
	struct puck_settings stored;
	bool fw_kept;

	puck_settings_defaults(&g_cfg);

	/* The chime's notes are their own record, loaded here so everything
	 * the config page edits is ready at the same point in boot. So are
	 * the newer types' colors.
	 */
	puck_chime_init();
	if (!switch2_store_load_colors(&g_col, sizeof(g_col)) ||
	    g_col.version != PUCK_COLORS_VERSION) {
		/* A version 1 record is shorter: keep its colors. */
		if (switch2_store_load_colors(&g_col, PUCK_COLORS_V1_LEN) &&
		    g_col.version == 1) {
			puck_colors_extend(&g_col);
			g_col.version = PUCK_COLORS_VERSION;
		} else {
			puck_colors_defaults(&g_col);
		}
	}
	if (!switch2_store_load_tune(&g_tune, PUCK_TUNE_MIN_LEN, sizeof(g_tune)) ||
	    g_tune.version < 1 || g_tune.version > PUCK_TUNE_VERSION) {
		puck_tune_defaults(&g_tune);
	} else if (g_tune.version < PUCK_TUNE_VERSION) {
		if (g_tune.version < 3) {
			/* 2 had a switch here, 1 nothing. Off meant ignore it. */
			g_tune.snap_thumb_ms =
				g_tune.version == 2 && !g_tune.snap_thumb_ms ?
				100 : PUCK_SNAP_THUMB_MS;
		}
		if (g_tune.version < 4) {
			g_tune.snap_pct = PUCK_SNAP_PCT;
		}
		if (g_tune.version < 5) {
			g_tune.record = 0;
			g_tune.logs = 0;
		}
		if (g_tune.version < 6) {
			g_tune.curve_l = PUCK_CURVE_LINEAR;
			g_tune.curve_r = PUCK_CURVE_LINEAR;
		} else {
			g_tune.curve_l = curve_from_exponent(g_tune.curve_l);
			g_tune.curve_r = curve_from_exponent(g_tune.curve_r);
		}
		if (g_tune.version < 8) {
			puck_tune_v8(&g_tune);
		}
		g_tune.version = PUCK_TUNE_VERSION;
	}
	profiles_load();
	fw_kept = switch2_store_load_fw(&g_fw, sizeof(g_fw)) &&
		  g_fw.version == PUCK_FW_VERSION;
	if (!fw_kept) {
		puck_fw_defaults(&g_fw);
	}

	if (!switch2_store_load_settings(&stored, sizeof(stored))) {
		printk("cfg: no stored settings: using defaults\n");
		return;
	}

	if (stored.version == 0 || stored.version > PUCK_SETTINGS_VERSION) {
		/*
		 * Either blank flash or a record from a FUTURE firmware. Both
		 * mean "do not trust these fields"; defaults are already in
		 * place, and overwriting the record now would destroy settings
		 * that a newer build could still read.
		 */
		printk("cfg: stored settings version %u is not usable: "
		       "using defaults\n", stored.version);
		return;
	}

	/*
	 * Take it wholesale, then upgrade what an OLDER version could not have
	 * set. The record keeps its size across versions, so an older one
	 * reads zero in any field added since, and zero is not always the
	 * default.
	 */
	g_cfg = stored;
	if (stored.version < 3) {
		g_cfg.wake_sound = 1;
	}
	if (stored.version < 4) {
		g_cfg.chime_volume = 100;
	}
	if (stored.version < 5) {
		g_cfg.mode_sound = 1;
	}
	if (stored.version < 7) {
		/*
		 * Version 7 changed some defaults. A field still holding the old
		 * default takes the new one; a field someone set by hand keeps
		 * their value.
		 */
		struct puck_settings d;

		puck_settings_defaults(&d);
		if (g_cfg.unlock_down == 6) {
			g_cfg.unlock_down = d.unlock_down;
		}
		if (g_cfg.unlock_up == 10) {
			g_cfg.unlock_up = d.unlock_up;
		}
		if (g_cfg.unlock_settle == 60) {
			g_cfg.unlock_settle = d.unlock_settle;
		}
		if (g_cfg.wake_hold_ms == 1000) {
			g_cfg.wake_hold_ms = d.wake_hold_ms;
		}
	}
	if (stored.version < 8) {
		/* Version 8 mapped the extra buttons. One still unmapped takes
		 * the new default; one someone mapped keeps their choice.
		 */
		struct puck_settings d;

		puck_settings_defaults(&d);
		if (!g_cfg.map_l4) {
			g_cfg.map_l4 = d.map_l4;
		}
		if (!g_cfg.map_r4) {
			g_cfg.map_r4 = d.map_r4;
		}
		if (!g_cfg.map_l5) {
			g_cfg.map_l5 = d.map_l5;
		}
		if (!g_cfg.map_r5) {
			g_cfg.map_r5 = d.map_r5;
		}
		if (!g_cfg.map_qam) {
			g_cfg.map_qam = d.map_qam;
		}
	}
	if (stored.version < 11) {
		/* The byte was usb_pro2: 1 the Pro Controller 2, 0 the Switch
		 * 1 one, which always came with its mouse.
		 */
		g_cfg.usb_type = g_cfg.usb_type ? PUCK_TYPE_PRO2
						: PUCK_TYPE_PRO1_MOUSE;
	}
	if (stored.version < 15) {
		g_cfg.rf_channel = 18;
	}
	if (!fw_kept && stored.version >= 12) {
		/* The versions as 12 and 13 kept them, the major from 13. */
		g_fw.pro2[0] = stored.version >= 13 ? stored.gyro_gain[0] : 1;
		g_fw.pro2[1] = stored.gyro_gain[1];
		g_fw.pro2[2] = 0;
		g_fw.jc[0] = 2;
		g_fw.jc[1] = stored.gyro_gain[2];
		g_fw.jc[2] = 0;
	}
	if (stored.version < 16) {
		struct puck_settings d;

		puck_settings_defaults(&d);
		memcpy(g_cfg.gyro_gain, d.gyro_gain, sizeof(g_cfg.gyro_gain));
	}
	if (stored.version < 17) {
		g_cfg.pad_sticks = 0;
	}
	if (stored.version >= 16 && stored.version < 18) {
		/* Gains moved to tenths, so 8 times the old number */
		static const uint8_t old_def[3] = { 1, 1, 4 };
		struct puck_settings d;

		puck_settings_defaults(&d);
		if (!memcmp(g_cfg.gyro_gain, old_def, sizeof(old_def))) {
			memcpy(g_cfg.gyro_gain, d.gyro_gain, sizeof(g_cfg.gyro_gain));
		} else {
			for (int k = 0; k < 3; k++) {
				g_cfg.gyro_gain[k] = MIN(g_cfg.gyro_gain[k] * 8, 100);
			}
		}
	}
	if (stored.version < 19 && g_cfg.pad_sticks) {
		/* 17 and 18 had one switch for both pads. */
		g_cfg.pad_sticks = PAD_STICK_LEFT | PAD_STICK_RIGHT;
	}
	if (stored.version == 18) {
		/* In 18 C came right after "right", where gl is now. */
		uint8_t *const map[] = { &g_cfg.map_l4, &g_cfg.map_r4,
					 &g_cfg.map_l5, &g_cfg.map_r5,
					 &g_cfg.map_qam };

		for (int k = 0; k < (int)ARRAY_SIZE(map); k++) {
			if (*map[k] == pad_target_index("gl")) {
				*map[k] = pad_target_index("c");
			}
		}
	}
	g_cfg.pad_sticks &= PAD_STICK_LEFT | PAD_STICK_RIGHT | CFG_SPY_OFF |
			    CFG_LOW_LATENCY;
	g_cfg.version = PUCK_SETTINGS_VERSION;
	printk("cfg: settings loaded (version %u)\n", stored.version);
}

static volatile bool g_unsaved;

/* --- profiles ------------------------------------------------------------ */

static void prof_capture(struct puck_prof *p)
{
	p->snap_ms = g_tune.snap_ms;
	p->snap_pct = g_tune.snap_pct;
	p->snap_thumb_ms = g_tune.snap_thumb_ms;
	p->dz_l = g_tune.dz_l;
	p->dz_r = g_tune.dz_r;
	p->curve_l = g_tune.curve_l;
	p->curve_r = g_tune.curve_r;
	p->trig_l = g_tune.trig_l;
	p->trig_r = g_tune.trig_r;
	p->odz_l = g_tune.odz_l;
	p->odz_r = g_tune.odz_r;
	p->axes = g_tune.axes;
	p->pad_l = g_tune.pad_l;
	p->pad_r = g_tune.pad_r;
	p->map_l4 = g_cfg.map_l4;
	p->map_r4 = g_cfg.map_r4;
	p->map_l5 = g_cfg.map_l5;
	p->map_r5 = g_cfg.map_r5;
	p->map_qam = g_cfg.map_qam;
	p->map2_l4 = g_tune.map2_l4;
	p->map2_r4 = g_tune.map2_r4;
	p->face_by_position = g_cfg.face_by_position;
	p->pad_sticks = g_cfg.pad_sticks & (PAD_STICK_LEFT | PAD_STICK_RIGHT);
	p->turbo_hz = g_tune.turbo_hz;
}

static void prof_apply(const struct puck_prof *p)
{
	g_tune.snap_ms = p->snap_ms;
	g_tune.snap_pct = p->snap_pct;
	g_tune.snap_thumb_ms = p->snap_thumb_ms;
	g_tune.dz_l = p->dz_l;
	g_tune.dz_r = p->dz_r;
	g_tune.curve_l = p->curve_l;
	g_tune.curve_r = p->curve_r;
	g_tune.trig_l = p->trig_l;
	g_tune.trig_r = p->trig_r;
	g_tune.odz_l = p->odz_l;
	g_tune.odz_r = p->odz_r;
	g_tune.axes = p->axes;
	g_tune.pad_l = p->pad_l;
	g_tune.pad_r = p->pad_r;
	g_cfg.map_l4 = p->map_l4;
	g_cfg.map_r4 = p->map_r4;
	g_cfg.map_l5 = p->map_l5;
	g_cfg.map_r5 = p->map_r5;
	g_cfg.map_qam = p->map_qam;
	g_tune.map2_l4 = p->map2_l4;
	g_tune.map2_r4 = p->map2_r4;
	g_cfg.face_by_position = p->face_by_position;
	g_cfg.pad_sticks = (uint8_t)((g_cfg.pad_sticks &
				      ~(PAD_STICK_LEFT | PAD_STICK_RIGHT)) |
				     (p->pad_sticks &
				      (PAD_STICK_LEFT | PAD_STICK_RIGHT)));
	g_tune.turbo_hz = p->turbo_hz;
}

static void profiles_load(void)
{
	if (!switch2_store_load_profiles(&g_profs, sizeof(g_profs)) ||
	    g_profs.version != PUCK_PROFILES_VERSION) {
		memset(&g_profs, 0, sizeof(g_profs));
		g_profs.version = PUCK_PROFILES_VERSION;
	}
	if (g_tune.profile >= PUCK_PROFILES) {
		g_tune.profile = 0;
	}
}

/* The live settings are the profile in use, so it is stored from them. */
static int profiles_save(void)
{
	prof_capture(&g_profs.p[g_tune.profile]);
	g_profs.used |= (uint8_t)(1u << g_tune.profile);
	g_profs.version = PUCK_PROFILES_VERSION;
	return switch2_store_save_profiles(&g_profs, sizeof(g_profs));
}

/* Put the live settings away and take profile n's out. No flash. */
static void profile_switch(uint8_t n)
{
	prof_capture(&g_profs.p[g_tune.profile]);
	g_profs.used |= (uint8_t)(1u << g_tune.profile);
	if (g_profs.used & (1u << n)) {
		prof_apply(&g_profs.p[n]);
	}
	g_tune.profile = n;
}

int puck_settings_save(void)
{
	g_unsaved = false;
	g_cfg.version = PUCK_SETTINGS_VERSION;
	g_col.version = PUCK_COLORS_VERSION;
	g_fw.version = PUCK_FW_VERSION;
	g_tune.version = PUCK_TUNE_VERSION;
	if (switch2_store_save_settings(&g_cfg, sizeof(g_cfg)) ||
	    switch2_store_save_colors(&g_col, sizeof(g_col)) ||
	    switch2_store_save_tune(&g_tune, sizeof(g_tune)) ||
	    profiles_save() ||
	    switch2_store_save_debug() ||
	    switch2_store_save_fw(&g_fw, sizeof(g_fw))) {
		g_unsaved = true;
		return -EIO;
	}
	return 0;
}

void puck_settings_save_pending(void)
{
	if (g_unsaved) {
		(void)puck_settings_save();
	}
}

/* After a command changed settings: save, or in play over the wire, later */
static int cfg_commit(void)
{
	if (puck_spy_is_wire() && !puck_usb_has_dongle()) {
		g_unsaved = true;
		return 0;
	}
	return puck_settings_save();
}

void puck_settings_dump(void)
{
	printk("\n--- settings (version %u) ---\n", g_cfg.version);
	printk("  wake        : %s  presses=%u\n",
	       g_cfg.wake_enabled ? "enabled" : "DISABLED", g_cfg.unlock_presses);
	printk("  chimes      : wake %s, mode switch %s, volume=%u (gain %d)\n",
	       g_cfg.wake_sound ? "on" : "off", g_cfg.mode_sound ? "on" : "off",
	       g_cfg.chime_volume, puck_chime_gain());
	for (int id = 0; id < PUCK_CHIME_COUNT; id++) {
		printk("  chime %s: %u notes\n", puck_chime_name(id),
		       puck_chime_get(id)->count);
	}
	printk("  wake timing : delay=%u down=%u up=%u settle=%u reports, "
	       "give up after %us\n",
	       g_cfg.unlock_delay, g_cfg.unlock_down, g_cfg.unlock_up,
	       g_cfg.unlock_settle, g_cfg.wake_giveup_s);
	printk("  chords      : hold=%ums  wake hold=%ums\n",
	       g_cfg.chord_hold_ms, g_cfg.wake_hold_ms);
	printk("  type        : %s\n", puck_settings_type_name(g_cfg.usb_type));
	printk("  face buttons: by %s\n",
	       g_cfg.face_by_position ? "position (Nintendo layout)" :
					"label");
	printk("  mouse       : div=%u (lower is faster)  friction=%u%%\n",
	       g_cfg.mouse_div, g_cfg.mouse_fric);
	printk("  rumble      : %u%% of decoded amplitude\n",
	       g_cfg.rumble_scale_pct);
}

/*
 * THE MACHINE-READABLE SIDE.
 *
 * The console is shared with a firmware printing RF counters and heartbeats
 * constantly, so a UI cannot just read whatever comes back: the human dump
 * arrives interleaved with log lines and split across chunk boundaries. So
 * every reply is wrapped in markers and each value is one key=value line, and a
 * reader can find its answer in the noise without the firmware going quiet.
 *
 * Commands are lines beginning with '$', which leaves the single-keypress
 * shortcuts untouched:
 *
 *   $get              dump all settings as key=value
 *   $fields           dump each setting's range and default
 *   $status           mode, bonds, console, USB identity
 *   $set <key> <val>  change one setting, applied and saved immediately
 *   $defaults         restore shipped defaults and save
 *   $action <what>    pair, factory, reboot, usbmode, bootloader
 *   $chime <what>     the wake chime's notes; see cfg_chime()
 *
 * Values are decimal, or hex with a 0x prefix.
 */
#define CFG_BEGIN "<<<CFG"
#define CFG_END   "CFG>>>"
/*
 * What an extra button can be mapped to.
 *
 * The four back paddles and QAM have no Pro Controller equivalent, so each one
 * carries an index into this table. Index 0 is deliberately "unmapped", that
 * is what they have always been, and an arbitrary default would be worse than
 * nothing. The values are the Pro Controller's own button bits.
 */
static const struct {
	const char *name;
	uint32_t bit;
} PAD_TARGETS[] = {
	{ "none",    0 },
	{ "a",       1u << 3 },
	{ "b",       1u << 2 },
	{ "x",       1u << 1 },
	{ "y",       1u << 0 },
	{ "l",       1u << 22 },
	{ "r",       1u << 6 },
	{ "zl",      1u << 23 },
	{ "zr",      1u << 7 },
	{ "minus",   1u << 8 },
	{ "plus",    1u << 9 },
	{ "lstick",  1u << 11 },
	{ "rstick",  1u << 10 },
	{ "home",    1u << 12 },
	{ "capture", 1u << 13 },
	{ "up",      1u << 17 },
	{ "down",    1u << 16 },
	{ "left",    1u << 19 },
	{ "right",   1u << 18 },
	/* JC_BTN_GL and JC_BTN_GR: the Pro Controller 2's grip buttons. New
	 * targets go on the end, so a stored index keeps its meaning. GL and GR
	 * came first in the input-spy build, so C follows them here.
	 */
	{ "gl",      1u << 25 },
	{ "gr",      1u << 26 },
	{ "c",       1u << 24 },	/* JC_BTN_C, Switch 2 types only */
	/* Presses nothing. Held, the next button pressed has its turbo turned
	 * on or off; see switch_pro_track(). PAD_TARGET_TURBO.
	 */
	{ "turbo",   0 },
};

BUILD_ASSERT(ARRAY_SIZE(PAD_TARGETS) == PAD_TARGET_TURBO + 1);

#define PAD_TARGET_MAX (ARRAY_SIZE(PAD_TARGETS) - 1)

static uint8_t pad_target_index(const char *name)
{
	for (uint8_t i = 0; i < ARRAY_SIZE(PAD_TARGETS); i++) {
		if (!strcmp(PAD_TARGETS[i].name, name)) {
			return i;
		}
	}
	return 0;
}

uint32_t puck_settings_pad_bit(uint8_t target)
{
	return target <= PAD_TARGET_MAX ? PAD_TARGETS[target].bit : 0;
}


struct cfg_field {
	const char *key;
	void *val;
	uint8_t bytes;		/* 1 or 2 */
	uint16_t min, max;
	uint8_t mask;		/* nonzero: the setting is these bits of the byte, read as 0 or 1 */
};

/* One table drives get, set and validation, adding a setting here is enough. */
static const struct cfg_field CFG_FIELDS[] = {
	{ "wake.enabled",     &g_cfg.wake_enabled,     1, 0, 1 },
	{ "wake.unlock",      &g_cfg.unlock_enabled,   1, 0, 3 },
	{ "wake.sound",       &g_cfg.wake_sound,       1, 0, 1 },
	{ "chime.volume",     &g_cfg.chime_volume,     1, 0, 100 },
	{ "chime.mode",       &g_cfg.mode_sound,       1, 0, 1 },
	{ "usb.type",         &g_cfg.usb_type,         1, 0, PUCK_TYPE_MAX },
	{ "face.position",    &g_cfg.face_by_position, 1, 0, 1 },
	{ "fw.pro2.major",    &g_fw.pro2[0],           1, 0, 255 },
	{ "fw.pro2.minor",    &g_fw.pro2[1],           1, 0, 255 },
	{ "fw.pro2.build",    &g_fw.pro2[2],           1, 0, 255 },
	{ "fw.joycon.major",  &g_fw.jc[0],             1, 0, 255 },
	{ "fw.joycon.minor",  &g_fw.jc[1],             1, 0, 255 },
	{ "fw.joycon.build",  &g_fw.jc[2],             1, 0, 255 },
	{ "wake.presses",     &g_cfg.unlock_presses,   1, 1, 20 },
	{ "wake.delay",       &g_cfg.unlock_delay,     1, 0, 255 },
	{ "wake.press_time",  &g_cfg.unlock_down,      1, 1, 255 },
	{ "wake.gap",         &g_cfg.unlock_up,        1, 1, 255 },
	{ "wake.settle",      &g_cfg.unlock_settle,    1, 0, 255 },
	{ "wake.give_up_s",   &g_cfg.wake_giveup_s,    1, 5, 240 },
	{ "wake.hold_ms",     &g_cfg.wake_hold_ms,     2, 100, 10000 },
	{ "chord.hold_ms",    &g_cfg.chord_hold_ms,    2, 250, 10000 },
	{ "mouse.speed",      &g_cfg.mouse_div,        1, 1, 255 },
	{ "mouse.glide",      &g_cfg.mouse_fric,       1, 0, 99 },
	{ "rf.channel",       &g_cfg.rf_channel,       1, 2, 80 },
	{ "gyro.pitch",       &g_cfg.gyro_gain[0],     1, 0, 100 },
	{ "gyro.roll",        &g_cfg.gyro_gain[1],     1, 0, 100 },
	{ "gyro.yaw",         &g_cfg.gyro_gain[2],     1, 0, 100 },
	{ "pad.stick.left",   &g_cfg.pad_sticks,       1, 0, 1, PAD_STICK_LEFT },
	{ "pad.stick.right",  &g_cfg.pad_sticks,       1, 0, 1, PAD_STICK_RIGHT },
	{ "spy.off",          &g_cfg.pad_sticks,       1, 0, 1, CFG_SPY_OFF },
	{ "latency.low",      &g_cfg.pad_sticks,       1, 0, 1, CFG_LOW_LATENCY },
	{ "stick.deadzone.left",  &g_tune.dz_l,    1, 0, 40 },
	{ "stick.deadzone.right", &g_tune.dz_r,    1, 0, 40 },
	{ "stick.curve.left",  &g_tune.curve_l,    1, 10, 90 },
	{ "stick.curve.right", &g_tune.curve_r,    1, 10, 90 },
	{ "stick.snap_ms",    &g_tune.snap_ms,         1, 0, 100 },
	{ "stick.snap_pct",   &g_tune.snap_pct,        1, 10, 100 },
	{ "stick.snap_thumb_ms", &g_tune.snap_thumb_ms, 1, 0, 100 },
	{ "trigger.left",     &g_tune.trig_l,          1, 2, 100 },
	{ "trigger.right",    &g_tune.trig_r,          1, 2, 100 },
	{ "stick.outer.left", &g_tune.odz_l,           1, 0, 30 },
	{ "stick.outer.right", &g_tune.odz_r,          1, 0, 30 },
	{ "stick.invert.lx",  &g_tune.axes, 1, 0, 1, AXES_INV_LX },
	{ "stick.invert.ly",  &g_tune.axes, 1, 0, 1, AXES_INV_LY },
	{ "stick.invert.rx",  &g_tune.axes, 1, 0, 1, AXES_INV_RX },
	{ "stick.invert.ry",  &g_tune.axes, 1, 0, 1, AXES_INV_RY },
	{ "stick.swap",       &g_tune.axes, 1, 0, 1, AXES_SWAP },
	{ "pad.buttons.left", &g_tune.pad_l,           1, 0, PAD_BTN_MAX },
	{ "pad.buttons.right", &g_tune.pad_r,          1, 0, PAD_BTN_MAX },
	{ "turbo.rate",       &g_tune.turbo_hz,        1, 4, 20 },
	{ "idle.off_min",     &g_tune.idle_min,        1, 0, 60 },
	{ "latency.sync",     &g_tune.flags, 1, 0, 1, TUNE_SYNC },
	{ "profile.hotkey",   &g_tune.flags, 1, 0, 1, TUNE_PROFILE_KEYS },
	{ "battery.fixed",    &g_tune.flags, 1, 0, 1, TUNE_BATTERY_FIXED },
	{ "log.sticks",       &g_tune.record,          1, 0, 1 },
	{ "log.latency",      &g_tune.logs, 1, 0, 1, LOG_LATENCY },
	{ "log.radio",        &g_tune.logs, 1, 0, 1, LOG_RADIO },
	{ "log.gyro",         &g_tune.logs, 1, 0, 1, LOG_GYRO },
	{ "debug.log",        &switch2_store_debug,    1, 0, 1 },
	{ "rumble.enabled",   &g_cfg.rumble_enabled,   1, 0, 1 },
	{ "rumble.strength",  &g_cfg.rumble_scale_pct, 1, 0, 255 },
	{ "color.body.r",     &g_cfg.col_body[0],      1, 0, 255 },
	{ "color.body.g",     &g_cfg.col_body[1],      1, 0, 255 },
	{ "color.body.b",     &g_cfg.col_body[2],      1, 0, 255 },
	{ "color.buttons.r",  &g_cfg.col_buttons[0],   1, 0, 255 },
	{ "color.buttons.g",  &g_cfg.col_buttons[1],   1, 0, 255 },
	{ "color.buttons.b",  &g_cfg.col_buttons[2],   1, 0, 255 },
	/* The newer types' four triples each, in their own record (g_col) */
#define COLOR_FIELD(key, rgb)					\
	{ key ".r", &(rgb)[0], 1, 0, 255 },			\
	{ key ".g", &(rgb)[1], 1, 0, 255 },			\
	{ key ".b", &(rgb)[2], 1, 0, 255 }
	COLOR_FIELD("color.pro2.body",      g_col.pro2[COL_BODY]),
	COLOR_FIELD("color.pro2.buttons",   g_col.pro2[COL_BUTTONS]),
	COLOR_FIELD("color.pro2.highlight", g_col.pro2[COL_HIGHLIGHT]),
	COLOR_FIELD("color.pro2.grip",      g_col.pro2[COL_GRIP]),
	COLOR_FIELD("color.pro2.trigl",     g_col.pro2x[COLX_TRIG_L]),
	COLOR_FIELD("color.pro2.trigr",     g_col.pro2x[COLX_TRIG_R]),
	COLOR_FIELD("color.pro2.caps",      g_col.pro2x[COLX_CAPS]),
	COLOR_FIELD("color.pro2.skirtl",    g_col.pro2x[COLX_SKIRT_L]),
	COLOR_FIELD("color.pro2.skirtr",    g_col.pro2x[COLX_SKIRT_R]),
	COLOR_FIELD("color.jcl.body",       g_col.jc_l[COL_BODY]),
	COLOR_FIELD("color.jcl.buttons",    g_col.jc_l[COL_BUTTONS]),
	COLOR_FIELD("color.jcl.highlight",  g_col.jc_l[COL_HIGHLIGHT]),
	COLOR_FIELD("color.jcl.grip",       g_col.jc_l[COL_GRIP]),
	COLOR_FIELD("color.jcr.body",       g_col.jc_r[COL_BODY]),
	COLOR_FIELD("color.jcr.buttons",    g_col.jc_r[COL_BUTTONS]),
	COLOR_FIELD("color.jcr.highlight",  g_col.jc_r[COL_HIGHLIGHT]),
	COLOR_FIELD("color.jcr.grip",       g_col.jc_r[COL_GRIP]),
#undef COLOR_FIELD
	{ "map.l4",           &g_cfg.map_l4,           1, 0, PAD_TARGET_MAX },
	{ "map.r4",           &g_cfg.map_r4,           1, 0, PAD_TARGET_MAX },
	{ "map.l5",           &g_cfg.map_l5,           1, 0, PAD_TARGET_MAX },
	{ "map.r5",           &g_cfg.map_r5,           1, 0, PAD_TARGET_MAX },
	{ "map.qam",          &g_cfg.map_qam,          1, 0, PAD_TARGET_MAX },
	{ "map.pro2.l4",      &g_tune.map2_l4,         1, 0, PAD_TARGET_MAX },
	{ "map.pro2.r4",      &g_tune.map2_r4,         1, 0, PAD_TARGET_MAX },
};

static uint16_t field_get(const struct cfg_field *f)
{
	if (f->mask) {
		return (*(uint8_t *)f->val & f->mask) ? 1 : 0;
	}
	return f->bytes == 2 ? *(uint16_t *)f->val : *(uint8_t *)f->val;
}

static void field_set(const struct cfg_field *f, uint16_t v)
{
	if (f->mask) {
		uint8_t *b = f->val;

		*b = v ? (uint8_t)(*b | f->mask) : (uint8_t)(*b & ~f->mask);
	} else if (f->bytes == 2) {
		*(uint16_t *)f->val = v;
	} else {
		*(uint8_t *)f->val = (uint8_t)v;
	}
}

/*
 * Describe every field and every mapping target.
 *
 * The config screen needs ranges to build its sliders and names to fill its
 * mapping menus. It could carry its own copy of both, but then a firmware that
 * moved a limit would be silently mismatched with the page in front of it,
 * so the firmware says what it accepts and the page renders whatever it is
 * told. Fetched once; $get carries only values.
 */
static void cfg_emit_fields(void)
{
	printk("%s\n", CFG_BEGIN);
	for (size_t i = 0; i < ARRAY_SIZE(CFG_FIELDS); i++) {
		printk("field=%s,%u,%u\n", CFG_FIELDS[i].key,
		       CFG_FIELDS[i].min, CFG_FIELDS[i].max);
	}
	for (size_t i = 0; i < ARRAY_SIZE(PAD_TARGETS); i++) {
		printk("target=%u,%s\n", (unsigned)i, PAD_TARGETS[i].name);
	}
	printk("%s\n", CFG_END);
}

/* The version and every value, inside a reply block. */
static void cfg_emit_values(void)
{
	printk("version=%u\nprofile=%u\n", g_cfg.version, g_tune.profile + 1);
	for (size_t i = 0; i < ARRAY_SIZE(CFG_FIELDS); i++) {
		printk("%s=%u\n", CFG_FIELDS[i].key,
		       field_get(&CFG_FIELDS[i]));
	}
}

static void cfg_emit_all(void)
{
	printk("%s\n", CFG_BEGIN);
	cfg_emit_values();
	printk("%s\n", CFG_END);
}

static bool parse_val(const char *s, uint32_t *out);

/* $profile [n]: pick a profile, and answer with the one in use and every
 * value, since most of them have just changed. $profile copy n stores the
 * settings in use as profile n too, and stays with the one in use.
 */
static void cfg_profile(const char *arg)
{
	uint32_t n;

	while (*arg == ' ') {
		arg++;
	}
	printk("%s\n", CFG_BEGIN);
	if (!strncmp(arg, "copy ", 5)) {
		if (!parse_val(arg + 5, &n) || n < 1 || n > PUCK_PROFILES) {
			printk("error=profile must be 1..%u\n", PUCK_PROFILES);
		} else {
			prof_capture(&g_profs.p[n - 1]);
			g_profs.used |= (uint8_t)(1u << (n - 1));
			if (cfg_commit()) {
				printk("error=could not save\n");
			} else {
				printk("ok=copied\ncopied=%u\n", (unsigned)n);
			}
		}
	} else if (*arg) {
		if (!parse_val(arg, &n) || n < 1 || n > PUCK_PROFILES) {
			printk("error=profile must be 1..%u\n", PUCK_PROFILES);
			printk("%s\n", CFG_END);
			return;
		}
		if (n - 1 != g_tune.profile) {
			profile_switch((uint8_t)(n - 1));
			if (cfg_commit()) {
				printk("error=could not save\n");
			}
		}
	}
	printk("profiles=%u\nprofiles.used=%u\nunsaved=%u\n", PUCK_PROFILES,
	       g_profs.used | (1u << g_tune.profile), g_unsaved);
	cfg_emit_values();
	printk("%s\n", CFG_END);
}

/*
 * Restore and report in ONE block. Two blocks for one command would leave a
 * reader that pairs replies with commands permanently one behind, every
 * later answer would belong to the previous question.
 */
static void cfg_restore_defaults(void)
{
	puck_settings_defaults(&g_cfg);
	puck_tune_defaults(&g_tune);
	memset(&g_profs, 0, sizeof(g_profs));
	puck_colors_defaults(&g_col);
	puck_fw_defaults(&g_fw);
	switch2_store_debug = 0;

	printk("%s\n", CFG_BEGIN);
	if (cfg_commit()) {
		printk("error=could not save\n");
	} else {
		printk("ok=defaults\nunsaved=%u\n", g_unsaved);
	}
	cfg_emit_values();
	printk("%s\n", CFG_END);
}

/* Parse a decimal or 0x-prefixed value. Returns false if it is not a number. */
static bool parse_val(const char *s, uint32_t *out)
{
	uint32_t v = 0;
	int base = 10;

	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
		if (!*s) {
			return false;
		}
	}
	for (; *s; s++) {
		int d;

		if (*s >= '0' && *s <= '9') {
			d = *s - '0';
		} else if (base == 16 && *s >= 'a' && *s <= 'f') {
			d = *s - 'a' + 10;
		} else if (base == 16 && *s >= 'A' && *s <= 'F') {
			d = *s - 'A' + 10;
		} else {
			return false;
		}
		v = v * (uint32_t)base + (uint32_t)d;
		if (v > 0xFFFF) {
			return false;
		}
	}
	*out = v;
	return true;
}

static void cfg_set(char *args)
{
	char *key = args;
	char *val;
	uint32_t v;

	while (*key == ' ') {
		key++;
	}
	val = key;
	while (*val && *val != ' ') {
		val++;
	}
	if (!*val) {
		printk("%s\nerror=usage: $set <key> <value>\n%s\n", CFG_BEGIN,
		       CFG_END);
		return;
	}
	*val++ = '\0';
	while (*val == ' ') {
		val++;
	}

	if (!parse_val(val, &v)) {
		printk("%s\nerror=not a number: %s\n%s\n", CFG_BEGIN, val,
		       CFG_END);
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(CFG_FIELDS); i++) {
		const struct cfg_field *f = &CFG_FIELDS[i];

		if (strcmp(key, f->key) != 0) {
			continue;
		}
		if (v < f->min || v > f->max) {
			printk("%s\nerror=%s must be %u..%u\n%s\n", CFG_BEGIN,
			       f->key, f->min, f->max, CFG_END);
			return;
		}
		field_set(f, (uint16_t)v);
		if (cfg_commit()) {
			printk("%s\nerror=could not save\n%s\n", CFG_BEGIN,
			       CFG_END);
			return;
		}
		printk("%s\nok=%s\n%s=%u\nunsaved=%u\n%s\n", CFG_BEGIN, f->key,
		       f->key, field_get(f), g_unsaved, CFG_END);
		return;
	}

	printk("%s\nerror=unknown key: %s\n%s\n", CFG_BEGIN, key, CFG_END);
}

/*
 * READ-ONLY STATUS. Everything a person would otherwise need the serial console
 * to find out: which controller is bonded and whether it is actually answering,
 * whether a console has been registered, what identity this boot came up as,
 * and whether a motion calibration survived.
 */
static void cfg_status(void)
{
	const uint8_t *bond = puck_hid_bond(0);

	size_t free, total;

	printk("%s\n", CFG_BEGIN);
	printk("mode=%s\n", puck_usb_is_pro() ? "pro" : "dongle");
	printk("unsaved=%u\n", g_unsaved);
	if (!switch2_store_space(&free, &total)) {
		printk("store_free=%u\nstore_total=%u\n", (unsigned)free,
		       (unsigned)total);
	}
	if (bond) {
		printk("controller=%.16s\n", (const char *)bond + 8);
		printk("controller_live=%u\n", rf_link_slot_conn(0) ? 1 : 0);
	} else {
		printk("controller=\n");
		printk("controller_live=0\n");
	}
	rf_link_status_battery();
	printk("console_paired=%u\n", switch2_have_host() ? 1 : 0);
	printk("motion_cal=%u\n", switch_pro_usb_cal_bytes());
	{
		/* The Switch 2 types keep theirs apart, 128 bytes. */
		uint8_t cal[128];
		unsigned used = 0;

		if (switch2_store_load_ns2_cal(cal, sizeof(cal))) {
			for (unsigned i = 0; i < sizeof(cal); i++) {
				used += cal[i] != 0xFF;
			}
		}
		printk("motion_cal_ns2=%u\n", used);
	}
	printk("%s\n", CFG_END);
}

/*
 * ACTIONS. Things that DO something rather than store a value.
 *
 * `pair` is the one the goal notes ask for by name: someone building a puck for
 * another person needs to put it into pairing mode and register it with THEIR
 * console, without a terminal. It arms a sticky flag and reboots, because BLE
 * pairing mode is a boot-time decision, and the flag is consumed by the boot
 * that acts on it, so an abandoned attempt cannot strand the puck off RF.
 */
static void cfg_action(const char *what)
{
	if (strcmp(what, "factory")) {
		puck_settings_save_pending();
	}
	if (!strcmp(what, "pair")) {
		if (switch2_store_request_repair()) {
			printk("%s\nerror=could not arm pairing\n%s\n",
			       CFG_BEGIN, CFG_END);
			return;
		}
		printk("%s\nok=pairing armed, rebooting\n%s\n", CFG_BEGIN,
		       CFG_END);
		k_sleep(K_MSEC(250));
		sys_reboot(SYS_REBOOT_COLD);
	} else if (!strcmp(what, "factory")) {
		/*
		 * Everything the puck remembers, gone. Deliberately not
		 * reachable by accident: the config page asks first, and there
		 * is no chord for it.
		 */
		if (switch2_store_erase_all()) {
			printk("%s\nerror=could not erase\n%s\n", CFG_BEGIN,
			       CFG_END);
			return;
		}
		printk("%s\nok=erased, rebooting\n%s\n", CFG_BEGIN, CFG_END);
		k_sleep(K_MSEC(250));
		sys_reboot(SYS_REBOOT_COLD);
	} else if (!strcmp(what, "reboot")) {
		printk("%s\nok=rebooting\n%s\n", CFG_BEGIN, CFG_END);
		k_sleep(K_MSEC(250));
		sys_reboot(SYS_REBOOT_COLD);
	} else if (!strcmp(what, "bootloader")) {
		/*
		 * Reboot into the UF2 bootloader to take a new firmware. Dongle
		 * mode only: that is where the config page lives, and a Pro
		 * Controller sitting in a console has no business dropping into
		 * a drive. The 'b' console key still works in any mode.
		 */
		if (puck_usb_is_pro()) {
			printk("%s\nerror=bootloader is only offered in dongle "
			       "mode\n%s\n", CFG_BEGIN, CFG_END);
			return;
		}
		printk("%s\nok=rebooting into the bootloader\n%s\n", CFG_BEGIN,
		       CFG_END);
		k_sleep(K_MSEC(250));
		switch2_reboot_to_bootloader();
	} else if (!strcmp(what, "usbmode")) {
		uint8_t next = puck_usb_is_pro() ? PUCK_USB_MODE_DONGLE
						 : PUCK_USB_MODE_PRO;

		if (switch2_store_save_usb_mode(next)) {
			printk("%s\nerror=could not save mode\n%s\n", CFG_BEGIN,
			       CFG_END);
			return;
		}
		printk("%s\nok=mode %s, rebooting\n%s\n", CFG_BEGIN,
		       next == PUCK_USB_MODE_PRO ? "pro" : "dongle", CFG_END);
		k_sleep(K_MSEC(250));
		sys_reboot(SYS_REBOOT_COLD);
	} else if (!strcmp(what, "dualpc")) {
		/* TEST: the Joy-Con pair's left Joy-Con on a PC, with the
		 * serial console, rebooting into it now.
		 */
		if (switch2_store_save_usb_mode(PUCK_USB_MODE_DUAL_PC)) {
			printk("%s\nerror=could not save mode\n%s\n", CFG_BEGIN,
			       CFG_END);
			return;
		}
		printk("%s\nok=rebooting into the dual test on a PC\n%s\n",
		       CFG_BEGIN, CFG_END);
		k_sleep(K_MSEC(250));
		sys_reboot(SYS_REBOOT_COLD);
	} else {
		printk("%s\nerror=unknown action: %s\n%s\n", CFG_BEGIN, what,
		       CFG_END);
	}
}

/*
 * THE CHIMES' notes. A command of their own because each chime is a record of
 * its own, and because a melody is saved whole: a note-at-a-time $set would
 * store every half-edited melody on the way to the finished one.
 *
 *   $chime names                  names=<name>,<name>,...
 *   $chime <name> get             limits, channels=<haptic>,... (the default
 *                                 first), then note=hz,ms,haptic,wait,lfo,
 *                                 depth,vibrate,to,strength per note
 *   $chime <name> set <notes>     check, save and use it; replies as get does
 *   $chime <name> test <notes>    check and play it now, without saving
 *   $chime <name> defaults        restore that chime's default and save it
 *
 * <notes> is hz:ms[:haptic[:wait[:lfo[:depth[:vibrate[:to[:strength]]]]]]]
 * separated by spaces: see puck_chime_parse(). hz 0 is a rest. The names, limits and haptics come from
 * the firmware, so the page builds its editor from what this firmware has and
 * accepts, as it does sliders.
 */
static void cfg_emit_chime(const struct puck_chime *c)
{
	const uint8_t *channels;
	size_t n = puck_chime_channels(&channels);

	printk("max_notes=%u\n", PUCK_CHIME_MAX_NOTES);
	printk("hz_min=%u\nhz_max=%u\n", PUCK_CHIME_HZ_MIN, PUCK_CHIME_HZ_MAX);
	printk("ms_min=%u\nms_max=%u\nrest_ms_min=%u\n", PUCK_CHIME_MS_MIN,
	       PUCK_CHIME_MS_MAX, PUCK_CHIME_REST_MS_MIN);
	printk("total_ms_max=%u\n", PUCK_CHIME_TOTAL_MS_MAX);
	printk("lfo_max=%u\ndepth_max=%u\nvibrate_max=%u\n", PUCK_CHIME_LFO_MAX,
	       PUCK_CHIME_DEPTH_MAX, PUCK_CHIME_VIBRATE_MAX);
	printk("strength_min=%d\nstrength_max=%d\n", PUCK_CHIME_STRENGTH_MIN,
	       PUCK_CHIME_STRENGTH_MAX);
	printk("channels=");
	for (size_t i = 0; i < n; i++) {
		printk("%s%u", i ? "," : "", channels[i]);
	}
	printk("\n");
	for (int i = 0; i < c->count; i++) {
		const struct puck_note *n = &c->notes[i];

		printk("note=%u,%u,%u,%u,%u,%u,%u,%u,%d\n", n->hz, n->ms,
		       n->haptic, n->wait, n->lfo_hz, n->lfo_depth, n->vibrate,
		       n->to_hz, n->strength);
	}
}

static void cfg_chime(const char *args)
{
	/* Static: this runs on the console thread, whose stack is 1 KB. */
	static struct puck_chime c;
	static char err[64];
	static char name[16];
	const char *verb = strchr(args, ' ');
	size_t len = verb ? (size_t)(verb - args) : strlen(args);
	int id;

	if (!strcmp(args, "names")) {
		printk("%s\nnames=", CFG_BEGIN);
		for (int i = 0; i < PUCK_CHIME_COUNT; i++) {
			printk("%s%s", i ? "," : "", puck_chime_name(i));
		}
		printk("\n%s\n", CFG_END);
		return;
	}

	len = MIN(len, sizeof(name) - 1);
	memcpy(name, args, len);
	name[len] = '\0';
	id = puck_chime_lookup(name);
	if (id < 0 || !verb) {
		printk("%s\nerror=unknown chime: %s (see $chime names)\n%s\n",
		       CFG_BEGIN, name, CFG_END);
		return;
	}
	verb++;

	if (!strcmp(verb, "get")) {
		printk("%s\n", CFG_BEGIN);
		cfg_emit_chime(puck_chime_get(id));
		printk("%s\n", CFG_END);
	} else if (!strncmp(verb, "set ", 4) || !strcmp(verb, "defaults")) {
		int ret;

		if (verb[0] == 'd') {
			puck_chime_defaults(id, &c);
		} else if (puck_chime_parse(verb + 4, &c, err, sizeof(err))) {
			printk("%s\nerror=%s\n%s\n", CFG_BEGIN, err, CFG_END);
			return;
		}
		ret = puck_chime_set(id, &c);
		printk("%s\n%s\n", CFG_BEGIN,
		       ret ? "error=could not save the chime" : "ok=chime saved");
		cfg_emit_chime(puck_chime_get(id));
		printk("%s\n", CFG_END);
	} else if (!strncmp(verb, "test ", 5)) {
		int slot = -1;

		if (puck_chime_parse(verb + 5, &c, err, sizeof(err))) {
			printk("%s\nerror=%s\n%s\n", CFG_BEGIN, err, CFG_END);
			return;
		}
		for (int s = 0; s < PUCK_HID_SLOTS; s++) {
			if (rf_link_slot_live(s)) {
				slot = s;
				break;
			}
		}
		if (slot < 0) {
			printk("%s\nerror=no controller connected to play it on\n%s\n",
			       CFG_BEGIN, CFG_END);
		} else if (puck_melody_play(slot, &c, puck_chime_gain(), NULL)) {
			printk("%s\nerror=a chime is already playing\n%s\n",
			       CFG_BEGIN, CFG_END);
		} else {
			printk("%s\nok=playing\n%s\n", CFG_BEGIN, CFG_END);
		}
	} else {
		printk("%s\nerror=unknown chime command: %s\n%s\n", CFG_BEGIN,
		       args, CFG_END);
	}
}

/* The console and the wire share the static buffers in here. */
static K_MUTEX_DEFINE(g_cmd_lock);

static void cfg_command(char *line)
{
	if (!strcmp(line, "wire")) {
		/* Cheap to answer: is the wire up? */
		printk("%s\nwire=1\n%s\n", CFG_BEGIN, CFG_END);
	} else if (!strcmp(line, "save")) {
		printk("%s\n%s\n%s\n", CFG_BEGIN, puck_settings_save() ?
		       "error=could not save" : "ok=saved", CFG_END);
	} else if (!strcmp(line, "clear")) {
		/* Start this session's play logs over */
		puck_input_rev_clear();
		switch2_usb_lag_clear();
		rf_link_log_clear();
		printk("%s\nok=cleared\n%s\n", CFG_BEGIN, CFG_END);
	} else if (!strcmp(line, "get")) {
		cfg_emit_all();
	} else if (!strncmp(line, "chime ", 6)) {
		cfg_chime(line + 6);
	} else if (!strcmp(line, "profile") || !strncmp(line, "profile ", 8)) {
		cfg_profile(line + 7);
	} else if (!strcmp(line, "scan") || !strncmp(line, "scan ", 5)) {
		printk("%s\n", CFG_BEGIN);
		rf_link_scan_command(line + 4);
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "fields")) {
		cfg_emit_fields();
	} else if (!strcmp(line, "log")) {
		/* The 'l' dump, for the config page's Debug section */
		printk("%s\n", CFG_BEGIN);
		wake_timing_dump();
		puck_input_meter_log();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "cap")) {
		puck_input_capture_start();
		printk("%s\nok=cap\n%s\n", CFG_BEGIN, CFG_END);
	} else if (!strcmp(line, "capdump")) {
		printk("%s\n", CFG_BEGIN);
		puck_input_capture_dump();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "sticks")) {
		/* The stick viewer, for the config page's Controls tab */
		printk("%s\n", CFG_BEGIN);
		puck_input_sticks_dump();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "link")) {
		/* The radio link log, for the config page's Radio card */
		printk("%s\n", CFG_BEGIN);
		rf_link_log_dump();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "rev")) {
		/* The in-game recorder, for the config page's Controls tab */
		printk("%s\n", CFG_BEGIN);
		puck_input_rev_dump();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "lag")) {
		/* The latency readout, for the config page's Latency card */
		printk("%s\n", CFG_BEGIN);
		switch2_usb_lag_dump();
		printk("%s\n", CFG_END);
	} else if (!strcmp(line, "imu")) {
		/* The gyro meter, for the config page's Debug section */
		printk("%s\n", CFG_BEGIN);
		puck_input_meter_dump();
		printk("%s\n", CFG_END);
	} else if (!strncmp(line, "set ", 4)) {
		cfg_set(line + 4);
	} else if (!strcmp(line, "status")) {
		cfg_status();
	} else if (!strncmp(line, "action ", 7)) {
		cfg_action(line + 7);
	} else if (!strcmp(line, "defaults")) {
		cfg_restore_defaults();
	} else {
		printk("%s\nerror=unknown command: %s\n%s\n", CFG_BEGIN, line,
		       CFG_END);
	}
}

int puck_settings_profile_pick(uint8_t n)
{
	if (n >= PUCK_PROFILES) {
		return -EINVAL;
	}
	if (k_mutex_lock(&g_cmd_lock, K_NO_WAIT)) {
		return -EBUSY;
	}
	if (n != g_tune.profile) {
		profile_switch(n);
		/* Never flash from here: this is the RF thread, in play */
		g_unsaved = true;
	}
	k_mutex_unlock(&g_cmd_lock);
	return 0;
}

void puck_settings_command(char *line)
{
	k_mutex_lock(&g_cmd_lock, K_FOREVER);
	cfg_command(line);
	k_mutex_unlock(&g_cmd_lock);
}
