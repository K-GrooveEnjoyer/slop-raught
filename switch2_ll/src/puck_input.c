/*
 * Decode the Steam Controller's input report.
 *
 * Field offsets are relative to rep[2], the buttons' low byte, matching the
 * Arduino build's s16off()/u16off() decoders so the two firmwares read the same
 * wire format the same way:
 *
 *   +0   buttons u32 LE
 *   +4   left trigger  u16
 *   +6   right trigger u16
 *   +8   left stick  X s16   +10  left stick  Y s16
 *   +12  right stick X s16   +14  right stick Y s16
 *   +16  left pad X s16      +18  left pad Y s16
 *   +22  right pad X s16     +24  right pad Y s16
 *   (IMU: accel @0x22, gyro @0x28 from the report start)
 *
 * Report id 0x45 is the legacy form and 0x42 the one shipped in the mid-2026
 * controller update; bytes [0..45] are byte-for-byte identical between them, so
 * both decode through this one path.
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <math.h>

#include "puck_input.h"
#include "switch2_store.h"
#include "puck_settings.h"
#include "puck_usb.h"
#include "rf_link.h"

static struct puck_input g_in[PUCK_HID_SLOTS];

static int s16off(const uint8_t *r, int off)
{
	int v = r[2 + off] | (r[2 + off + 1] << 8);

	return (v & 0x8000) ? v - 0x10000 : v;
}

static int u16off(const uint8_t *r, int off)
{
	return r[2 + off] | (r[2 + off + 1] << 8);
}

/*
 * The controller's trigger u16 tops out near HALF scale (~0x8000) on a full
 * pull, so a straight >>8 reads only ~0x80 and the host sees a half-pressed
 * trigger. Scale by two and saturate.
 */
static uint8_t trig_u8(int v16)
{
	int v = v16 >> 7;

	return (uint8_t)(v > 255 ? 255 : v);
}

/* The motion ends at rep[45], gyro Z. */
#define REP_MOTION_END 46

/* For the dump: the last report's id and length, and its motion timestamp. */
static uint8_t g_last_id[PUCK_HID_SLOTS], g_last_len[PUCK_HID_SLOTS];
static uint32_t g_imu_ts[PUCK_HID_SLOTS];

/* The last few distinct motion samples, newest at g_hist_n - 1. */
static struct puck_imu g_hist[PUCK_HID_SLOTS][PUCK_IMU_HIST];
static uint32_t g_hist_n[PUCK_HID_SLOTS];

/* Gyro meter for slot 0. The page's resets on each read, the session's
 * is saved for the log.
 */
struct meter {
	uint32_t since;		/* uptime the count started */
	uint32_t reports;	/* reports carrying motion */
	uint32_t samples;	/* distinct samples among them */
	uint32_t last_ms;	/* uptime of the last distinct sample */
	uint32_t gap_max;	/* longest wait between distinct samples, ms */
	uint32_t gaps20;	/* waits of 20 ms or more */
	uint32_t ts_first, ts_last;	/* the controller's own clock */
	uint16_t peak[3];	/* largest |gyro| per raw axis */
	uint32_t sat;		/* samples with an axis near full scale */
};

static struct meter g_meter, g_session;

/* A longer gap starts a new session */
#define METER_NEW_SESSION_MS 1000

static void meter_add(struct meter *m, uint32_t now, uint32_t ts,
		      const int16_t g[3])
{
	bool sat = false;

	if (m->samples == 0) {
		m->ts_first = ts;
		if (!m->since) {
			m->since = now ? now : 1;
		}
	} else {
		uint32_t gap = now - m->last_ms;

		if (gap > m->gap_max) {
			m->gap_max = gap;
		}
		if (gap >= 20) {
			m->gaps20++;
		}
	}
	m->ts_last = ts;
	m->last_ms = now;
	m->samples++;
	for (int k = 0; k < 3; k++) {
		uint16_t a = (uint16_t)(g[k] < 0 ? -(int32_t)g[k] : g[k]);

		if (a > m->peak[k]) {
			m->peak[k] = a;
		}
		if (a >= 32000) {
			sat = true;
		}
	}
	if (sat) {
		m->sat++;
	}
}

static void meter_sample(uint32_t ts, int16_t gx, int16_t gy, int16_t gz)
{
	uint32_t now = k_uptime_get_32();
	const int16_t g[3] = { gx, gy, gz };

	if (g_session.samples &&
	    now - g_session.last_ms > METER_NEW_SESSION_MS) {
		memset(&g_session, 0, sizeof(g_session));
	}
	meter_add(&g_meter, now, ts, g);
	meter_add(&g_session, now, ts, g);
}

/* The page is reading the sticks or the gyro meter: it asked this recently */
#define VIEW_MS 1000u
static uint32_t g_stick_view, g_imu_view;

