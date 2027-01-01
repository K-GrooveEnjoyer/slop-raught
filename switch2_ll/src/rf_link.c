/*
 * Pair-Raught: the RF link to the Steam Controller.
 *
 * Ported from the Arduino build, kept in reference/. The radio primitives come
 * from rf_radio.c, timing from rf_micros(), and the bond records from the USB
 * dongle layer instead of LittleFS.
 *
 * THE FRAME. Decoded from a real puck and CRC-validated. The radio is set up
 * for ESB with dynamic payload length, so the buffer is
 *
 *     [LENGTH][S1 = PID<<1][payload ...]
 *
 * and the hardware appends CRC16 (0x11021) itself. The E1 beacon's payload is
 * 18 bytes, which the controller checks by comparing buf[0] against 0x12:
 *
 *     [0]      0xE1                  marker
 *     [1..5]   proteus uuid (LE)     from the bond record
 *     [5..9]   ibex uuid (LE)        from the bond record
 *     [9]      session channel       the controller moves here
 *     [10..13] zero
 *     [13..17] session base address  this slot's unique address
 *     [17]     session prefix
 *
 * WHY THE BEACON IS NEEDED AT ALL. A real puck sends no E1 on its session
 * channel, and a bonded controller already knows the per-bond address and just
 * resumes. This one still sends it, because the beacon is how the controller
 * learns THIS puck's session base, prefix and channel. Discovery on channel 2
 * is separate and always runs.
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <hal/nrf_ficr.h>

#include "rf_link.h"
#include "rf_radio.h"
#include "puck_usb.h"
#include "puck_wake_timing.h"
#include "puck_hid.h"
#include "puck_input.h"
#include "switch2_gatt.h"
#include "switch_pro_usb.h"
#include "switch_pro.h"
#include "switch2_usb.h"
#include "puck_trace.h"
#include "switch2_store.h"
#include "puck_settings.h"
#include "puck_melody.h"
#include <zephyr/sys/reboot.h>
#include "puck_usb.h"

/* The shared discovery rendezvous: base "ibex", prefix 0x10, channel 2. A
 * controller that has just powered on listens here, so it is the only address
 * on which a puck it has never heard from can reach it.
 */
static const uint8_t RF_PAIR_BASE[4] = { 0x69, 0x62, 0x65, 0x78 };

/* Session channel, from the rf.channel setting. The beacon advertises it and
 * the controller adopts it.
 */
#define RF_SESS_CH (g_cfg.rf_channel >= 2 && g_cfg.rf_channel <= 80 ? \
		    g_cfg.rf_channel : 18)

/* Poll reply window, microseconds. Fixed, not tunable. See rf_poll_slot(). */
#define RF_RX_WIN_US 1200u

/* How often to probe a slot that is not answering. See rf_link_task(). */
#define RF_DARK_PROBE_MS 100u

/*
 * Reacquire window. For this long after RF takes the radio (boot, or coming
 * back from a wake), while no slot is answering yet, dark slots are polled on
 * every pass and beaconed every RF_BOOST_BEACON_MS instead of 250 ms. The
 * throttle protects a live slot, and with none live there is nothing to
 * protect while the controller looks for the puck again.
 */
#define RF_BOOST_MS        3000u
#define RF_BOOST_BEACON_MS 50u
/* The same, from when slot 0 goes quiet in play */
#define RF_LOST_BOOST_MS   10000u
static uint32_t g_boost_until;

static uint8_t g_sess_base[PUCK_HID_SLOTS][4];
static uint8_t g_sess_prefix[PUCK_HID_SLOTS];
static uint8_t g_pid;
static bool g_active;

static uint8_t rftx[RF_BUF_LEN];
static uint8_t rfrx[RF_BUF_LEN];

static uint32_t g_beacons;
static uint32_t g_crc_bad;
static uint32_t g_polls;
static uint32_t g_f1[PUCK_HID_SLOTS];
static uint32_t g_link_ms[PUCK_HID_SLOTS];
static uint8_t g_poll_pid[PUCK_HID_SLOTS];
static uint8_t g_last_seq[PUCK_HID_SLOTS];
static uint32_t g_fresh[PUCK_HID_SLOTS];
static uint32_t g_probe_ms[PUCK_HID_SLOTS];
static uint32_t g_beacon_ms[PUCK_HID_SLOTS];
static uint32_t g_chord_ms[PUCK_HID_SLOTS];
static bool g_chord_fired[PUCK_HID_SLOTS];
static uint32_t g_wake_chord_ms[PUCK_HID_SLOTS];
static bool g_wake_chord_fired[PUCK_HID_SLOTS];
static uint32_t g_reg_chord_ms[PUCK_HID_SLOTS];
static bool g_reg_chord_fired[PUCK_HID_SLOTS];
static uint32_t g_replies;

/*
 * Derive this slot's unique session address from the bond's ibex uuid.
 *
 * Every bonded controller needs its OWN address. That is what keeps four
 * controllers from hearing each other's traffic, since the channel is shared.
 * Mixing in the puck's own FICR device id keeps two pucks holding the same
 * cloned bond from landing on one address.
 */
static void derive_session_addr(int slot, const uint8_t *uuid)
{
	uint32_t h, h2;
	bool live = false;

	for (int i = 0; i < 8; i++) {
		if (uuid[i]) {
			live = true;
			break;
		}
	}

	if (live) {
		h = (uint32_t)uuid[0] * 0x9E3779B1u ^
		    (uint32_t)uuid[2] * 0x85EBCA6Bu ^
		    (uint32_t)uuid[4] * 0xC2B2AE35u ^ (uint32_t)uuid[6] ^
		    nrf_ficr_deviceid_get(NRF_FICR, 0);
		h2 = (uint32_t)uuid[1] * 0x27D4EB2Fu ^
		     (uint32_t)uuid[3] * 0x165667B1u ^ (uint32_t)uuid[5] ^
		     (uint32_t)uuid[7] * 0x9E3779B1u ^
		     nrf_ficr_deviceid_get(NRF_FICR, 1);
	} else {
		h = nrf_ficr_deviceid_get(NRF_FICR, 0) * 0x9E3779B1u ^
		    nrf_ficr_deviceid_get(NRF_FICR, 1);
		h2 = nrf_ficr_deviceid_get(NRF_FICR, 1) * 0x85EBCA6Bu ^
		     nrf_ficr_deviceid_get(NRF_FICR, 0);
	}

	/* Scrub 0x00/0xFF out of the address: they correlate badly against the
	 * preamble, which degrades sync reliability.
	 */
	for (int i = 0; i < 4; i++) {
		uint8_t b = (uint8_t)(h >> (i * 8));

		if (b == 0x00 || b == 0xFF) {
			b ^= 0x5A;
		}
		g_sess_base[slot][i] = b;
	}

	g_sess_prefix[slot] = (uint8_t)(h2 >> 16);
	if (g_sess_prefix[slot] == 0x00 || g_sess_prefix[slot] == 0xFF) {
		g_sess_prefix[slot] = 0x5C;
	}

	/* Never land on the shared discovery base. That would put this
	 * session back on the rendezvous every other controller is scanning,
	 * and the per-slot isolation would be gone.
	 */
	if (!memcmp(g_sess_base[slot], RF_PAIR_BASE, 4)) {
		g_sess_base[slot][0] ^= 0x80;
	}
}

void rf_link_init(void)
{
	for (int s = 0; s < PUCK_HID_SLOTS; s++) {
		const uint8_t *rec = puck_hid_bond(s);

		if (!rec) {
			continue;
		}

		derive_session_addr(s, rec + 4);
		printk("rf: slot %d session addr %02x%02x%02x%02x/%02x ch%u\n", s,
		       g_sess_base[s][0], g_sess_base[s][1], g_sess_base[s][2],
		       g_sess_base[s][3], g_sess_prefix[s], RF_SESS_CH);
	}
}

bool rf_link_beacon(int slot, bool discovery)
{
	const uint8_t *rec = puck_hid_bond(slot);
	const uint8_t *tx_base;
	uint8_t tx_prefix;
	uint32_t t0;
	bool got = false;
	uint8_t rcopy[24];
	uint8_t rlen = 0, rn = 0;
	bool rcrc = false;

	if (!rec) {
		return false;
	}
	/*
	 * Never transmit on an underived address. A bond appearing while RF is
	 * already running can reach this point before its session address is
	 * built, and base 00000000 prefix 00 goes out; the controller adopts
	 * that quite happily and then stutters. Derive late rather than beacon
	 * garbage.
	 */
	if (!g_sess_base[slot][0] && !g_sess_base[slot][1] &&
	    !g_sess_base[slot][2] && !g_sess_base[slot][3]) {
		rf_link_bond_changed(slot);
	}


	memset(rftx, 0, sizeof(rftx));
	rftx[0] = 0x12;					/* LENGTH = 18 */
	rftx[1] = (uint8_t)((g_pid++ & 3) << 1);	/* S1 = PID<<1, noack */
	rftx[2] = 0xE1;					/* payload[0] marker */
	memcpy(rftx + 3, rec + 0, 4);			/* proteus uuid */
	memcpy(rftx + 7, rec + 4, 4);			/* ibex uuid */
	rftx[11] = RF_SESS_CH;				/* payload[9] */
	memcpy(rftx + 15, g_sess_base[slot], 4);	/* payload[13..17] */
	rftx[19] = g_sess_prefix[slot];			/* payload[17] */

	tx_base = discovery ? RF_PAIR_BASE : g_sess_base[slot];
	tx_prefix = discovery ? RF_PAIR_PREFIX : g_sess_prefix[slot];

	rf_config(discovery ? RF_PAIR_CH : RF_SESS_CH);
	rf_set_addr(tx_base, tx_prefix);

	NRF_RADIO->PACKETPTR = (uint32_t)rftx;
	NRF_RADIO->SHORTS = RADIO_SHORTS_READY_START_Msk |
			    RADIO_SHORTS_END_DISABLE_Msk;
	NRF_RADIO->EVENTS_DISABLED = 0;
	NRF_RADIO->TASKS_TXEN = 1;
	rf_wait_disabled();
	NRF_RADIO->EVENTS_DISABLED = 0;
	g_beacons++;

	/* A session keepalive expects nothing back (the controller
	 * answers E3 polls, not beacons) and the radio is already disabled by the
	 * END_DISABLE short, so there is no window to pay for.
	 */
	if (!discovery) {
		return false;
	}

	NRF_RADIO->PACKETPTR = (uint32_t)rfrx;
	rfrx[0] = 0;
	NRF_RADIO->SHORTS = RADIO_SHORTS_READY_START_Msk;
	NRF_RADIO->EVENTS_END = 0;
	NRF_RADIO->TASKS_RXEN = 1;

	t0 = rf_micros();
	while (!NRF_RADIO->EVENTS_END && (rf_micros() - t0) < 800u) {
	}

	if (NRF_RADIO->EVENTS_END) {
		NRF_RADIO->EVENTS_END = 0;
		g_replies++;
		got = true;

		/* Capture only. The dump runs after the radio is down; see the
		 * logging note at the bottom of rf_radio.c.
		 */
		rlen = rfrx[0];
		rcrc = NRF_RADIO->CRCSTATUS & 1;

		/* rlen is the LENGTH byte off the air, captured before the CRC
		 * is checked, so it is noise until proven otherwise. Clamp
		 * against the destination rather than against 24: they are the
		 * same number today and would not stay that way.
		 */
		rn = (uint8_t)MIN((unsigned)rlen + 2u, sizeof(rcopy));
		memcpy(rcopy, rfrx, rn);
	}

	NRF_RADIO->TASKS_DISABLE = 1;
	rf_wait_disabled();
	NRF_RADIO->EVENTS_DISABLED = 0;

	/* Not from the radio interrupt, when sharing with BLE: printk blocks. */
	if (got && !k_is_in_isr()) {
		printk("rf: REPLY#%u slot%d crc%d len%u:", (unsigned)g_replies,
		       slot, rcrc, rlen);
		for (uint8_t i = 0; i < rn; i++) {
			printk(" %02x", rcopy[i]);
		}
		printk("\n");
	}
	return got;
}




