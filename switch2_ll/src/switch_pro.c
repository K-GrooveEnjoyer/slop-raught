/*
 * Steam Controller to Pro Controller mapping.
 *
 * Ported from mode_switch_pro.cpp. The mapping itself is the valuable part and
 * is reproduced faithfully. The configurable layer arrived later, with the
 * config screen: the back paddles and QAM read their targets from settings
 * below. A/B swap is still fixed.
 */

#include <zephyr/kernel.h>

#include "switch_pro.h"
#include "puck_settings.h"
#include "puck_usb.h"

/*
 * THE STEAM BUTTON AS HOME, decided on release.
 *
 * Steam + Y is the power-off chord, and HOME cannot be taken back once the
 * console has seen it. Nobody presses or releases two buttons inside one 10 ms
 * report, so reading Steam straight through as HOME tapped HOME at the console
 * on the way into and out of every power-off.
 *
 *   released before HOME_HOLD_MS    a HOME tap, HOME_TAP_MS long
 *   still held at HOME_HOLD_MS      HOME held until Steam is released, which
 *                                   is what opens quick settings
 *   Y or View down before those     nothing until Steam is released
 *   controller not connected        nothing, and any HOME is let go
 *
 * Only Y and View cancel, for power-off and C. Steam with any other button
 * still sends HOME.
 */
#define HOME_HOLD_MS 500u
#define HOME_TAP_MS  100u

enum home_state {
	HOME_IDLE,	/* Steam up */
	HOME_PENDING,	/* Steam down, not yet a tap or a hold */
	HOME_TAP,	/* released in time: HOME for HOME_TAP_MS */
	HOME_HELD,	/* past HOME_HOLD_MS: HOME until Steam is up */
	HOME_CHORD,	/* Y or View joined in: nothing until Steam is up */
};

static enum home_state g_home;
static uint32_t g_home_ms;

void switch_pro_home_update(const struct puck_input *in)
{
	uint32_t now = k_uptime_get_32();
	bool steam, chord;

	if (!in) {
		g_home = HOME_IDLE;
		return;
	}
	steam = (in->buttons & TB_STEAM) != 0;
	chord = (in->buttons & (TB_Y | TB_MENU)) != 0;

	switch (g_home) {
	case HOME_IDLE:
		if (steam) {
			g_home = chord ? HOME_CHORD : HOME_PENDING;
			g_home_ms = now;
		}
		break;
	case HOME_PENDING:
		if (!steam) {
			g_home = HOME_TAP;
			g_home_ms = now;
		} else if (chord) {
			g_home = HOME_CHORD;
		} else if (now - g_home_ms >= HOME_HOLD_MS) {
			g_home = HOME_HELD;
		}
		break;
	case HOME_TAP:
		if (now - g_home_ms >= HOME_TAP_MS) {
			g_home = HOME_IDLE;
		}
		break;
	case HOME_HELD:
	case HOME_CHORD:
		if (!steam) {
			g_home = HOME_IDLE;
		}
		break;
	}
}

/*
 * TURBO. A paddle or QAM mapped to "turbo" presses nothing. While it is held,
 * pressing a button turns that button's turbo on or off, and the button
 * itself does not reach the console. A button with turbo on, held, is
 * pressed and let go turbo.rate times a second, starting pressed. Kept until
 * the puck restarts, or until nothing is mapped to turbo.
 *
 * By the Steam Controller's own buttons, before any mapping, so a paddle's
 * turbo follows the paddle. The triggers count as pressed at their trigger
 * point.
 */
#define TURBO_KEYS (TB_A | TB_B | TB_X | TB_Y | TB_LB | TB_RB | TB_L2 |	\
		    TB_R2 | TB_L3 | TB_R3 | TB_DUP | TB_DDN | TB_DLF |	\
		    TB_DRT | TB_L4 | TB_L5 | TB_R4 | TB_R5 | TB_LPADC |	\
		    TB_RPADC)