static inline bool viewed(uint32_t at)
{
	return at && k_uptime_get_32() - at < VIEW_MS;
}

/* The page's live meter, or the log in play */
static bool meter_wanted(void)
{
	return puck_log_on(LOG_GYRO) || puck_usb_has_dongle() ||
	       viewed(g_imu_view);
}

static void meter_count_report(void)
{
	g_meter.reports++;
	if (g_session.samples) {
		g_session.reports++;
	}
}

static void meter_print(const struct meter *m, uint32_t ms)
{
	printk("ms=%u\n", ms);
	printk("reports=%u\nsamples=%u\ngap_max=%u\ngaps20=%u\n", m->reports,
	       m->samples, m->gap_max, m->gaps20);
	printk("ts_span=%u\n", m->samples > 1 ? m->ts_last - m->ts_first : 0);
	printk("peak_x=%u\npeak_y=%u\npeak_z=%u\nsat=%u\n", m->peak[0],
	       m->peak[1], m->peak[2], m->sat);
}

void puck_input_meter_dump(void)
{
	unsigned int key = irq_lock();
	struct meter m = g_meter;
	uint32_t now = k_uptime_get_32();

	g_imu_view = now | 1u;

	memset(&g_meter, 0, sizeof(g_meter));
	g_meter.since = now;
	irq_unlock(key);

	meter_print(&m, m.since ? now - m.since : 0);
}

/* The saved session */
struct meter_rec {
	uint8_t version;
	uint8_t type;
	uint8_t pad[2];
	uint32_t ms;
	struct meter m;
};

#define METER_REC_VERSION 1
#define METER_MIN_MS 10000	/* shorter sessions keep the last one */

void puck_input_meter_save(uint8_t type)
{
	unsigned int key = irq_lock();
	struct meter_rec r = { .version = METER_REC_VERSION, .type = type };

	r.m = g_session;
	irq_unlock(key);

	r.ms = r.m.samples ? r.m.last_ms - r.m.since : 0;
	/* With the log off it only holds what the page looked at */
	if (r.ms < METER_MIN_MS || !puck_log_on(LOG_GYRO)) {
		return;
	}
	(void)switch2_store_save_meter(&r, sizeof(r));
}

void puck_input_meter_log(void)
{
	static const char *const names[] = { "Switch 1 Pro", "Switch 1 Pro",
					     "Pro Controller 2", "Joy-Con pair" };
	struct meter_rec r;

	if (!switch2_store_load_meter(&r, sizeof(r)) ||
	    r.version != METER_REC_VERSION) {
		printk("gyro meter: nothing saved yet. Play for 10 s or more, then turn "
		       "the controller off\n");
		return;
	}
	printk("gyro meter, the last session as %s, %u s\n",
	       r.type < ARRAY_SIZE(names) ? names[r.type] : "?", r.ms / 1000);
	printk("  %u samples/s, %u reports/s, longest gap %u ms, %u gaps of 20 ms+\n",
	       (unsigned)((uint64_t)r.m.samples * 1000 / MAX(r.ms, 1u)),
	       (unsigned)((uint64_t)r.m.reports * 1000 / MAX(r.ms, 1u)),
	       r.m.gap_max, r.m.gaps20);
	printk("  clock/sample %u, peak gyro %u %u %u, %u near full scale\n",
	       r.m.samples > 1 ? (r.m.ts_last - r.m.ts_first) / (r.m.samples - 1) : 0,
	       r.m.peak[0], r.m.peak[1], r.m.peak[2], r.m.sat);
}

int puck_input_imu_recent(int slot, struct puck_imu *out, int n)
{
	uint32_t have;
	int got = 0;

	if (slot < 0 || slot >= PUCK_HID_SLOTS) {
		return 0;
	}
	have = g_hist_n[slot];
	while (got < n && (uint32_t)got < have && got < PUCK_IMU_HIST) {
		out[got] = g_hist[slot][(have - 1 - got) % PUCK_IMU_HIST];
		got++;
	}
	return got;
}

/* A raw capture of slot 0's samples, for $cap and $capdump */
#define CAP_N 512
static struct puck_imu g_cap[CAP_N];
static uint32_t g_cap_n;
static bool g_cap_on;

static void capture_sample(const struct puck_imu *h)
{
	if (g_cap_on) {
		g_cap[g_cap_n++] = *h;
		g_cap_on = g_cap_n < CAP_N;
	}
}

void puck_input_capture_start(void)
{
	g_cap_n = 0;
	g_cap_on = true;
}

void puck_input_capture_dump(void)
{
	printk("n=%u\n", g_cap_n);
	for (uint32_t i = 0; i < g_cap_n && !g_cap_on; i++) {
		const struct puck_imu *p = &g_cap[i];

		printk("s=%u %d %d %d %d %d %d\n", p->ts, p->gx, p->gy, p->gz,
		       p->ax, p->ay, p->az);
	}
}