/*
 * One pending relay per slot, sent inside the next poll.
 *
 * The relay is NO-ACK on the wire, so a command is sent as a short burst: a
 * single lost frame must not silently fail to power the controller off.
 */
#define RELAY_SHOTS 3

static uint8_t g_relay_rid[PUCK_HID_SLOTS];
static uint8_t g_relay_data[PUCK_HID_SLOTS][16];	/* 9 for rumble, 4 for off */
static uint8_t g_relay_len[PUCK_HID_SLOTS];
static uint8_t g_relay_shots[PUCK_HID_SLOTS];
static struct k_spinlock g_relay_lock;

/* Slot 0's last command sent, for the link log */
static uint8_t g_sent_rid;
static uint32_t g_sent_ms;

/*
 * Queue a command for the controller, sent inside the next poll(s).
 *
 * The relay is NO-ACK on the wire, so `shots` sends the same command on that
 * many successive polls. One is right for anything self-correcting (a rumble
 * level, followed immediately by more rumble); a burst is right for anything
 * whose loss is permanent, like a stop or a power-off.
 */
void rf_link_relay(int slot, uint8_t rid, const uint8_t *data, uint8_t len,
		   uint8_t shots)
{
	if (slot < 0 || slot >= PUCK_HID_SLOTS) {
		return;
	}
	if (len > sizeof(g_relay_data[0])) {
		len = sizeof(g_relay_data[0]);
	}

	/*
	 * Locked against build_poll(). Relays arrive from the USB stack, the
	 * console, and the work queue that plays the wake chime, which outranks
	 * this thread and can preempt it mid-copy. A poll built from half an
	 * update would send one command's id with another's bytes.
	 */
	k_spinlock_key_t key = k_spin_lock(&g_relay_lock);

	g_relay_rid[slot] = rid;
	memcpy(g_relay_data[slot], data, len);
	g_relay_len[slot] = len;
	g_relay_shots[slot] = shots;

	k_spin_unlock(&g_relay_lock, key);
}

static void rf_queue_power_off(int slot)
{
	static const uint8_t OFF[4] = { 0x6f, 0x66, 0x66, 0x21 };  /* "off!" */

	rf_link_relay(slot, 0x9F, OFF, sizeof(OFF), RELAY_SHOTS);
}

/*
 * Relay a rumble level to the controller.
 *
 * The Steam Controller's output report 0x80 is
 *   [type][intensity16][left_speed16][gain][right_speed16][gain]
 * so the console's two motors map onto left/right speeds, with the larger as
 * overall intensity. Type 0x04 is rumble; 0 is the off report.
 *
 * A STOP is relayed as a BURST, an ON as a single frame. The relay is NO-ACK:
 * a dropped ON corrects itself microseconds later because the console streams
 * rumble continuously during play, but a dropped final STOP leaves the
 * controller latched buzzing with nothing following to correct it. The
 * Arduino build saw exactly that, "constant rumble that didn't stop", clearable
 * only by a replug.
 */
void rf_link_rumble(int slot, uint16_t low, uint16_t high)
{
	uint8_t p[9];
	bool on;

	if (slot < 0 || slot >= PUCK_HID_SLOTS) {
		return;
	}

	/*
	 * Rumble disabled: force silence rather than returning, so a disable
	 * that lands mid-buzz still sends the STOP. Skipping the frame outright
	 * would leave the controller latched buzzing with nothing to clear it.
	 */
	if (!g_cfg.rumble_enabled) {
		low = 0;
		high = 0;
	}

	/*
	 * Scaled by the configured percentage; the Arduino build shipped 200,
	 * i.e. the decoded amplitude doubled. Clamped to 16 bits.
	 */
	low = (uint16_t)MIN((uint32_t)low * g_cfg.rumble_scale_pct / 100u, 0xFFFFu);
	high = (uint16_t)MIN((uint32_t)high * g_cfg.rumble_scale_pct / 100u, 0xFFFFu);
	on = low || high;

	p[0] = on ? 0x04 : 0x00;
	p[1] = (uint8_t)((low > high ? low : high) & 0xFF);
	p[2] = (uint8_t)((low > high ? low : high) >> 8);
	p[3] = (uint8_t)(low & 0xFF);
	p[4] = (uint8_t)(low >> 8);
	p[5] = 0;
	p[6] = (uint8_t)(high & 0xFF);
	p[7] = (uint8_t)(high >> 8);
	p[8] = 0;

	rf_link_relay(slot, 0x80, p, sizeof(p), on ? 1 : RELAY_SHOTS);
}

/*
 * Build the poll payload, carrying a pending relay if there is one.
 *
 * TWO FRAMINGS, AND CHOOSING THE WRONG ONE IS SILENT. Confirmed from real
 * puck to controller sniffs:
 *
 *   type-01   E3 [2+len][01][rid][len][data...]   the command lands (executes)
 *   legacy    E3 [1+len][05][rid][data...]        the ordinary relay form
 *
 * The legacy form makes the controller discard any command 0x87 or above, so
 * power-off (0x9F) has to use type-01. But type-01 is a whitelist rather than a
 * default: only 0x9F and a few specific 0x87 registers go out that way, and
 * everything else, all haptics included (0x82 rumble, 0x85/0x86 ping and grip),
 * goes out legacy.
 *
 * Sending haptics as type-01 is silent. The controller does not act on them and
 * nothing reports an error, which is what a rumble that never worked looks like
 * from this side.
 *
 * With nothing pending the poll is a bare E3, one opcode byte, which is what a
 * real puck sends 93% of the time.
 *
 * Returns the payload length.
 */
static uint8_t build_poll(int slot, uint8_t *p)
{
	uint8_t len;
	uint8_t rid;
	uint8_t data[sizeof(g_relay_data[0])];
	bool land01;
	k_spinlock_key_t key;

	p[0] = 0xE3;

	/* Take the pending relay whole, under the lock rf_link_relay() writes
	 * it under, and frame from the copy.
	 */
	key = k_spin_lock(&g_relay_lock);
	if (!g_relay_shots[slot]) {
		k_spin_unlock(&g_relay_lock, key);
		return 1;
	}
	len = g_relay_len[slot];
	rid = g_relay_rid[slot];
	memcpy(data, g_relay_data[slot], len);
	g_relay_shots[slot]--;
	k_spin_unlock(&g_relay_lock, key);
	if (slot == 0) {
		g_sent_rid = rid;
		g_sent_ms = k_uptime_get_32();
	}

	/*
	 * Land only what must execute. 0x9F is power-off. The 0x87 registers
	 * the Arduino lands (LED brightness 0x2D, the id9 lizard keepalive, and
	 * the amplifier block 0x18/0x2E/0x34/0x35) are not sent by this port
	 * yet; when they are, they belong here too, and 0x30 must NOT land,
	 * because landing it freezes the gyro.
	 */
	land01 = (rid == 0x9F) || (rid == 0x87 && len && data[0] == 0x30);

	if (land01) {
		p[1] = (uint8_t)(2 + len);
		p[2] = 0x01;
		p[3] = rid;
		p[4] = len;
		memcpy(p + 5, data, len);
		return (uint8_t)(5 + len);
	}

	p[1] = (uint8_t)(1 + len);
	p[2] = 0x05;
	p[3] = rid;
	memcpy(p + 4, data, len);
	return (uint8_t)(4 + len);
}

/*
 * The puck's own chords: it watches the controller's input stream and acts on
 * combinations the controller itself knows nothing about.
 *
 *   Steam + Y            power the controller off (relayed as a 0x9F "off!")
 *   QAM held             wake a sleeping console (borrow the radio for BLE)
 *   back-4 + L3 + R3     register with a console
 *   back-4 + B           Pro Controller, kept, reboot
 *   back-4 + B + R1      Pro Controller + mouse, kept, reboot
 *   back-4 + A           Pro Controller 2, kept, reboot
 *   back-4 + X           Joy-Con pair, kept, reboot
 *   back-4 + Y           the dongle for one boot, reboot
 *
 * Read off the raw Steam Controller button word before anything masks it, and
 * timed rather than counted, since the poll rate varies. Each fires once per
 * hold and re-arms only on release.
 *
 * The presses are not masked here. Dongle mode forwards the raw 0x45 to Steam,
 * which owns the Steam button. Pro Controller mode masks each chord's buttons
 * in switch_pro_buttons(), which lists these same chords, so a new chord needs
 * an entry in both places.
 *
 * TB_* come from puck_input.h, so the bit positions have one home.
 */