static uint32_t g_turbo;	/* TB_* with turbo on */
static uint32_t g_turbo_t0;	/* when one of them went down */

/*
 * The buttons with TB_L2 and TB_R2 made "past the trigger point". The
 * controller's own full-pull bit counts too, as it always has, but only with
 * the point at or under the old fixed one or at the very end: where along the
 * pull that bit trips is not known, and it must not press ZL ahead of a
 * point set further in.
 */
static bool trig_bit_counts(uint8_t pct)
{
	return pct <= PUCK_TRIG_PCT || pct >= 100;
}

static uint32_t with_triggers(const struct puck_input *in)
{
	uint32_t b = in->buttons & ~(uint32_t)(TB_L2 | TB_R2);

	if (in->lt >= trig_on(g_tune.trig_l) ||
	    ((in->buttons & TB_L2) && trig_bit_counts(g_tune.trig_l))) {
		b |= TB_L2;
	}
	if (in->rt >= trig_on(g_tune.trig_r) ||
	    ((in->buttons & TB_R2) && trig_bit_counts(g_tune.trig_r))) {
		b |= TB_R2;
	}
	return b;
}

/* The buttons mapped to turbo, as TB_* bits. */
static uint32_t turbo_mods(bool pro2)
{
	uint32_t m = 0;

	if ((pro2 ? g_tune.map2_l4 : g_cfg.map_l4) == PAD_TARGET_TURBO) {
		m |= TB_L4;
	}
	if ((pro2 ? g_tune.map2_r4 : g_cfg.map_r4) == PAD_TARGET_TURBO) {
		m |= TB_R4;
	}
	if (g_cfg.map_l5 == PAD_TARGET_TURBO) {
		m |= TB_L5;
	}
	if (g_cfg.map_r5 == PAD_TARGET_TURBO) {
		m |= TB_R5;
	}
	if (g_cfg.map_qam == PAD_TARGET_TURBO) {
		m |= TB_QAM;
	}
	return m;
}

void switch_pro_track(const struct puck_input *in)
{
	static uint32_t prev;
	const uint32_t mods = turbo_mods(puck_usb_is_pro2());
	const uint32_t b = with_triggers(in);
	const uint32_t keys = b & TURBO_KEYS & ~mods;

	if (!mods) {
		g_turbo = 0;
	} else if ((b & mods) && (b & CHORD_BACK4) != CHORD_BACK4) {
		g_turbo ^= keys & ~prev;
	} else if ((keys & g_turbo) && !(prev & g_turbo)) {
		g_turbo_t0 = k_uptime_get_32();
	}
	g_turbo &= ~mods;
	prev = keys;
}

uint32_t switch_pro_turbo(void)
{
	return g_turbo;
}

static uint32_t turbo_apply(uint32_t b, bool pro2)
{
	const uint32_t mods = turbo_mods(pro2);
	uint32_t hz = g_tune.turbo_hz ? g_tune.turbo_hz : PUCK_TURBO_HZ;

	if (b & mods) {
		return b & ~(uint32_t)TURBO_KEYS;
	}
	if (g_turbo && mods &&
	    (((k_uptime_get_32() - g_turbo_t0) * 2u * hz / 1000u) & 1u)) {
		b &= ~g_turbo;
	}
	return b;
}

/*
 * A TRACKPAD AS BUTTONS, g_tune.pad_l and pad_r. As a d-pad, eight ways with
 * the middle left out; as the face buttons, four, placed as on a Nintendo
 * controller: X at the top, A right, B bottom, Y left. Up is +y, as the
 * sticks.
 */