int puck_input_imu_since(int slot, uint32_t *seq, struct puck_imu *out,
			 int max)
{
	unsigned int key;
	uint32_t have, from;
	int got = 0;

	if (slot < 0 || slot >= PUCK_HID_SLOTS || max <= 0) {
		return 0;
	}
	max = MIN(max, PUCK_IMU_HIST);
	key = irq_lock();
	have = g_hist_n[slot];
	from = have - *seq > (uint32_t)max ? have - (uint32_t)max : *seq;
	for (uint32_t i = from; i != have; i++) {
		out[got++] = g_hist[slot][i % PUCK_IMU_HIST];
	}
	irq_unlock(key);
	*seq = have;
	return got;
}

/*
 * THE SNAP-BACK FILTER, g_tune.snap_ms; see struct puck_tune. Each stick is a
 * vector, so a release from a diagonal is caught like one from a cardinal,
 * and the far side is wherever the dot product with the last pushed-out
 * position is negative. Runs on the raw stick, before the deadzone.
 *
 *   OUT     past this the stick counts as pushed out, and its position is
 *           remembered as the direction a release would bounce away from
 *   MID     inside this it counts as back in the middle
 *   RELEASE the most time from last being out to reaching the middle (or
 *           past it): a spring return takes about 10 to 20 ms, a thumb
 *           easing the stick back takes longer and does not overshoot
 *
 * NOT EATING REAL MOVES. Any one of these lets a far-side reading through:
 *
 *   full    all the way out. A bounce recorded in play reaches 73 to 79%.
 *   held    past snap_pct, and on that side for SNAP_MEANT_MS. The same
 *           bounces were back through the middle in 12 to 16 ms, whatever
 *           their size, so time tells them from a thumb where travel cannot.
 *   thumb   the touch sensor has felt a thumb for snap_thumb_ms since the
 *           release. Not at once: the sensor lags the thumb leaving, and on a
 *           real controller still read "on" through most bounces. A thumb
 *           that left and is back for SNAP_BACK_MS ends the hold there. Less
 *           than that is the sensor flickering as the thumb slides off.
 *   time    snap_ms, thumb or not
 *
 * There was a rule for readings that kept growing, too. At 4 ms a report a
 * bounce grows for several in a row on its way to its peak, so it let them out.
 */
#define SNAP_OUT	(32767 * 25 / 100)	/* light tilts bounce too */
#define SNAP_MID	(32767 * 15 / 100)
#define SNAP_RELEASE_MS	40
#define SNAP_BACK_MS	16
#define SNAP_MEANT_MS	20
#define SNAP_FULL	(32767 * 95 / 100)
#define SNAP_LOST_MS	200	/* a radio dropout this long is still one release */

struct snap_stick {
	int16_t px, py;		/* last position past OUT */
	uint32_t t_out;		/* when it was last there */
	uint32_t t_arm;		/* when the hold began, while armed */
	uint32_t t_off;		/* the thumb was last off, once lifted */
	bool lifted;		/* the thumb has been off since then */
	uint32_t t_side;	/* since when it has been on this side */
	uint8_t side;		/* 0 the middle, 1 the push's, 2 any other */
	bool was_out;		/* the reading before this one was pushed out */
	bool out_seen;
	bool armed;
};

static struct snap_stick g_snap[PUCK_HID_SLOTS][2];
static uint32_t g_snap_held, g_snap_thumb;

void puck_input_snap_stats(uint32_t *held, uint32_t *thumb)
{
	*held = g_snap_held;
	*thumb = g_snap_thumb;
}

static inline int64_t mag2(int32_t x, int32_t y)
{
	return (int64_t)x * x + (int64_t)y * y;
}

#define SNAP_SMALL ((int64_t)SNAP_MID * SNAP_MID / 4)