#define CHORD_HOLD_MS 2000u

/* The wake is a single dedicated button, so it needs less of a hold than a
 * chord, but not none: waking takes the radio off RF for several seconds.
 */
#define WAKE_HOLD_MS  1000u

/* Power-off is two buttons that do nothing else together, with Y hidden
 * from the console and HOME held back while they are down, so it needs no
 * more than a moment, as Steam gives it.
 */
#define POWEROFF_HOLD_MS 250u

/* Buttons live at report bytes [2..6], little endian. */
static uint32_t buttons_of(const uint8_t *rep)
{
	return (uint32_t)rep[2] | ((uint32_t)rep[3] << 8) |
	       ((uint32_t)rep[4] << 16) | ((uint32_t)rep[5] << 24);
}

/*
 * One chord's hold timer, with the hold time given. Returns true on the single
 * poll where the hold first completes, so the caller acts exactly once.
 */
static bool chord_held_for(uint32_t b, uint32_t mask, uint32_t hold_ms,
			   uint32_t *since, bool *fired)
{
	uint32_t now = k_uptime_get_32();

	if ((b & mask) != mask) {
		*since = 0;
		*fired = false;
		return false;
	}

	if (*since == 0) {
		*since = now;
	} else if (!*fired && (now - *since) >= hold_ms) {
		*fired = true;
		return true;
	}
	return false;
}

/* The two-second chords: deliberate, awkward-on-purpose combinations. */
static bool chord_held(uint32_t b, uint32_t mask, uint32_t *since, bool *fired)
{
	return chord_held_for(b, mask, g_cfg.chord_hold_ms, since, fired);
}

/*
 * Reboot into the USB identity the mode chord has just saved. Called from the
 * chord itself when there is no chime, or by the mode chime from the work
 * queue once its last stop has left.
 */
/*
 * To or from the Joy-Con pair, leave as an unplug does. Back on the bus in
 * half a second, a game would not take the new controller without Change
 * Grip/Order. 3 s held both ways, 1 s did not. Between the Pro Controllers
 * the quick reboot switches with no prompt.
 */
#define MODE_GAP_MS	3000

static bool g_mode_gap;

static void mode_reboot(void)
{
	printk("rf: rebooting to re-enumerate\n");
	if (g_mode_gap) {
		switch2_hang_up();
		puck_usb_present(false);
		k_sleep(K_MSEC(MODE_GAP_MS));
	} else {
		k_sleep(K_MSEC(150));	/* let the console line flush */
	}
	sys_reboot(SYS_REBOOT_COLD);
}

/*
 * The type chords, matched EXACTLY: of the buttons, these and only these
 * are down. So back-4 + B and back-4 + B + R1 are two chords, and holding
 * more than either is neither. Buttons only: the word also carries touch
 * sensors a resting thumb sets, and grip sensors set whenever the
 * controller is held (puck_input.h).
 */
#define TB_KEYS	(TB_A | TB_B | TB_X | TB_Y | TB_QAM | TB_R3 | TB_VIEW |	\
		 TB_R4 | TB_R5 | TB_RB | TB_DDN | TB_DRT | TB_DLF | TB_DUP |	\
		 TB_MENU | TB_L3 | TB_STEAM | TB_L4 | TB_L5 | TB_LB |	\
		 TB_RPADC | TB_R2 | TB_LPADC | TB_L2)
#define TYPE_DONGLE	0xFF	/* not a type: the dongle, one boot */

static const struct {
	uint32_t keys;
	uint8_t type;
} TYPE_CHORDS[] = {
	{ CHORD_BACK4 | TB_B,         PUCK_TYPE_PRO1 },
	{ CHORD_BACK4 | TB_B | TB_RB, PUCK_TYPE_PRO1_MOUSE },
	{ CHORD_BACK4 | TB_A,         PUCK_TYPE_PRO2 },
	{ CHORD_BACK4 | TB_X,         PUCK_TYPE_PAIR },
	{ CHORD_BACK4 | TB_Y,         TYPE_DONGLE },
};

static uint32_t g_type_keys[PUCK_HID_SLOTS];
static uint32_t g_type_ms[PUCK_HID_SLOTS];
static bool g_type_fired[PUCK_HID_SLOTS];

/* True once, on the poll a type chord's hold completes, with its type. */
static bool type_chord_held(int slot, uint32_t b, uint8_t *type)
{
	uint32_t keys = b & TB_KEYS;
	uint32_t now = k_uptime_get_32();
	int pick = -1;

	for (int i = 0; i < ARRAY_SIZE(TYPE_CHORDS); i++) {
		if (keys == TYPE_CHORDS[i].keys) {
			pick = i;
		}
	}
	if (pick < 0 || keys != g_type_keys[slot]) {
		g_type_keys[slot] = keys;
		g_type_ms[slot] = now;
		g_type_fired[slot] = false;
		return false;
	}
	if (g_type_fired[slot] || now - g_type_ms[slot] < g_cfg.chord_hold_ms) {
		return false;
	}
	g_type_fired[slot] = true;
	*type = TYPE_CHORDS[pick].type;
	return true;
}

/* Become `type`, or the dongle: save it, chime, reboot. */
static void type_chord(int slot, uint8_t type)
{
	bool dongle = (type == TYPE_DONGLE);
	int chime;

	if (dongle ? !puck_usb_is_pro()
		   : (puck_usb_mode_now() == PUCK_USB_MODE_PRO &&
		      g_cfg.usb_type == type)) {
		printk("rf: slot%d type chord: already %s\n", slot,
		       dongle ? "the dongle" : puck_settings_type_name(type));
		return;
	}
	printk("rf: slot%d type chord: -> %s\n", slot,
	       dongle ? "VALVE DONGLE (Steam, until next power-up)"
		      : puck_settings_type_name(type));

	/* Save the meter before usb_type changes */
	if (puck_usb_is_pro()) {
		puck_input_meter_save(g_cfg.usb_type);
		switch2_usb_lag_save();
		puck_input_rev_save();
		rf_link_log_save();
		puck_settings_save_pending();
	}

	if (!dongle) {
		g_cfg.usb_type = type;
		if (puck_settings_save()) {
			printk("rf: type save FAILED: staying as we are\n");
			return;
		}
	}
	if (switch2_store_save_usb_mode(dongle ? PUCK_USB_MODE_DONGLE
					       : PUCK_USB_MODE_PRO)) {
		printk("rf: mode save FAILED: staying as we are\n");
		return;
	}

	g_mode_gap = type == PUCK_TYPE_PAIR || puck_usb_is_dual();
	chime = dongle ? PUCK_CHIME_DONGLE :
		type == PUCK_TYPE_PRO1_MOUSE ? PUCK_CHIME_MOUSE :
		type == PUCK_TYPE_PRO2 ? PUCK_CHIME_PRO2 :
		type == PUCK_TYPE_PAIR ? PUCK_CHIME_PAIR : PUCK_CHIME_PRO;
	if (g_cfg.mode_sound &&
	    puck_melody_play_chime(chime, slot, mode_reboot) == 0) {
		/*
		 * The chime reaches the controller through this thread's polls,
		 * so the reboot cannot happen here: the chime calls
		 * mode_reboot() once its last stop has left.
		 */
		printk("rf: mode chime, then rebooting\n");
	} else {
		mode_reboot();
	}
}


/*
 * THE PROFILE CHORD, only with TUNE_PROFILE_KEYS (profile.hotkey) set: all
 * four back paddles and one d-pad direction, with nothing else pressed, held
 * PROFILE_HOLD_MS. Up, right, down and left pick
 * profiles 1 to 4, and the controller beeps that many times. No restart: the
 * settings change where they are. The paddles hide the d-pad from the console
 * while held (switch_pro_buttons()).
 */
#define PROFILE_HOLD_MS 400u

static void profile_chime(int slot, int beeps)
{
	static struct puck_chime c;	/* too big for this thread's stack */

	memset(&c, 0, sizeof(c));
	c.version = PUCK_CHIME_VERSION;
	c.count = (uint8_t)beeps;
	for (int i = 0; i < beeps; i++) {
		c.notes[i].hz = 880;
		c.notes[i].ms = 70;
		c.notes[i].wait = 150;
		c.notes[i].haptic = PUCK_CHIME_CHANNEL_DEFAULT;
	}
	(void)puck_melody_play(slot, &c, puck_chime_gain(), NULL);
}

static void profile_chord(int slot, uint32_t b)
{
	static const uint32_t DIR[PUCK_PROFILES] = {
		TB_DUP, TB_DRT, TB_DDN, TB_DLF,
	};
	static uint32_t held_keys[PUCK_HID_SLOTS];
	static uint32_t held_ms[PUCK_HID_SLOTS];
	static bool fired[PUCK_HID_SLOTS];
	const uint32_t keys = b & TB_KEYS;
	const uint32_t now = k_uptime_get_32();
	int pick = -1;

	if (!(g_tune.flags & TUNE_PROFILE_KEYS)) {
		return;
	}
	for (int i = 0; i < PUCK_PROFILES; i++) {
		if (keys == (CHORD_BACK4 | DIR[i])) {
			pick = i;
		}
	}
	if (pick < 0 || keys != held_keys[slot]) {
		held_keys[slot] = keys;
		held_ms[slot] = now;
		fired[slot] = false;
		return;
	}
	if (fired[slot] || now - held_ms[slot] < PROFILE_HOLD_MS) {
		return;
	}
	fired[slot] = true;
	if (puck_settings_profile_pick((uint8_t)pick) == 0) {
		printk("rf: slot%d profile chord: profile %d\n", slot, pick + 1);
		profile_chime(slot, pick + 1);
	}
}