static uint32_t pad_buttons(uint8_t mode, bool click, bool touch, int16_t x,
			    int16_t y)
{
	const int32_t ax = x < 0 ? -(int32_t)x : x, ay = y < 0 ? -(int32_t)y : y;
	uint32_t jc = 0;
	int32_t dead;

	if (mode == PAD_BTN_OFF || !touch ||
	    (mode != PAD_BTN_DPAD_TOUCH && !click)) {
		return 0;
	}
	if (mode == PAD_BTN_FACE) {
		if (ay >= ax) {
			return y >= 0 ? JC_BTN_X : JC_BTN_B;
		}
		return x >= 0 ? JC_BTN_A : JC_BTN_Y;
	}
	/* The middle: 12% on a click, 30% on a touch, where a thumb rests */
	dead = 32767 * (mode == PAD_BTN_DPAD_TOUCH ? 30 : 12) / 100;
	if ((int64_t)ax * ax + (int64_t)ay * ay < (int64_t)dead * dead) {
		return 0;
	}
	/* Within 22.5 degrees of an axis is that direction alone (12/29) */
	if (29 * ay > 12 * ax) {
		jc |= y >= 0 ? JC_BTN_UP : JC_BTN_DOWN;
	}
	if (29 * ax > 12 * ay) {
		jc |= x >= 0 ? JC_BTN_RIGHT : JC_BTN_LEFT;
	}
	return jc;
}