static void snap_filter(struct snap_stick *st, int16_t *x, int16_t *y,
			uint32_t now, bool touched)
{
	int64_t m = mag2(*x, *y);
	int64_t thr;
	bool quick;

	if (!g_tune.snap_ms) {
		st->armed = false;
		st->out_seen = false;
		return;
	}
	thr = (int64_t)32767 * g_tune.snap_pct / 100;
	thr *= thr;

	if (st->armed && now - st->t_arm >= g_tune.snap_ms) {
		st->armed = false;
	}
	if (st->armed && !touched) {
		st->lifted = true;
		st->t_off = now;
	}
	if (st->armed && touched &&
	    (st->lifted ? now - st->t_off >= SNAP_BACK_MS :
			  now - st->t_arm >= g_tune.snap_thumb_ms)) {
		st->armed = false;
		g_snap_thumb++;
	}

	if (st->armed) {
		int64_t dot = (int64_t)*x * st->px + (int64_t)*y * st->py;
		uint8_t side = 2;

		if (m <= SNAP_SMALL) {
			side = 0;
		} else if (dot > 0 && (float)dot * (float)dot >
			   0.5f * (float)m * (float)mag2(st->px, st->py)) {
			side = 1;	/* within 45 degrees of the push */
		}
		if (side != st->side) {
			st->side = side;
			st->t_side = now;
		}

		/* The swing back to the push's own side is held the same way */
		if (m >= (int64_t)SNAP_FULL * SNAP_FULL ||
		    (side && m >= thr && now - st->t_side >= SNAP_MEANT_MS)) {
			st->armed = false;	/* a real move */
		} else {
			if (side == 2) {
				g_snap_held++;
			}
			*x = 0;
			*y = 0;
			return;
		}
	}

	/* With no reading in between, a late one is the radio having dropped
	 * out, and what it shows first can be the bounce.
	 */
	quick = now - st->t_out <= (st->was_out ? SNAP_LOST_MS : SNAP_RELEASE_MS);
	st->was_out = false;
	if (m > (int64_t)SNAP_OUT * SNAP_OUT &&
	    !(st->out_seen && m < (int64_t)SNAP_FULL * SNAP_FULL && quick &&
	      (int64_t)*x * st->px + (int64_t)*y * st->py < 0)) {
		st->px = *x;
		st->py = *y;
		st->t_out = now;
		st->out_seen = true;
		st->was_out = true;
	} else if (st->out_seen) {
		/*
		 * Back in the middle, or already through it: at 4 ms a report a
		 * fast spring can go from out on one side to the bounce on the
		 * other between two readings, never seen in the middle at all.
		 */
		int64_t dot = (int64_t)*x * st->px + (int64_t)*y * st->py;

		if (m < (int64_t)SNAP_MID * SNAP_MID || dot < 0) {
			st->out_seen = false;
			if (quick &&
			    (dot >= 0 || m < (int64_t)SNAP_FULL * SNAP_FULL)) {
				st->armed = true;
				st->t_arm = now;
				st->side = dot < 0 && m > SNAP_SMALL ? 2 : 0;
				st->t_side = now;
				st->lifted = !touched;
				st->t_off = now;
				if (dot < 0 && m > SNAP_SMALL) {
					g_snap_held++;
				}
				*x = 0;
				*y = 0;
			}
		}
	}
}

/*
 * THE STICK VIEWER's feed, $sticks: every report's sticks before and after
 * the filters, with the touch sensors, so the config page can draw a release
 * and show what the console got from it. 4 ms a report, so 128 is half a
 * second, ample for a page polling every 50 ms.
 */
#define STICK_HIST 128

struct stick_sample {
	uint32_t ms;
	int16_t raw[4];		/* lx, ly, rx, ry as decoded */
	int16_t out[4];		/* after the snap-back filter and deadzone */
	uint8_t touch;		/* 1 left stick, 2 right stick */
};

static struct stick_sample g_stick[STICK_HIST];
static uint32_t g_stick_n, g_stick_read;

void puck_input_sticks_dump(void)
{
	uint32_t have = g_stick_n;
	uint32_t from = have - g_stick_read > STICK_HIST ? have - STICK_HIST :
			g_stick_read;
	uint32_t h, t;

	g_stick_view = k_uptime_get_32() | 1u;
	for (uint32_t i = from; i != have; i++) {
		const struct stick_sample *e = &g_stick[i % STICK_HIST];

		printk("s=%u,%d,%d,%d,%d,%d,%d,%d,%d,%u\n", e->ms,
		       e->raw[0], e->raw[1], e->raw[2], e->raw[3],
		       e->out[0], e->out[1], e->out[2], e->out[3], e->touch);
	}
	g_stick_read = have;
	puck_input_snap_stats(&h, &t);
	printk("held=%u\nthumb=%u\n", h, t);
}

/*
 * THE STICK DEADZONES, g_tune.dz_l and dz_r, in % of full travel. Radial: a
 * reading inside the circle is the middle, and outside it the distance past
 * the edge is stretched back over the whole range, so the stick still
 * reaches full travel and there is no jump at the edge. Radial rather than a
 * square per axis, so a diagonal near the middle is not pulled onto an axis.
 *
 * A stick let go springs past the middle and back, and a game can read the
 * overshoot as a press the other way. A deadzone wider than the overshoot
 * hides it.
 */