/*
 * AUTO POWER-OFF, g_tune.idle_min. The controller is turned off once it has
 * been put down and untouched for that many minutes: its grip sensors clear,
 * and no button, touch sensor, trigger or stick changing. Held, it is never
 * turned off, however long nothing is pressed.
 */
#define IDLE_STICK 3000		/* about 9% of travel */

static void idle_check(int slot, uint32_t b, const uint8_t *rep)
{
	static uint32_t prev_b[PUCK_HID_SLOTS];
	static int16_t ref[PUCK_HID_SLOTS][6];
	static uint32_t since[PUCK_HID_SLOTS];
	const uint32_t now = k_uptime_get_32();
	/* Named bits only: what the rest of the word does is not known */
	const uint32_t seen = b & (TB_KEYS | TB_LSTICKT | TB_RSTICKT |
				   TB_LPADT | TB_RPADT);
	bool active = (b & TB_GRIP) || seen != prev_b[slot] || !since[slot];

	prev_b[slot] = seen;
	/* The two triggers, then the four stick axes */
	for (int i = 0; i < 6; i++) {
		int16_t v = (int16_t)(rep[4 + 2 * i + 2] |
				      (rep[5 + 2 * i + 2] << 8));

		if (v - ref[slot][i] > IDLE_STICK ||
		    ref[slot][i] - v > IDLE_STICK) {
			ref[slot][i] = v;
			active = true;
		}
	}
	if (active || !g_tune.idle_min) {
		since[slot] = now | 1u;
		return;
	}
	if (now - since[slot] >= (uint32_t)g_tune.idle_min * 60000u) {
		printk("rf: slot%d put down for %u min: powering it off\n",
		       slot, g_tune.idle_min);
		since[slot] = now | 1u;
		rf_queue_power_off(slot);
		puck_hid_note_power_off(slot);
	}
}

static void chord_check(int slot, const uint8_t *rep)
{
	uint32_t b = buttons_of(rep);

	if (chord_held_for(b, TB_STEAM | TB_Y, POWEROFF_HOLD_MS, &g_chord_ms[slot],
			   &g_chord_fired[slot])) {
		printk("rf: slot%d Steam+Y held: powering the controller off\n",
		       slot);
		rf_queue_power_off(slot);
		/* Tell Steam now: the controller keeps streaming for about a
		 * second after being told to shut down, and without an explicit
		 * disconnect Steam keeps listing it as connected.
		 */
		puck_hid_note_power_off(slot);
	}

	/*
	 * The wake macro, on the QAM button, the three dots between the
	 * trackpads. This is what BLE exists for: the puck hands the radio
	 * over, calls the sleeping console, clears its lock screen, and takes
	 * the radio straight back.
	 *
	 * A dedicated button rather than a chord. QAM is unclaimed here: it
	 * carries a per-user remap code in the Arduino build, which this port
	 * leaves to the config screen.
	 *
	 * Held, not tapped. Waking takes the radio away from RF for several
	 * seconds, so a brush during play would drop the controller.
	 *
	 * Everything after this point happens on the main work queue: this is
	 * the RF thread, and it is about to be told to stop.
	 */
	if (chord_held_for(b, TB_QAM, g_cfg.wake_hold_ms, &g_wake_chord_ms[slot],
			   &g_wake_chord_fired[slot])) {
		printk("rf: slot%d QAM held: asking for a console wake\n",
		       slot);
		switch2_request_wake(slot);
	}

	/*
	 * All four back paddles + both stick clicks: register with a console.
	 *
	 * No face button, for the reason spelled out on the mode chord below:
	 * Steam owns the controller in dongle mode and binds every face button
	 * to something, so holding one as part of a chord makes Steam act on it
	 * too. Stick clicks are a deliberate grip and Steam does little with
	 * them.
	 *
	 * This is here so registration can happen at the console. Every other
	 * way in needs a PC, because the config page and the `p` key both work
	 * by rebooting into pairing mode, and Pro Controller mode never gets
	 * there anyway.
	 */
	if (chord_held(b, CHORD_BACK4 | TB_L3 | TB_R3, &g_reg_chord_ms[slot],
		       &g_reg_chord_fired[slot])) {
		printk("rf: slot%d back-4 + L3 + R3: registering with a console\n",
		       slot);
		switch2_request_register();
	}

	/*
	 * THE TYPE CHORDS: all four back paddles plus buttons by their printed
	 * label, held chord.hold_ms, with nothing else pressed. Each picks a
	 * controller type and keeps it for every power-up after, or the dongle
	 * for one; see TYPE_CHORDS.
	 *
	 * Face buttons, which Steam binds in dongle mode, so there the hold
	 * also clicks in Steam. As a controller the four paddles hide them from
	 * the console while held (switch_pro_buttons()).
	 *
	 * The reboot is the point. USB identity is declared before any host
	 * software exists, so becoming something else means going away and
	 * coming back, and the puck is usually in a dock where nobody can
	 * replug it.
	 */
	uint8_t pick;

	if (type_chord_held(slot, b, &pick)) {
		type_chord(slot, pick);
	}

	profile_chord(slot, b);
	idle_check(slot, b, rep);

	/*
	 * The dual test: a press on the left Joy-Con's half (the d-pad, LB,
	 * LT, Menu as Minus, the left stick click) brings it back if it is
	 * off the console, as a press on a real Joy-Con does. On the press,
	 * not while held.
	 */
	if (slot == 0 && puck_usb_is_dual()) {
		static uint32_t prev;
		const uint32_t left = TB_DUP | TB_DDN | TB_DLF | TB_DRT |
				      TB_LB | TB_L2 | TB_MENU | TB_L3;

		if ((b & left) & ~prev) {
			switch2_dual_left_pressed();
		}
		prev = b & left;
	}
}

/*
 * Decode an F1 input reply and forward every input report it carries to Steam.
 *
 * The reply is a list of TLVs starting at offset 3: [len][type][payload...].
 * Type 6 is a HID input report, and its first payload byte is the report id,
 * 0x45 on legacy firmware, 0x42 since the mid-2026 controller update. Both
 * decode identically: the 0x42 body [0..45] is byte-for-byte the same layout,
 * it just adds trailing bytes and two always-on status bits nothing reads.
 *
 * WALK ALL THE TLVs, not just the first: taking only [0] halves the report rate.
 * `idx` is int rather than uint8_t on purpose. A length byte of 0xFE would
 * wrap `idx += tlen + 2` mod 256 and spin forever, hanging USB.
 */
/* Reports that carried the motion, and ones too short to; see the status. */
static uint32_t g_motion_full, g_motion_short;
static uint8_t g_short_len;

/* When slot 0's newest report arrived, on the rf_micros() clock. */
static uint32_t g_fresh_us;
static bool g_fresh_any;

bool rf_link_fresh_us(uint32_t *us)
{
	*us = g_fresh_us;
	return g_fresh_any;
}

/*
 * THE CONTROLLER'S BATTERY. Report 0x43, 14 bytes, in the same type-6 TLV as
 * the input reports (layout from SDL's controller_structs.h,
 * TritonBatteryStatus_t): [0] charge state (1 discharging, 2 charging,
 * 4 charged), [1] level in percent, [2..3] battery millivolts, little-endian.
 * Kept for slot 0 only, which is the controller the console sees.
 *
 * g_seen lists every (TLV type, report id) pair slot 0 has sent since boot,
 * so a controller firmware that reports the battery some other way shows up
 * in the status instead of as a silent "not reported".
 */
static struct {
	bool have;
	uint8_t state, level;
	uint16_t mv;
	int64_t at_ms;
} g_batt;
static struct { uint8_t type, id; } g_seen[8];
static uint8_t g_seen_n;

static void seen_note(uint8_t type, uint8_t id)
{
	for (uint8_t i = 0; i < g_seen_n; i++) {
		if (g_seen[i].type == type && g_seen[i].id == id) {
			return;
		}
	}
	if (g_seen_n < ARRAY_SIZE(g_seen)) {
		g_seen[g_seen_n].type = type;
		g_seen[g_seen_n].id = id;
		g_seen_n++;
	}
}

bool rf_link_battery(uint8_t *level, uint8_t *state, uint16_t *mv)
{
	if (!g_batt.have || !rf_link_slot_conn(0)) {
		return false;
	}
	*level = g_batt.level;
	*state = g_batt.state;
	*mv = g_batt.mv;
	return true;
}

void rf_link_status_battery(void)
{
	if (g_batt.have && rf_link_slot_conn(0)) {
		printk("battery=%u\nbattery_state=%u\nbattery_mv=%u\nbattery_age=%u\n",
		       g_batt.level, g_batt.state, g_batt.mv,
		       (unsigned)((k_uptime_get() - g_batt.at_ms) / 1000));
	}
	printk("reports=");
	for (uint8_t i = 0; i < g_seen_n; i++) {
		printk("%s%u:%02x", i ? " " : "", g_seen[i].type, g_seen[i].id);
	}
	printk("\n");
}