static uint32_t pro_buttons(const struct puck_input *in, bool *gl, bool *gr)
{
	uint32_t b = with_triggers(in);
	uint32_t jc = 0;

	/*
	 * CHORD GUARDS. A chord is an instruction to the puck, not gameplay, so
	 * the buttons that make one up must not reach the console while it is
	 * being held. EVERY chord in rf_link.c needs an entry here:
	 *
	 *   back-4 + L3 + R3   register with a console      guarded below
	 *   back-4 + A/B/X/Y   the controller type chords   guarded below
	 *   (B also + R1)
	 *   Steam + Y          power the controller off     Y guarded below;
	 *                                                   HOME waits for the
	 *                                                   release, see above
	 *   Steam + View       C, sent to the console       View guarded below
	 *   QAM held          wake a console               deliberately not,
	 *                                                   see the note at the
	 *                                                   paddle mappings
	 *
	 * The back-4 chords suppress the face and d-pad buttons too, or a
	 * paddle mapped to A would put A straight back.
	 */
	const bool back4 = (b & CHORD_BACK4) == CHORD_BACK4;
	const bool poweroff = (b & (TB_STEAM | TB_Y)) == (TB_STEAM | TB_Y);

	if (!back4) {
		b = turbo_apply(b, gl != NULL);
	}

	if (back4) {
		b &= ~(uint32_t)(TB_A | TB_B | TB_X | TB_Y | TB_DUP | TB_DDN |
				 TB_DLF | TB_DRT |
				 /* The bits these chords are MADE OF, or
				  * holding one clicks both sticks or both
				  * bumpers at the console for two seconds.
				  */
				 TB_L3 | TB_R3 | TB_LB | TB_RB |
				 TB_L2 | TB_R2);
	}

	if (poweroff) {
		/*
		 * Only Y is masked here. HOME is never read from this word: the
		 * release rule above decides it, and sends nothing for a chord
		 * that starts before the hold threshold.
		 */
		b &= ~(uint32_t)TB_Y;
	}

	/* Steam + View is C, so View is not also Minus. TB_MENU is the
	 * button labeled View, the left one.
	 */
	if ((b & (TB_STEAM | TB_MENU)) == (TB_STEAM | TB_MENU)) {
		b &= ~(uint32_t)TB_MENU;
		jc |= JC_BTN_C;
	}

	/*
	 * Face buttons, by label or by position (face.position). By label,
	 * A is A. By position, each does what the button in its place on a
	 * Pro Controller does, which the console's own A/B swap cannot do
	 * for X and Y. From Arianne Orpilla's fork.
	 *
	 *   by position:  Steam A (bottom) -> B     Steam B (right) -> A
	 *                 Steam X (left)   -> Y     Steam Y (top)   -> X
	 */
	if (g_cfg.face_by_position) {
		if (b & TB_A) {
			jc |= JC_BTN_B;
		}
		if (b & TB_B) {
			jc |= JC_BTN_A;
		}
		if (b & TB_X) {
			jc |= JC_BTN_Y;
		}
		if (b & TB_Y) {
			jc |= JC_BTN_X;
		}
	} else {
		if (b & TB_A) {
			jc |= JC_BTN_A;
		}
		if (b & TB_B) {
			jc |= JC_BTN_B;
		}
		if (b & TB_X) {
			jc |= JC_BTN_X;
		}
		if (b & TB_Y) {
			jc |= JC_BTN_Y;
		}
	}

	/* Shoulders. */
	if (b & TB_LB) {
		jc |= JC_BTN_L;
	}
	if (b & TB_RB) {
		jc |= JC_BTN_R;
	}

	/*
	 * Triggers: the Pro Controller's ZL/ZR are DIGITAL, so an analog pull
	 * past the threshold counts, and so does the controller's own
	 * full-pull digital bit. Neither while the four paddles are held: the
	 * triggers are part of the mouse chord, and the analog pull would
	 * bring ZL and ZR straight back.
	 */
	if (!back4 && (b & TB_L2)) {
		jc |= JC_BTN_ZL;
	}
	if (!back4 && (b & TB_R2)) {
		jc |= JC_BTN_ZR;
	}

	/* Note the crossing: VIEW maps to PLUS and MENU to MINUS, matching the
	 * Arduino build rather than the names' apparent symmetry.
	 */
	if (b & TB_VIEW) {
		jc |= JC_BTN_PLUS;
	}
	if (b & TB_MENU) {
		jc |= JC_BTN_MINUS;
	}

	if (b & TB_L3) {
		jc |= JC_BTN_LSTICK;
	}
	if (b & TB_R3) {
		jc |= JC_BTN_RSTICK;
	}
	if (g_home == HOME_TAP || g_home == HOME_HELD) {
		jc |= JC_BTN_HOME;
	}

	if (b & TB_DUP) {
		jc |= JC_BTN_UP;
	}
	if (b & TB_DDN) {
		jc |= JC_BTN_DOWN;
	}
	if (b & TB_DLF) {
		jc |= JC_BTN_LEFT;
	}
	if (b & TB_DRT) {
		jc |= JC_BTN_RIGHT;
	}

	/*
	 * The extra buttons the Pro Controller does not have. Each carries a
	 * configured target rather than a fixed one. The defaults follow
	 * OpenPuck: L4/R4 are L/R, L5/R5 the stick clicks, QAM is Capture.
	 */
	if (!back4) {
		/* A Pro Controller 2 has targets of its own for L4 and R4, its
		 * GL and GR unless set otherwise (map.pro2.l4, map.pro2.r4).
		 */
		if (b & TB_L4) {
			jc |= puck_settings_pad_bit(gl != NULL ? g_tune.map2_l4 :
						    g_cfg.map_l4);
		}
		if (b & TB_R4) {
			jc |= puck_settings_pad_bit(gl != NULL ? g_tune.map2_r4 :
						    g_cfg.map_r4);
		}
		if (b & TB_L5) {
			jc |= puck_settings_pad_bit(g_cfg.map_l5);
		}
		if (b & TB_R5) {
			jc |= puck_settings_pad_bit(g_cfg.map_r5);
		}
		/* Not with the trackpad mouse, whose buttons the clicks are */
		if (g_cfg.usb_type != PUCK_TYPE_PRO1_MOUSE) {
			jc |= pad_buttons(g_tune.pad_l, b & TB_LPADC,
					  b & TB_LPADT, in->lpx, in->lpy);
			jc |= pad_buttons(g_tune.pad_r, b & TB_RPADC,
					  b & TB_RPADT, in->rpx, in->rpy);
		}
	}

	/*
	 * QAM is outside the guard. It is not part of any chord, so holding the
	 * paddles says nothing about whether a QAM press was meant. The wake
	 * macro is a hold on QAM alone, and a hold has no other buttons in it
	 * to suppress.
	 */
	if (b & TB_QAM) {
		jc |= puck_settings_pad_bit(g_cfg.map_qam);
	}

	/*
	 * A paddle or QAM mapped to GL or GR presses that grip button, as L4
	 * and R4 do by themselves. Only a Pro Controller 2 has them; the bits
	 * are not part of any report, so they are dropped either way.
	 */
	if (gl != NULL) {
		if (jc & JC_BTN_GL) {
			*gl = true;
		}
		if (jc & JC_BTN_GR) {
			*gr = true;
		}
	}
	jc &= ~(uint32_t)(JC_BTN_GL | JC_BTN_GR);

	return jc;
}