static uint32_t isqrt64(uint64_t v)
{
	uint64_t r = 0, bit = 1ull << 62;

	while (bit > v) {
		bit >>= 2;
	}
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

static void deadzone(int16_t *x, int16_t *y, uint8_t pct, uint8_t outer)
{
	const int32_t full = 32767;
	int32_t dz, top, m, out;

	if (!pct && !outer) {
		return;
	}
	/*
	 * The outer deadzone, g_tune.odz_l and odz_r: full output is reached
	 * `outer` % short of the stick's edge, for a stick that stops short
	 * of full travel or a game that wants the last few % held exactly.
	 */
	dz = full * pct / 100;
	top = full * (100 - MIN(outer, 50)) / 100;
	m = (int32_t)isqrt64((uint64_t)((int64_t)*x * *x + (int64_t)*y * *y));
	if (m <= dz) {
		*x = 0;
		*y = 0;
		return;
	}
	if (!m) {
		return;
	}
	out = (int32_t)((int64_t)(MIN(m, top) - dz) * full / (top - dz));
	*x = (int16_t)CLAMP((int64_t)*x * out / m, -32768, 32767);
	*y = (int16_t)CLAMP((int64_t)*y * out / m, -32768, 32767);
}

/*
 * THE RESPONSE CURVES, g_tune.curve_l and curve_r: with x the distance from
 * the middle, 0 to 1, and b the output at half travel,
 *
 *   y = x / (x + (1/b - 1)(1 - x))
 *
 * Under half, small pushes give less; over it, more. The direction is kept,
 * and so are the middle and full travel. Steam Input's presets, measured
 * against the raw stick, follow this to within the measurement's 1 to 2%.
 *
 * Runs after the deadzone, so the curve starts at the deadzone's edge.
 */
static void stick_curve(int16_t *x, int16_t *y, uint8_t half)
{
	const int32_t full = 32767;
	int32_t m, up, out;

	if (!half || half >= 100 || half == PUCK_CURVE_LINEAR) {
		return;
	}
	m = (int32_t)isqrt64((uint64_t)((int64_t)*x * *x + (int64_t)*y * *y));
	/* A corner past full travel is left as it is */
	if (!m || m >= full) {
		return;
	}
	up = m * half;
	out = (int32_t)((int64_t)up * full / (up + (full - m) * (100 - half)));
	*x = (int16_t)CLAMP((int64_t)*x * out / m, -full, full);
	*y = (int16_t)CLAMP((int64_t)*y * out / m, -full, full);
}

/*
 * THE IN-GAME RECORDER. The stick viewer works only in dongle mode, where the
 * controller is polled less often, and finds releases by the filter's own
 * rules, so it cannot show what the filter misses in play. This watches what
 * the console was sent instead: a stick pushed one way whose OUTPUT then turns
 * more than 60 degrees away for a moment and returns to the middle. It knows
 * nothing of the filter's state or of the touch sensor.
 *
 * The last few are kept with the samples around them, along the push and
 * across it, and so are the last releases whatever became of them, for when
 * the console was sent nothing wrong. Saved when the controller turns off or
 * changes type, but never from dongle mode or a boot too short to be play.
 */
#define REV_VERSION	3
#define REV_EVENTS	5
#define REV_RELEASES	3
#define REV_SAMPLES	28
#define REV_PUSH	0.25f	/* output past this is a push */
#define REV_SEEN	0.05f	/* this much elsewhere is wrong */
#define REV_MIDDLE	0.15f	/* the raw stick inside this was let go */
#define REV_AFTER_MS	200u	/* from the push */
#define REV_LAST_MS	100u	/* longer is a real move */
#define REV_MIN_MS	20000u

struct rev_event {
	uint8_t stick, peak;		/* 0 left; % */
	int8_t dx, dy;			/* the push, % right and up */
	uint16_t ms;			/* how long it went the other way */
	uint8_t dt[REV_SAMPLES];	/* ms since the sample before */
	int8_t raw[2][REV_SAMPLES];	/* % along the push, and across it */
	int8_t out[2][REV_SAMPLES];
	uint8_t touch[REV_SAMPLES];
};

static struct rev_rec {
	uint8_t version, low_latency;
	uint8_t snap_ms, snap_pct, snap_thumb_ms, dz_l, dz_r, pad;
	uint32_t s;			/* session length */
	uint32_t releases, count;	/* sticks let go; wrong ways sent */
	struct rev_event ev[REV_EVENTS];
	struct rev_event rel[REV_RELEASES];
} g_rev;

static struct {
	float px, py, peak;		/* the push sent, a unit vector */
	float rx, ry;			/* the push made, before the filters */
	uint32_t t_push, t_rev, t_rel;
	bool pushed, active, raw_out, releasing;
} g_rev_st[2];

static void rev_store(struct rev_event *e, int k, float px, float py,
		      float peak, uint32_t ms)
{
	uint32_t first = g_stick_n > REV_SAMPLES ? g_stick_n - REV_SAMPLES : 0;

	memset(e, 0, sizeof(*e));
	e->stick = (uint8_t)k;
	e->peak = (uint8_t)MIN(peak * 100.0f, 255.0f);
	e->ms = (uint16_t)ms;
	e->dx = (int8_t)(px * 100.0f);
	e->dy = (int8_t)(py * 100.0f);
	for (uint32_t i = first; i != g_stick_n; i++) {
		const struct stick_sample *p = &g_stick[i % STICK_HIST];
		uint32_t j = i - first;
		uint32_t dt = i == first ? 0 :
			      p->ms - g_stick[(i - 1) % STICK_HIST].ms;
		const int16_t *v[2] = { &p->raw[2 * k], &p->out[2 * k] };

		e->dt[j] = (uint8_t)MIN(dt, 255u);
		e->touch[j] = (p->touch >> k) & 1;
		for (int w = 0; w < 2; w++) {
			float x = (float)v[w][0] / 327.67f;
			float y = (float)v[w][1] / 327.67f;
			int8_t (*d)[REV_SAMPLES] = w ? e->out : e->raw;

			d[0][j] = (int8_t)CLAMP(x * px + y * py, -127.0f, 127.0f);
			d[1][j] = (int8_t)CLAMP(y * px - x * py, -127.0f, 127.0f);
		}
	}
}

/* After each sample is in the history. */
static void rev_watch(int k, const struct stick_sample *p, uint32_t now)
{
	float x = (float)p->out[2 * k] / 32767.0f;
	float y = (float)p->out[2 * k + 1] / 32767.0f;
	float rx = (float)p->raw[2 * k] / 32767.0f;
	float ry = (float)p->raw[2 * k + 1] / 32767.0f;
	float m = sqrtf(x * x + y * y), rm = sqrtf(rx * rx + ry * ry);
	bool away = m > REV_SEEN &&
		    x * g_rev_st[k].px + y * g_rev_st[k].py < 0.5f * m;

	/* Releases, by the raw stick */
	if (g_rev_st[k].releasing) {
		if (now - g_rev_st[k].t_rel >= 72u) {
			rev_store(&g_rev.rel[g_rev.releases++ % REV_RELEASES], k,
				  g_rev_st[k].rx, g_rev_st[k].ry, 0.0f, 0);
			g_rev_st[k].releasing = false;
		}
	} else if (g_rev_st[k].raw_out &&
		   (rm < REV_MIDDLE ||
		    rx * g_rev_st[k].rx + ry * g_rev_st[k].ry < 0.0f)) {
		g_rev_st[k].raw_out = false;
		g_rev_st[k].releasing = true;
		g_rev_st[k].t_rel = now;
	} else if (rm > 0.6f) {
		g_rev_st[k].rx = rx / rm;
		g_rev_st[k].ry = ry / rm;
		g_rev_st[k].raw_out = true;
	}

	/* Wrong ways, by what was sent */
	if (g_rev_st[k].active) {
		g_rev_st[k].peak = MAX(g_rev_st[k].peak, m);
		if (now - g_rev_st[k].t_rev > REV_LAST_MS) {
			g_rev_st[k].active = false;	/* a real move */
			g_rev_st[k].pushed = false;
		} else if (!away) {
			if (m <= REV_SEEN) {
				rev_store(&g_rev.ev[g_rev.count++ % REV_EVENTS],
					  k, g_rev_st[k].px, g_rev_st[k].py,
					  g_rev_st[k].peak,
					  now - g_rev_st[k].t_rev);
			}
			g_rev_st[k].active = false;
			g_rev_st[k].pushed = false;
		}
		return;
	}
	if (g_rev_st[k].pushed && away &&
	    now - g_rev_st[k].t_push <= REV_AFTER_MS) {
		g_rev_st[k].active = true;
		g_rev_st[k].t_rev = now;
		g_rev_st[k].peak = m;
	} else if (m > REV_PUSH) {
		g_rev_st[k].px = x / m;
		g_rev_st[k].py = y / m;
		g_rev_st[k].t_push = now;
		g_rev_st[k].pushed = true;
	}
}

static void rev_stamp(void);

void puck_input_rev_save(void)
{
	/* A boot of a few seconds, or dongle mode, would replace the session */
	if (puck_usb_has_dongle() || k_uptime_get_32() < REV_MIN_MS ||
	    !g_rev.releases) {
		return;
	}
	rev_stamp();
	(void)switch2_store_save_rev(&g_rev, sizeof(g_rev));
}

static void rev_stamp(void)
{
	g_rev.version = REV_VERSION;
	g_rev.low_latency = rf_link_fast() ? 1 : 0;
	g_rev.snap_ms = g_tune.snap_ms;
	g_rev.snap_pct = g_tune.snap_pct;
	g_rev.snap_thumb_ms = g_tune.snap_thumb_ms;
	g_rev.dz_l = g_tune.dz_l;
	g_rev.dz_r = g_tune.dz_r;
	g_rev.s = k_uptime_get_32() / 1000u;
}

void puck_input_rev_clear(void)
{
	unsigned int key = irq_lock();

	memset(&g_rev, 0, sizeof(g_rev));
	irq_unlock(key);
}

static void rev_print(const struct rev_event *from, char kind)
{
	unsigned int key = irq_lock();
	struct rev_event copy = *from;	/* the next one may land on it */
	const struct rev_event *e = &copy;

	irq_unlock(key);
	printk("note=%c %c %u %u %d %d", kind, e->stick ? 'R' : 'L', e->peak,
	       e->ms, e->dx, e->dy);
	for (int j = 0; j < REV_SAMPLES; j++) {
		printk(" %u:%d:%d:%d:%d:%u", e->dt[j], e->raw[0][j], e->raw[1][j],
		       e->out[0][j], e->out[1][j], e->touch[j]);
	}
	printk("\n");
}

/* $rev: a note= line each, oldest first. In dongle mode the saved session,
 * read into g_rev itself, which is free there; in play, this one.
 */
void puck_input_rev_dump(void)
{
	if (!puck_usb_has_dongle()) {
		rev_stamp();
		printk("live=1\n");
	} else if (!switch2_store_load_rev(&g_rev, sizeof(g_rev)) ||
	    g_rev.version != REV_VERSION) {
		return;
	}
	printk("s=%u\nreleases=%u\ncount=%u\n", g_rev.s, g_rev.releases,
	       g_rev.count);
	printk("set=window %u, real move %u, thumb hold %u, deadzone %u/%u, low latency %s\n",
	       g_rev.snap_ms, g_rev.snap_pct, g_rev.snap_thumb_ms, g_rev.dz_l,
	       g_rev.dz_r, g_rev.low_latency ? "on" : "off");
	for (uint32_t i = g_rev.count - MIN(g_rev.count, REV_EVENTS);
	     i != g_rev.count; i++) {
		rev_print(&g_rev.ev[i % REV_EVENTS], 'W');
	}
	for (uint32_t i = g_rev.releases - MIN(g_rev.releases, REV_RELEASES);
	     i != g_rev.releases; i++) {
		rev_print(&g_rev.rel[i % REV_RELEASES], 'N');
	}
}

/* The stick history is for the viewer and the recorder. With neither running
 * nothing reads it, so nothing is kept.
 */
static inline bool sticks_wanted(void)
{
	return g_tune.record || puck_usb_has_dongle() || viewed(g_stick_view);
}

bool puck_input_update(int slot, const uint8_t *rep, int len)
{
	struct puck_input *in;

	if (slot < 0 || slot >= PUCK_HID_SLOTS) {
		return false;
	}
	in = &g_in[slot];

	in->buttons = (uint32_t)rep[2] | ((uint32_t)rep[3] << 8) |
		      ((uint32_t)rep[4] << 16) | ((uint32_t)rep[5] << 24);

	in->lt = trig_u8(u16off(rep, 4));
	in->rt = trig_u8(u16off(rep, 6));

	in->lx = (int16_t)s16off(rep, 8);
	in->ly = (int16_t)s16off(rep, 10);
	in->rx = (int16_t)s16off(rep, 12);
	in->ry = (int16_t)s16off(rep, 14);
	{
		uint32_t now = k_uptime_get_32();
		struct stick_sample *e = slot || !sticks_wanted() ? NULL :
					 &g_stick[g_stick_n % STICK_HIST];

		if (e) {
			e->ms = now;
			e->raw[0] = in->lx; e->raw[1] = in->ly;
			e->raw[2] = in->rx; e->raw[3] = in->ry;
			e->touch = ((in->buttons & TB_LSTICKT) ? 1 : 0) |
				   ((in->buttons & TB_RSTICKT) ? 2 : 0);
		}
		snap_filter(&g_snap[slot][0], &in->lx, &in->ly, now,
			    in->buttons & TB_LSTICKT);
		snap_filter(&g_snap[slot][1], &in->rx, &in->ry, now,
			    in->buttons & TB_RSTICKT);
		deadzone(&in->lx, &in->ly, g_tune.dz_l, g_tune.odz_l);
		deadzone(&in->rx, &in->ry, g_tune.dz_r,
			 g_tune.odz_r);
		stick_curve(&in->lx, &in->ly, g_tune.curve_l);
		stick_curve(&in->rx, &in->ry, g_tune.curve_r);
		if (e) {
			e->out[0] = in->lx; e->out[1] = in->ly;
			e->out[2] = in->rx; e->out[3] = in->ry;
			g_stick_n++;
			if (g_tune.record && !puck_usb_has_dongle()) {
				rev_watch(0, e, now);
				rev_watch(1, e, now);
			}
		}
		/*
		 * Inverted axes and swapped sticks, g_tune.axes. Last, and
		 * after the viewer's copy: the filters, the viewer and the
		 * recorder all stay with the stick that was moved.
		 */
		if (g_tune.axes) {
			const uint8_t a = g_tune.axes;

			if (a & AXES_INV_LX) {
				in->lx = (int16_t)-MAX(in->lx, -32767);
			}
			if (a & AXES_INV_LY) {
				in->ly = (int16_t)-MAX(in->ly, -32767);
			}
			if (a & AXES_INV_RX) {
				in->rx = (int16_t)-MAX(in->rx, -32767);
			}
			if (a & AXES_INV_RY) {
				in->ry = (int16_t)-MAX(in->ry, -32767);
			}
			if (a & AXES_SWAP) {
				int16_t tx = in->lx, ty = in->ly;

				in->lx = in->rx;
				in->ly = in->ry;
				in->rx = tx;
				in->ry = ty;
			}
		}
	}

	/* Both trackpads, absolute, where SDL's Triton structs put them. Only
	 * meaningful while TB_LPADT or TB_RPADT says a finger is down. The
	 * coordinates hold their last value on release,
	 * so anything reading them must gate on the touch bit or it will see a
	 * jump the next time a finger lands somewhere else.
	 */
	in->lpx = (int16_t)s16off(rep, 16);
	in->lpy = (int16_t)s16off(rep, 18);
	in->rpx = (int16_t)s16off(rep, 22);
	in->rpy = (int16_t)s16off(rep, 24);

	/* IMU: accel at 32/34/36, gyro at 38/40/42 (PROTOCOL.md section 8, via
	 * the Arduino build imuFrom45). Raw sensor frame, whoever consumes it
	 * does the axis permutation, because each output mode wants a different
	 * one.
	 *
	 * Only from a report that carries it. A short one, or one whose tail
	 * was lost, leaves whatever an earlier reply put in the buffer there,
	 * and that read as motion frozen at one reading.
	 */
	in->valid = true;
	g_last_id[slot] = rep[0];
	g_last_len[slot] = (uint8_t)len;
	if (len < REP_MOTION_END) {
		return false;
	}
	{
		uint32_t ts = (uint32_t)u16off(rep, 28) |
			      ((uint32_t)u16off(rep, 30) << 16);

		/* A new sample, not the same one polled twice: keep it. */
		if (ts != g_imu_ts[slot]) {
			struct puck_imu *h =
				&g_hist[slot][g_hist_n[slot] % PUCK_IMU_HIST];

			h->ax = (int16_t)s16off(rep, 32);
			h->ay = (int16_t)s16off(rep, 34);
			h->az = (int16_t)s16off(rep, 36);
			h->gx = (int16_t)s16off(rep, 38);
			h->gy = (int16_t)s16off(rep, 40);
			h->gz = (int16_t)s16off(rep, 42);
			h->ts = ts;
			g_hist_n[slot]++;
			if (slot == 0) {
				if (meter_wanted()) {
					meter_sample(ts, h->gx, h->gy, h->gz);
				}
				capture_sample(h);
			}
		}
		if (slot == 0) {
			if (meter_wanted()) {
				meter_count_report();
			}
		}
		g_imu_ts[slot] = ts;
	}
	in->ax = (int16_t)s16off(rep, 32);
	in->ay = (int16_t)s16off(rep, 34);
	in->az = (int16_t)s16off(rep, 36);
	in->gx = (int16_t)s16off(rep, 38);
	in->gy = (int16_t)s16off(rep, 40);
	in->gz = (int16_t)s16off(rep, 42);
	return true;
}

bool puck_input_get(int slot, struct puck_input *out)
{
	if (slot < 0 || slot >= PUCK_HID_SLOTS || !g_in[slot].valid) {
		return false;
	}
	*out = g_in[slot];
	return true;
}

void puck_input_dump(int slot)
{
	struct puck_input in;

	if (!puck_input_get(slot, &in)) {
		printk("input: slot %d has no report yet\n", slot);
		return;
	}

	printk("input slot%d: btn=%08x L(%6d,%6d) R(%6d,%6d) LT=%3u RT=%3u\n",
	       slot, (unsigned)in.buttons, in.lx, in.ly, in.rx, in.ry, in.lt,
	       in.rt);
	printk("  accel(%6d,%6d,%6d) gyro(%6d,%6d,%6d) imu_ts=%u "
	       "report 0x%02X, %u bytes\n",
	       in.ax, in.ay, in.az, in.gx, in.gy, in.gz,
	       (unsigned)g_imu_ts[slot], g_last_id[slot], g_last_len[slot]);
}