static void rf_decode_f1(int slot, uint8_t rxlen)
{
	int idx = 3;
	int end = rxlen + 2;

	while (idx + 1 < end) {
		uint8_t tlen = rfrx[idx];
		uint8_t ttype = rfrx[idx + 1];

		if (tlen == 0) {
			break;
		}

		if (slot == 0 && tlen >= 1 &&
		    (size_t)(idx + 2) + tlen <= sizeof(rfrx)) {
			seen_note(ttype, rfrx[idx + 2]);
			if (ttype == 6 && tlen >= 5 && rfrx[idx + 2] == 0x43) {
				const uint8_t *b = &rfrx[idx + 3];

				g_batt.state = b[0];
				g_batt.level = MIN(b[1], 100);
				g_batt.mv = (uint16_t)(b[2] | (b[3] << 8));
				g_batt.at_ms = k_uptime_get();
				g_batt.have = true;
			}
		}

		/* Only a report that fits ENTIRELY inside rfrx: a short or
		 * garbled TLV must never let the decode read past the buffer.
		 */
		if (ttype == 6 && tlen >= 28 &&
		    (size_t)(idx + 2) + tlen <= sizeof(rfrx) &&
		    (rfrx[idx + 2] == 0x45 || rfrx[idx + 2] == 0x42)) {
			const uint8_t *rep = &rfrx[idx + 2];
			bool fresh = rep[1] != g_last_seq[slot];

			/* rep[1] is the sequence counter; a repeat means the
			 * poll caught the same report twice.
			 */
			if (fresh) {
				g_last_seq[slot] = rep[1];
				g_fresh[slot]++;
				if (slot == 0) {
					g_fresh_us = rf_micros();
					g_fresh_any = true;
					switch2_usb_lag_fresh();
				}
			}

			/* Chords are read from every report, fresh or not: a
			 * held combo repeats the same sequence number.
			 */
			chord_check(slot, rep);

			/* Decode into the shared input state every output mode
			 * reads. That is what makes the puck a CONTROLLER
			 * rather than a relay.
			 */
			{
				int got = MIN((int)tlen, end - (idx + 2));

				if (puck_input_update(slot, rep, got)) {
					g_motion_full++;
				} else {
					g_motion_short++;
					g_short_len = (uint8_t)got;
				}
			}
			if (slot == 0) {
				struct puck_input in;

				if (puck_input_get(0, &in)) {
					switch_pro_track(&in);
				}
			}

			/* Low latency, rf_link_task() sends once the whole reply is
			 * decoded: from here the first of two reports would
			 * take the endpoint and the newer one would be skipped.
			 */
			if (fresh && slot == 0 && !rf_link_pass_sends()) {
				switch2_usb_input_ready();
			}

			puck_hid_send_input(slot, rep[0], rep + 1,
					    (uint16_t)(tlen - 1));
		}

		idx += tlen + 2;
	}
}
/*
 * Poll one slot and collect the controller's reply.
 *
 * The poll is a BARE 0xE3, one opcode byte, nothing else. That is what a real
 * puck sends: of 2003 polls in the reference air capture, 1857 were bare E3,
 * and the very first frame of the session was answered by an F1 input report
 * immediately. An earlier reverse-engineering "recipe" claimed 0xE7 awake-
 * announce plus a GET-report-0x45 sub-TLV were required; the capture says
 * otherwise, so the bare form is what gets ported.
 *
 * S1 carries the PID cycled per slot, with the low bit set (g_e3mode 1 in the
 * Arduino build): cycling the ESB PID is what drains the controller's report
 * queue at full rate, roughly 400 reports/s against ~60 with a fixed PID.
 *
 * Returns the reply length, or 0 on a silent poll.
 */
/*
 * HOW LONG A POLL HOLDS THE RADIO, from the first register write to the
 * radio disabled again, split by whether the controller answered. This is
 * the slot the RF link would need if it shared the radio with BLE instead
 * of taking it over. Printed by rf_link_dump().
 */
struct poll_time {
	uint32_t n, sum, min, max;
};

static struct poll_time g_pt_reply, g_pt_silent;

/* Replies the window closed on mid packet, which count as missed polls. A
 * reply ends about 350 us into the window, so this stays at zero.
 */
static uint32_t g_rt_cut;

static void poll_time_add(struct poll_time *p, uint32_t us)
{
	p->n++;
	p->sum += us;
	if (p->n == 1 || us < p->min) {
		p->min = us;
	}
	if (us > p->max) {
		p->max = us;
	}
}

/*
 * The radio half of a poll: send it, listen up to rx_win_us, and return the
 * length of an F-type reply left in rfrx, or 0. Prints nothing and takes no
 * locks but the relay's spinlock, so it can run in the radio interrupt.
 */
static enum { HEARD_NOTHING, HEARD_PART, HEARD_GARBLED, HEARD_OTHER, HEARD_REPLY } g_heard;
static int8_t g_heard_dbm;	/* the reply, or the bare channel for NOTHING */

static uint8_t rf_poll_radio(int slot, uint32_t rx_win_us)
{
	uint8_t s1 = (uint8_t)(((g_poll_pid[slot]++ & 3) << 1) | 1);
	uint32_t t_start = rf_micros();
	uint32_t t0;
	uint8_t plen;
	uint8_t rxlen = 0;

	g_polls++;

	memset(rftx, 0, sizeof(rftx));
	plen = build_poll(slot, rftx + 2);
	rftx[0] = plen;
	rftx[1] = s1;

	rf_config(RF_SESS_CH);
	rf_set_addr(g_sess_base[slot], g_sess_prefix[slot]);

	NRF_RADIO->PACKETPTR = (uint32_t)rftx;
	NRF_RADIO->SHORTS = RADIO_SHORTS_READY_START_Msk |
			    RADIO_SHORTS_END_DISABLE_Msk;
	NRF_RADIO->EVENTS_DISABLED = 0;
	NRF_RADIO->TASKS_TXEN = 1;
	rf_wait_disabled();
	NRF_RADIO->EVENTS_DISABLED = 0;

	NRF_RADIO->PACKETPTR = (uint32_t)rfrx;
	rfrx[0] = 0;
	NRF_RADIO->SHORTS = RADIO_SHORTS_READY_START_Msk |
			    RADIO_SHORTS_ADDRESS_RSSISTART_Msk |
			    RADIO_SHORTS_DISABLED_RSSISTOP_Msk;
	NRF_RADIO->EVENTS_END = 0;
	NRF_RADIO->EVENTS_ADDRESS = 0;
	NRF_RADIO->TASKS_RXEN = 1;

	/* The reply returns EARLY on EVENTS_END, so this window is only paid in
	 * full on a genuinely silent poll. 1200 us is the proven value. It was
	 * once raised to 2000 and that alone dropped the report rate, because a
	 * no-reply poll then no longer fits inside the 4 ms cycle.
	 */
	t0 = rf_micros();
	while (!NRF_RADIO->EVENTS_END && (rf_micros() - t0) < rx_win_us) {
	}

	g_heard = NRF_RADIO->EVENTS_ADDRESS ? HEARD_PART : HEARD_NOTHING;
	if (!NRF_RADIO->EVENTS_END && NRF_RADIO->EVENTS_ADDRESS) {
		g_rt_cut++;
	}
	if (g_heard == HEARD_NOTHING && !NRF_RADIO->EVENTS_END &&
	    puck_log_on(LOG_RADIO)) {
		/* Still listening: how loud the channel is without us */
		t0 = rf_micros();
		NRF_RADIO->EVENTS_RSSIEND = 0;
		NRF_RADIO->TASKS_RSSISTART = 1;
		while (!NRF_RADIO->EVENTS_RSSIEND && rf_micros() - t0 < 10u) {
		}
	}
	g_heard_dbm = -(int8_t)(NRF_RADIO->RSSISAMPLE & 0x7F);

	if (NRF_RADIO->EVENTS_END) {
		bool crcok = NRF_RADIO->CRCSTATUS & 1;

		NRF_RADIO->EVENTS_END = 0;
		rxlen = rfrx[0];

		/*
		 * Only F-type replies (0xF1 input, 0xF2 disconnect, 0xF3
		 * status) count as a bonded controller. Every puck shares the
		 * "ibex" address and CRC config, so a second puck's E-type
		 * beacon lands here too, and without this gate its traffic
		 * would mark the link alive.
		 */
		if (!crcok) {
			g_crc_bad++;
			rxlen = 0;
			g_heard = HEARD_GARBLED;
		} else if (!rxlen || rxlen > 96 || rfrx[2] < 0xF0) {
			rxlen = 0;
			g_heard = HEARD_OTHER;
		} else {
			g_heard = HEARD_REPLY;
		}
	}

	NRF_RADIO->TASKS_DISABLE = 1;
	rf_wait_disabled();
	NRF_RADIO->EVENTS_DISABLED = 0;
	poll_time_add(rxlen ? &g_pt_reply : &g_pt_silent,
		      rf_micros() - t_start);
	return rxlen;
}

/*
 * The rest of a poll, once the radio is down: an F-type reply of rxlen in
 * rfrx marks the controller live and, for 0xF1, carries its input. Separate
 * from rf_poll_radio() so that half can run between BLE events, in the
 * radio interrupt, and this one in the RF thread.
 */
/*
 * TURN THE CONTROLLER'S MOTION ON. Since its mid-2026 update (report 0x42)
 * the controller samples its IMU once at connect and then repeats that
 * reading, timestamp and all, until a host sets register 0x30. Steam does,
 * but its settings are answered here and never relayed. So the puck sets it,
 * to SDL's raw accelerometer and gyro, on connect and every few seconds.
 */
#define IMU_MODE_RAW	0x18
#define IMU_ON_EVERY_MS	5000u

static uint32_t g_imu_on_ms[PUCK_HID_SLOTS];

static void rf_imu_on(int slot, bool connected_now)
{
	static const uint8_t IMU_ON[] = { 0x30, IMU_MODE_RAW, 0x00 };
	uint32_t now = k_uptime_get_32();

	if (!connected_now && now - g_imu_on_ms[slot] < IMU_ON_EVERY_MS) {
		return;
	}
	g_imu_on_ms[slot] = now;
	rf_link_relay(slot, 0x87, IMU_ON, sizeof(IMU_ON), 1);
}

static void rf_poll_process(int slot, uint8_t rxlen)
{
	bool was_live = rf_link_slot_live(slot);
	uint32_t now = k_uptime_get_32();
	static unsigned stalls;

	/* Gaps long enough for the console to see a held button, a few per
	 * boot.
	 */
	if (was_live && now - g_link_ms[slot] >= 100 && stalls < 20) {
		stalls++;
		boot_record_rf_stall(now - g_link_ms[slot], rf_link_shared());
	}

	puck_trace_stage(TR_RF_LIVE);
	wake_timing_mark(WT_RF_LIVE);
	g_link_ms[slot] = now;
	rf_imu_on(slot, !was_live);
	g_replies++;
	if (rfrx[2] == 0xF1) {
		g_f1[slot]++;
		rf_decode_f1(slot, rxlen);
	}
}