uint32_t switch_pro_buttons(const struct puck_input *in)
{
	return pro_buttons(in, NULL, NULL);
}

uint32_t switch_pro_buttons_grips(const struct puck_input *in, bool *gl,
				  bool *gr)
{
	/* false unless pressed: the chord guard leaves them untouched */
	*gl = false;
	*gr = false;
	return pro_buttons(in, gl, gr);
}

uint16_t switch_pro_axis(int16_t v)
{
	/*
	 * s16 (centred 0) -> 12-bit centred at 2048, matching the Arduino
	 * build's jcStick12().
	 *
	 * The shift is by FOUR, not five. A 12-bit axis spans 4096, so the
	 * s16 range has to be divided by 16 to fill it; dividing by 32 fills
	 * only half. This was measured, not reasoned: with >> 5 a full sweep
	 * of the left stick produced X 1024..3071 and Y 1024..3071, exactly
	 * 2048 +/- 1024, so the console would have seen a controller
	 * physically unable to push past half deflection. At rest both shifts
	 * read ~2048, which is why an at-rest check could not see it.
	 *
	 * The clamp stays: a stick reading harder than full scale is a value
	 * real hardware cannot produce, and the console does notice
	 * out-of-range axes.
	 */
	int32_t c = 2048 + (v >> 4);

	if (c < 0) {
		c = 0;
	} else if (c > 4095) {
		c = 4095;
	}
	return (uint16_t)c;
}

void switch_pro_dump(int slot)
{
	struct puck_input in;
	uint32_t jc;

	if (!puck_input_get(slot, &in)) {
		printk("switch-pro: slot %d has no report yet\n", slot);
		return;
	}

	jc = switch_pro_buttons(&in);

	printk("switch-pro slot%d: jc=%06x L(%u,%u) R(%u,%u)", slot,
	       (unsigned)jc, switch_pro_axis(in.lx), switch_pro_axis(in.ly),
	       switch_pro_axis(in.rx), switch_pro_axis(in.ry));

	if (jc & JC_BTN_A) { printk(" A"); }
	if (jc & JC_BTN_B) { printk(" B"); }
	if (jc & JC_BTN_X) { printk(" X"); }
	if (jc & JC_BTN_Y) { printk(" Y"); }
	if (jc & JC_BTN_L) { printk(" L"); }
	if (jc & JC_BTN_R) { printk(" R"); }
	if (jc & JC_BTN_ZL) { printk(" ZL"); }
	if (jc & JC_BTN_ZR) { printk(" ZR"); }
	if (jc & JC_BTN_MINUS) { printk(" -"); }
	if (jc & JC_BTN_PLUS) { printk(" +"); }
	if (jc & JC_BTN_LSTICK) { printk(" L3"); }
	if (jc & JC_BTN_RSTICK) { printk(" R3"); }
	if (jc & JC_BTN_HOME) { printk(" HOME"); }
	if (jc & JC_BTN_UP) { printk(" UP"); }
	if (jc & JC_BTN_DOWN) { printk(" DOWN"); }
	if (jc & JC_BTN_LEFT) { printk(" LEFT"); }
	if (jc & JC_BTN_RIGHT) { printk(" RIGHT"); }
	printk("\n");
}