/*
 * THE LINK LOG: every silence of slot 0 in a session that ended, and what was
 * heard meanwhile. The longest few are kept whole. Saved with the other
 * records when the controller turns off or changes type.
 *
 * Nothing heard on a quiet channel is a controller that did not answer or
 * was too faint; nothing on a loud one, or garbled replies, interference; and
 * a gap between polls is the puck itself not asking.
 */
#define LINK_VERSION	1
#define LINK_DROPS	10
#define LINK_DROP_MS	40u	/* two missed polls or more at either rate */
#define LINK_MIN_MS	20000u

struct link_drop {
	uint32_t at_ms, ms;		/* since boot; how long */
	uint16_t polls, garbled, part;	/* asked; heard, but not whole */
	uint16_t poll_gap;		/* the longest without asking, ms */
	uint16_t sent_ago;		/* since the last command to it, ms */
	uint8_t sent_rid;
	int8_t before;			/* its last reply's strength, dBm */
	int8_t noise, noise_max;	/* the channel during, dBm */
};

static struct link_rec {
	uint8_t version, channel, low_latency, n;
	uint32_t s, replies, polls;
	int32_t dbm_sum;
	int8_t dbm_min, pad[3];
	uint32_t drops, long_drops;	/* 40 ms and up; half a second and up */
	uint32_t lost_ms;
	struct link_drop d[LINK_DROPS];
} g_log;

static struct {
	struct link_drop d;
	int32_t noise_sum;
	uint32_t noise_n, last_poll;
	int8_t dbm;
} g_quiet;

static void link_note(bool answered)
{
	uint32_t now = k_uptime_get_32();
	uint32_t gap = g_quiet.last_poll ? now - g_quiet.last_poll : 0;
	struct link_drop *d = &g_quiet.d;

	g_quiet.last_poll = now;
	if (!g_link_ms[0]) {
		return;			/* not heard from yet */
	}
	g_log.polls++;
	d->poll_gap = (uint16_t)MAX(d->poll_gap, MIN(gap, 65535u));
	if (!answered) {
		if (!d->polls) {
			d->before = g_quiet.dbm;
			d->sent_rid = g_sent_rid;
			d->sent_ago = (uint16_t)MIN(now - g_sent_ms, 65535u);
			d->noise_max = -127;
		}
		d->polls += d->polls < 65535 ? 1 : 0;
		d->garbled += g_heard == HEARD_GARBLED ? 1 : 0;
		d->part += g_heard == HEARD_PART || g_heard == HEARD_OTHER ? 1 : 0;
		if (g_heard == HEARD_NOTHING) {
			g_quiet.noise_sum += g_heard_dbm;
			g_quiet.noise_n++;
			d->noise_max = MAX(d->noise_max, g_heard_dbm);
		}
		return;
	}

	/* g_link_ms still holds the answer before this one */
	d->ms = now - g_link_ms[0];
	if (d->ms >= LINK_DROP_MS) {
		int at = g_log.n;

		d->at_ms = now - d->ms;
		d->noise = g_quiet.noise_n ?
			   (int8_t)(g_quiet.noise_sum / (int32_t)g_quiet.noise_n) : 0;
		g_log.drops++;
		g_log.long_drops += d->ms >= 500u ? 1 : 0;
		g_log.lost_ms += d->ms;
		if (g_log.n < LINK_DROPS) {
			g_log.n++;
		} else {
			at = 0;
			for (int i = 1; i < LINK_DROPS; i++) {
				if (g_log.d[i].ms < g_log.d[at].ms) {
					at = i;
				}
			}
			if (g_log.d[at].ms >= d->ms) {
				at = -1;
			}
		}
		if (at >= 0) {
			g_log.d[at] = *d;
		}
	}
	memset(d, 0, sizeof(*d));
	g_quiet.noise_sum = 0;
	g_quiet.noise_n = 0;
	g_quiet.dbm = g_heard_dbm;
	g_log.replies++;
	g_log.dbm_sum += g_heard_dbm;
	g_log.dbm_min = MIN(g_log.dbm_min, g_heard_dbm);
}

static void link_stamp(struct link_rec *r)
{
	r->version = LINK_VERSION;
	r->channel = RF_SESS_CH;
	r->low_latency = rf_link_fast() ? 1 : 0;
	r->s = k_uptime_get_32() / 1000u;
}

void rf_link_log_clear(void)
{
	unsigned int key = irq_lock();

	memset(&g_log, 0, sizeof(g_log));
	irq_unlock(key);
}

void rf_link_log_save(void)
{
	if (puck_usb_has_dongle() || k_uptime_get_32() < LINK_MIN_MS ||
	    !g_log.replies) {
		return;
	}
	link_stamp(&g_log);
	(void)switch2_store_save_link(&g_log, sizeof(g_log));
}

/* $link: this session's if there is one, or the saved one */
void rf_link_log_dump(void)
{
	static struct link_rec r;
	unsigned int key = irq_lock();

	r = g_log;
	irq_unlock(key);
	if (r.replies && !puck_usb_has_dongle()) {
		link_stamp(&r);
		printk("live=1\n");
	} else if (!switch2_store_load_link(&r, sizeof(r)) ||
	    r.version != LINK_VERSION || !r.replies) {
		return;
	}
	printk("s=%u\nchannel=%u\nlow=%u\npolls=%u\nreplies=%u\n", r.s,
	       r.channel, r.low_latency, r.polls, r.replies);
	printk("dbm=%d\ndbm_min=%d\ndrops=%u\nlong=%u\nlost_ms=%u\n",
	       (int)(r.dbm_sum / (int32_t)r.replies), r.dbm_min, r.drops,
	       r.long_drops, r.lost_ms);
	for (int i = 0; i < MIN(r.n, LINK_DROPS); i++) {
		const struct link_drop *d = &r.d[i];

		printk("note=%u %u %u %u %u %u %u %u %d %d %d\n", d->at_ms, d->ms,
		       d->polls, d->garbled, d->part, d->poll_gap, d->sent_ago,
		       d->sent_rid, d->before, d->noise, d->noise_max);
	}
}

static uint8_t rf_poll_slot(int slot)
{
	/*
	 * One poll, the full window, no retry. A build that gave up early,
	 * tried again at once and moved its polls about to suit the USB side
	 * lost the controller for up to 100 ms at a time.
	 */
	bool was_live = rf_link_slot_live(slot);
	uint8_t rxlen = rf_poll_radio(slot, RF_RX_WIN_US);

	if (slot == 0 && puck_log_on(LOG_RADIO)) {
		link_note(rxlen != 0);
	}
	if (slot == 0 && was_live) {
		switch2_usb_lag_poll(rxlen != 0);
	}
	if (slot == 0) {
		/* Gone quiet: look for it on every pass, not 10 times a second */
		static bool heard;

		if (rxlen) {
			heard = true;
		} else if (heard && !was_live) {
			heard = false;
			g_boost_until = k_uptime_get_32() + RF_LOST_BOOST_MS;
		}
	}

	if (rxlen) {
		rf_poll_process(slot, rxlen);
	}
	return rxlen;
}

/*
 * SHARING THE RADIO WITH BLE. Shared, BLE stays up and the RF link polls
 * between its events, from raught_radio_idle_hook(), which the BLE
 * controller calls with the radio idle (patches/lll-radio-idle-hook.patch).
 *
 * A Joy-Con connection has an event every 5 ms of about 1 ms, and an
 * answered poll takes 0.48 ms, so one fits each gap. The hook polls at most
 * every RF_SHARE_PERIOD_US and listens RF_SHARE_RX_WIN_US, so even a silent
 * poll ends before the next event.
 *
 * Only slot 0, and only the radio half of a poll, runs in the interrupt.
 * Decoding and chords wait for the RF thread, woken by g_share_sem.
 */
#define RF_SHARE_PERIOD_US	9500u
#define RF_SHARE_RX_WIN_US	1000u
#define RF_SHARE_BEACON_US	250000u

static volatile bool g_shared;
static uint32_t g_share_last_us, g_share_beacon_us;
static uint8_t g_share_rx[RF_BUF_LEN];
static volatile uint8_t g_share_rxlen;
static uint32_t g_share_hooks, g_share_polls;
static K_SEM_DEFINE(g_share_sem, 0, 1);

void raught_radio_idle_hook(void)
{
	uint32_t now;
	uint8_t rxlen;

	if (!g_shared) {
		return;
	}
	g_share_hooks++;
	if (!puck_hid_bond(0)) {
		return;
	}
	now = rf_micros();
	if (g_share_last_us && now - g_share_last_us < RF_SHARE_PERIOD_US) {
		return;
	}
	g_share_last_us = now;

	/* Dark: a discovery beacon now and then, as rf_link_task() sends. */
	if (!rf_link_slot_live(0) &&
	    now - g_share_beacon_us >= RF_SHARE_BEACON_US) {
		g_share_beacon_us = now;
		rf_link_beacon(0, true);
	} else {
		g_share_polls++;
		rxlen = rf_poll_radio(0, RF_SHARE_RX_WIN_US);
		if (rxlen) {
			memcpy(g_share_rx, rfrx, MIN((unsigned)rxlen + 2u,
						     sizeof(g_share_rx)));
			g_share_rxlen = rxlen;
			k_sem_give(&g_share_sem);
		}
	}
	rf_radio_release();
}

/*
 * Begin sharing: the clock, the crystal and the session addresses the RF
 * link needs, without taking the radio from BLE. From thread context, after
 * bt_enable().
 */
void rf_link_share_start(void)
{
	rf_time_init();
	if (rf_hfclk_on() == 0) {
		printk("rf: sharing the radio with BLE\n");
	}
	rf_link_init();
	g_shared = true;
}

/* Stop sharing: the RF thread polls on its own again once set active. From
 * thread context, with BLE disabled.
 */
void rf_link_share_stop(void)
{
	g_shared = false;
}

bool rf_link_shared(void)
{
	return g_shared;
}

/* While sharing, the poll and reply counts into the boot record. */
void rf_link_note_counts(void)
{
	static uint32_t crc_noted, cut_noted;

	if (g_shared) {
		boot_record_rf_counts(g_share_polls, g_replies);
		/* Garbled replies point to interference, missing ones do not. */
		if (g_crc_bad != crc_noted) {
			crc_noted = g_crc_bad;
			boot_record_rf_crc(g_crc_bad);
		}
		if (g_rt_cut != cut_noted) {
			cut_noted = g_rt_cut;
			boot_record_rf_cut(g_rt_cut);
		}
	}
}

/* The RF thread's half while shared: process what the hook received. */
static void rf_share_task(void)
{
	static uint32_t last_report, last_note;
	static bool noted_live;
	uint32_t now;

	if (k_sem_take(&g_share_sem, K_MSEC(10)) == 0 && g_share_rxlen) {
		uint8_t rxlen = g_share_rxlen;

		g_share_rxlen = 0;
		memcpy(rfrx, g_share_rx, MIN((unsigned)rxlen + 2u, sizeof(rfrx)));
		rf_poll_process(0, rxlen);
		if (!noted_live) {
			noted_live = true;
			boot_record_event(BOOT_EV_RF_SHARED);
		}
	}

	now = k_uptime_get_32();
	if (now - last_note >= 20000) {
		last_note = now;
		rf_link_note_counts();
	}
	if (now - last_report >= 2000) {
		last_report = now;
		printk("rf shared: %u hooks, %u polls, %u replies, %u crc-bad, "
		       "slot0 %s, motion %u full %u short (last %u bytes)\n",
		       (unsigned)g_share_hooks,
		       (unsigned)g_share_polls, (unsigned)g_replies,
		       (unsigned)g_crc_bad,
		       rf_link_slot_live(0) ? "LIVE" : "dark",
		       (unsigned)g_motion_full, (unsigned)g_motion_short,
		       (unsigned)g_short_len);
	}
}

bool rf_link_slot_live(int slot)
{
	if (slot < 0 || slot >= PUCK_HID_SLOTS || !g_link_ms[slot]) {
		return false;
	}
	/* 500 ms, matching the Arduino build: long enough to ride out a few
	 * missed polls, short enough that a powered-off controller stops being
	 * reported as connected almost immediately.
	 */
	return (k_uptime_get_32() - g_link_ms[slot]) < 500u;
}

void rf_link_set_active(bool active)
{
	g_active = active;
	if (active) {
		g_beacons = 0;
		g_replies = 0;
		g_boost_until = k_uptime_get_32() + RF_BOOST_MS;
	}
}

void rf_link_task(void)
{
	static uint32_t last_report;
	uint32_t now = k_uptime_get_32();

	bool boost;

	if (!g_active) {
		return;
	}

	/* See RF_BOOST_MS. */
	boost = (int32_t)(g_boost_until - now) > 0;
	for (int s = 0; boost && s < PUCK_HID_SLOTS; s++) {
		if (puck_hid_bond(s) && rf_link_slot_live(s)) {
			boost = false;
		}
	}

	BUILD_ASSERT(PUCK_HID_SLOTS > 1);
	for (int s = 0; s < PUCK_HID_SLOTS; s++) {
		bool live;

		/* Slot 0 is done: send before the other slots take time. New
		 * input or not, since the console expects a steady stream.
		 */
		if (s == 1 && rf_link_pass_sends()) {
			switch2_usb_input_ready();
		}

		if (!puck_hid_bond(s)) {
			continue;
		}

		live = rf_link_slot_live(s);

		/*
		 * BACK OFF ON A DARK SLOT. A bonded slot whose controller is
		 * switched off, or which holds a stale bond, otherwise burns
		 * the full RX window every cycle and re-beacons on channel 2,
		 * dragging the radio off the session channel where a live
		 * controller is waiting. With one stale bond alongside one live
		 * one, the reply rate fell from 99% to 63% with 596 CRC errors
		 * and the input stuttered.
		 *
		 * So a slot silent for a while gets probed a few times a second
		 * instead. A live slot is never throttled.
		 */
		if (!live && !boost && (now - g_probe_ms[s]) < RF_DARK_PROBE_MS) {
			continue;
		}
		if (!live) {
			g_probe_ms[s] = now;
		}

		rf_poll_slot(s);

		/* Discovery is how a controller that has just powered on finds
		 * this puck's session address. Sent only while the slot is
		 * dark: once it answers polls, the beacon is pure airtime and a
		 * hop to channel 2 and back.
		 */
		if (!rf_link_slot_live(s) &&
		    (now - g_beacon_ms[s]) >= (boost ? RF_BOOST_BEACON_MS : 250u)) {
			g_beacon_ms[s] = now;
			rf_link_beacon(s, true);
		}
	}

	if (now - last_report >= 2000) {
		static uint32_t last_polls, last_fresh;
		uint32_t sh, sth;
		uint32_t dt = last_report ? now - last_report : 2000u;

		last_report = now;
		puck_input_snap_stats(&sh, &sth);
		printk("rf: %u polls, %u replies, %u crc-bad | %s loop, "
		       "%u polls/s, %u new reports/s | snap: %u held, %u thumb |",
		       (unsigned)g_polls, (unsigned)g_replies,
		       (unsigned)g_crc_bad, rf_link_fast() ? "4 ms" : "10 ms",
		       (unsigned)((g_polls - last_polls) * 1000u / dt),
		       (unsigned)((g_fresh[0] - last_fresh) * 1000u / dt),
		       (unsigned)sh, (unsigned)sth);
		last_polls = g_polls;
		last_fresh = g_fresh[0];
		for (int s = 0; s < PUCK_HID_SLOTS; s++) {
			if (!puck_hid_bond(s)) {
				continue;
			}
			printk(" slot%d %s (F1 %u)", s,
			       rf_link_slot_live(s) ? "LIVE" : "dark",
			       (unsigned)g_f1[s]);
		}
		printk("\n");
	}
}

/*
 * The RF layer gets its own thread rather than a slot in main's heartbeat
 * loop, which runs at 5 s, three orders of magnitude too slow for a link
 * whose poll cycle is 4 ms. Gated on g_active, so it does nothing while BLE
 * owns the radio: beaconing over a live BLE connection would trample the
 * controller's own radio events.
 *
 * Priority is deliberately BELOW the BLE stack's: this thread busy-waits inside
 * the RX window, and it must never be able to starve the link layer during a
 * handover.
 */
#define RF_THREAD_STACK 1024
#define RF_THREAD_PRIO  7

/*
 * THE LOW-LATENCY LOOP, CFG_LOW_LATENCY. The default pass is poll, service USB,
 * sleep 10 ms: about 11 ms a cycle, so a press waits up to that long to be
 * polled at all, whatever the USB endpoint's 1 ms interval. 4 ms is the poll
 * cycle Valve's own dongle runs, and the Pro Controller's STREAM_MS of 8 then
 * becomes the real report rate instead of a floor that 10 ms always passed.
 *
 * Never in dongle mode. A faster loop there once wedged the CDC console, and
 * the config page that turns this off talks over that console. Never while
 * the radio is shared with BLE either; that path has its own timing.
 */
#define RF_FAST_PERIOD_MS 4

bool rf_link_fast(void)
{
	return (g_cfg.pad_sticks & CFG_LOW_LATENCY) && !puck_usb_has_dongle() &&
	       (puck_usb_is_pro() || puck_usb_is_pro2());
}

bool rf_link_pass_sends(void)
{
	return rf_link_fast() && puck_usb_is_pro2() && !g_shared;
}

/*
 * THE CHANNEL SCAN, $scan. How loud each channel is with nobody talking to
 * this puck: the session channel is picked by hand (rf.channel), and a busy
 * one costs replies.
 *
 * Done a slice at a time after a pass, in the time the pass leaves, so the
 * controller stays connected throughout. Each slice listens on one channel
 * for SCAN_SLICE_US and reads the signal strength over and over; the
 * channels go round SCAN_ROUNDS times, so each is heard at SCAN_ROUNDS
 * moments spread over the whole scan rather than once. Wi-Fi comes in bursts,
 * and one look at a channel mostly misses them.
 *
 * Per channel, the loudest reading and the share of readings over
 * SCAN_BUSY_DBM.
 */
#define SCAN_CH_MIN	2
#define SCAN_CH_MAX	80
#define SCAN_CHANNELS	(SCAN_CH_MAX - SCAN_CH_MIN + 1)
#define SCAN_ROUNDS	16
#define SCAN_SLICE_US	1000u
#define SCAN_BUSY_DBM	(-80)

static struct {
	volatile uint8_t state;		/* 0 never run, 1 running, 2 done */
	uint8_t ch;
	uint8_t round;
	int8_t peak[SCAN_CHANNELS];
	uint16_t busy[SCAN_CHANNELS];
	uint16_t n[SCAN_CHANNELS];
} g_scan;

static void rf_scan_slice(void)
{
	const int i = g_scan.ch - SCAN_CH_MIN;
	uint32_t t0, t1;

	rf_config(g_scan.ch);
	NRF_RADIO->SHORTS = RADIO_SHORTS_READY_START_Msk |
			    RADIO_SHORTS_END_START_Msk;
	NRF_RADIO->EVENTS_READY = 0;
	NRF_RADIO->TASKS_RXEN = 1;
	t0 = rf_micros();
	while (!NRF_RADIO->EVENTS_READY && rf_micros() - t0 < 400u) {
	}
	if (NRF_RADIO->EVENTS_READY) {
		t0 = rf_micros();
		while (rf_micros() - t0 < SCAN_SLICE_US) {
			int8_t dbm;

			NRF_RADIO->EVENTS_RSSIEND = 0;
			NRF_RADIO->TASKS_RSSISTART = 1;
			t1 = rf_micros();
			while (!NRF_RADIO->EVENTS_RSSIEND &&
			       rf_micros() - t1 < 50u) {
			}
			if (!NRF_RADIO->EVENTS_RSSIEND) {
				continue;
			}
			dbm = -(int8_t)(NRF_RADIO->RSSISAMPLE & 0x7F);
			if (!g_scan.n[i] || dbm > g_scan.peak[i]) {
				g_scan.peak[i] = dbm;
			}
			if (dbm > SCAN_BUSY_DBM) {
				g_scan.busy[i]++;
			}
			g_scan.n[i]++;
		}
		NRF_RADIO->TASKS_RSSISTOP = 1;
	}
	NRF_RADIO->SHORTS = 0;
	NRF_RADIO->EVENTS_END = 0;
	NRF_RADIO->EVENTS_ADDRESS = 0;
	NRF_RADIO->TASKS_DISABLE = 1;
	rf_wait_disabled();
	NRF_RADIO->EVENTS_DISABLED = 0;

	if (++g_scan.ch > SCAN_CH_MAX) {
		g_scan.ch = SCAN_CH_MIN;
		if (++g_scan.round >= SCAN_ROUNDS) {
			g_scan.state = 2;
		}
	}
}

/* $scan start begins one; $scan reports it. Inside a reply block. */
void rf_link_scan_command(const char *arg)
{
	while (*arg == ' ') {
		arg++;
	}
	if (!strcmp(arg, "start")) {
		if (!g_active || g_shared) {
			printk("error=the radio is busy with the console\n");
			return;
		}
		if (g_scan.state != 1) {
			g_scan.state = 0;
			memset(g_scan.peak, 0, sizeof(g_scan.peak));
			memset(g_scan.busy, 0, sizeof(g_scan.busy));
			memset(g_scan.n, 0, sizeof(g_scan.n));
			g_scan.ch = SCAN_CH_MIN;
			g_scan.round = 0;
			g_scan.state = 1;
		}
	} else if (*arg) {
		printk("error=usage: $scan [start]\n");
		return;
	}
	printk("scan=%u\nscan.pct=%u\nscan.channel=%u\n", g_scan.state,
	       g_scan.state == 2 ? 100u :
	       g_scan.state == 1 ? (unsigned)(g_scan.round * 100u / SCAN_ROUNDS) : 0u,
	       (unsigned)RF_SESS_CH);
	if (g_scan.state != 2) {
		return;
	}
	for (int i = 0; i < SCAN_CHANNELS; i++) {
		printk("ch=%d,%d,%u\n", i + SCAN_CH_MIN, g_scan.peak[i],
		       g_scan.n[i] ? (unsigned)(g_scan.busy[i] * 1000u /
						g_scan.n[i]) : 0u);
	}
}

/*
 * IN STEP WITH THE CONSOLE, TUNE_SYNC (latency.sync). The console reads the
 * input endpoint on its own clock, and a pass ends on this one. Left alone
 * the two drift past each other, so a report waits anywhere from no time to
 * a whole read interval to be collected, and that wait wanders over minutes.
 *
 * With this on, each pass is moved until its report is ready SYNC_LEAD_US
 * before the console reads: the wait is short and the same every time. The
 * measure is the one the latency readout already takes, from handing the
 * report to USB to the console collecting it. A quarter of the error is
 * taken out per pass, and never more than SYNC_STEP_US, so one late read
 * does not throw the timing.
 *
 * A report that waited nearly the whole interval was just too late for a
 * read; stretching the period by that much is the same as pulling it in by
 * the little it missed by, so no case is made of it.
 */
#define SYNC_LEAD_US	600
#define SYNC_STEP_US	300

int32_t rf_sync_step(uint32_t wait_us)
{
	int32_t e;

	if (wait_us > 20000u) {
		return 0;	/* the console is not reading: nothing to follow */
	}
	e = ((int32_t)wait_us - SYNC_LEAD_US) / 4;
	return CLAMP(e, -SYNC_STEP_US, SYNC_STEP_US);
}

static void rf_thread_fn(void *a, void *b, void *c)
{
	int64_t fast_next = 0;
	int64_t sync_next = 0;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (1) {
		/* Sharing the radio with BLE: the hook polls, this decodes. */
		if (g_shared) {
			rf_share_task();
			switch_pro_usb_task();
			switch_pro_mouse_task();
			continue;
		}

		if (!g_active) {
			/*
			 * The radio is elsewhere (BLE, or not started yet), but
			 * the USB Pro Controller still has to be serviced: the
			 * console begins its handshake the moment the cable
			 * goes in, long before any controller has associated.
			 *
			 * The idle sleep stays at 200 ms unless this boot is
			 * actually a Pro Controller, so dongle mode keeps
			 * exactly the timing it has always had.
			 */
			switch_pro_usb_task();
			switch_pro_mouse_task();
			k_sleep(puck_usb_is_pro() ? K_MSEC(10) : K_MSEC(200));
			continue;
		}

		rf_link_task();
		/* Only when the dongle interfaces exist. PRO mode has none, and
		 * hid_dev[] is NULL there, which once caused a NULL
		 * dereference on the very first RF poll. COMBO carries them, so it runs there.
		 */
		if (puck_usb_has_dongle()) {
			puck_hid_conn_task();
		}

		/*
		 * Serviced from here rather than a thread of its own.
		 *
		 * A 2 ms loop at priority 6, above this thread and the console
		 * at 7, wedged the CDC console a few seconds after RF came up,
		 * hard enough that the host could neither open the port ("the
		 * semaphore timeout period has expired") nor kill the reader.
		 * Priority 8 at 8 ms did not help either.
		 *
		 * STILL OPEN: with RF running, Pro streaming can wedge USB even
		 * from here. The untested difference is the interrupt OUT
		 * endpoint, which the dongle interfaces do not have.
		 *
		 * Inert in dongle mode: pro_dev is NULL unless this boot
		 * registered a Pro Controller.
		 */
		switch_pro_usb_task();
		switch_pro_mouse_task();

		if (g_scan.state == 1) {
			rf_scan_slice();
		}

		if (rf_link_pass_sends() && (g_tune.flags & TUNE_SYNC)) {
			const int64_t per =
				k_us_to_ticks_near64(RF_FAST_PERIOD_MS * 1000);
			const int64_t t = k_uptime_ticks();
			uint32_t wait;
			int32_t step = switch2_usb_sync_wait(&wait) ?
				       rf_sync_step(wait) : 0;

			sync_next += per + (step >= 0 ?
					    k_us_to_ticks_near64(step) :
					    -(int64_t)k_us_to_ticks_near64(-step));
			if (sync_next <= t || sync_next > t + 2 * per) {
				sync_next = t + per;
			}
			fast_next = 0;
			k_sleep(K_TIMEOUT_ABS_TICKS(sync_next));
		} else if (rf_link_fast()) {
			sync_next = 0;
			/*
			 * LOW LATENCY: a fixed deadline every RF_FAST_PERIOD_MS,
			 * so the pass's own radio time is inside the period
			 * rather than added to it. A pass that overran starts
			 * the next at once and re-anchors, never bursting to
			 * catch up.
			 */
			int64_t t = k_uptime_get();

			fast_next += RF_FAST_PERIOD_MS;
			if (fast_next <= t || fast_next > t + RF_FAST_PERIOD_MS) {
				fast_next = t + RF_FAST_PERIOD_MS;
			}
			k_sleep(K_TIMEOUT_ABS_MS(fast_next));
		} else {
			fast_next = 0;
			k_sleep(K_MSEC(10));
		}
	}
}

K_THREAD_DEFINE(rf_thread, RF_THREAD_STACK, rf_thread_fn, NULL, NULL, NULL,
		RF_THREAD_PRIO, 0, 0);

void rf_link_dump(void)
{
	printk("\n--- bond slots ---\n");
	for (int s = 0; s < PUCK_HID_SLOTS; s++) {
		const uint8_t *rec = puck_hid_bond(s);

		if (!rec) {
			printk("  slot %d: empty\n", s);
			continue;
		}
		printk("  slot %d: uuid ", s);
		for (int i = 0; i < 8; i++) {
			printk("%02x", rec[i]);
		}
		printk(" serial %.16s addr %02x%02x%02x%02x/%02x %s (F1 %u)\n",
		       (char *)rec + 8, g_sess_base[s][0], g_sess_base[s][1],
		       g_sess_base[s][2], g_sess_base[s][3], g_sess_prefix[s],
		       rf_link_slot_live(s) ? "LIVE" : "dark", (unsigned)g_f1[s]);
	}

	/* The radio time per poll, see poll_time_add(). */
	{
		const struct poll_time *p[2] = { &g_pt_reply, &g_pt_silent };
		static const char *const what[2] = { "answered", "silent" };

		for (int k = 0; k < 2; k++) {
			printk("  poll time, %s: n=%u min=%u avg=%u max=%u us\n",
			       what[k], (unsigned)p[k]->n, (unsigned)p[k]->min,
			       p[k]->n ? (unsigned)(p[k]->sum / p[k]->n) : 0u,
			       (unsigned)p[k]->max);
		}
	}
}

void rf_link_bond_changed(int slot)
{
	const uint8_t *rec;

	if (slot < 0 || slot >= PUCK_HID_SLOTS) {
		return;
	}

	rec = puck_hid_bond(slot);
	if (!rec) {
		/* Cleared: wipe the address so a stale one cannot be beaconed
		 * or polled if the slot is later reused.
		 */
		memset(g_sess_base[slot], 0, 4);
		g_sess_prefix[slot] = 0;
		g_link_ms[slot] = 0;
		return;
	}

	derive_session_addr(slot, rec + 4);
	printk("rf: slot %d session addr %02x%02x%02x%02x/%02x ch%u\n", slot,
	       g_sess_base[slot][0], g_sess_base[slot][1], g_sess_base[slot][2],
	       g_sess_base[slot][3], g_sess_prefix[slot], RF_SESS_CH);
}

bool rf_link_slot_conn(int slot)
{
	if (slot < 0 || slot >= PUCK_HID_SLOTS || !g_link_ms[slot]) {
		return false;
	}
	/*
	 * Tighter than rf_link_slot_live()'s 500 ms. This one decides what
	 * Steam is TOLD, and a controller that has been switched off should
	 * disappear from its list promptly rather than linger.
	 */
	return (k_uptime_get_32() - g_link_ms[slot]) < 300u;
}
