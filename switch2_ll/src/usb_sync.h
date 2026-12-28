/*
 * WHEN TO POLL THE CONTROLLER, so its input is as new as possible when the
 * console reads it. The console reads the Pro Controller 2's input endpoint
 * every 4 ms, and a report waiting there cannot be replaced: one armed too
 * early goes out old, and input that arrives behind it is skipped. So the
 * reads are timed from when each report is collected, and the RF pass starts
 * SYNC_LEAD_US before the next one.
 *
 * Plain arithmetic on a free-running 32-bit us clock, with no Zephyr in it.
 */
#ifndef USB_SYNC_H
#define USB_SYNC_H

#include <stdint.h>
#include <stdbool.h>

#define SYNC_PERIOD_US	4000	/* the endpoint's bInterval */
/* A silent poll given up at 700 us, its retry, and building the report */
#define SYNC_LEAD_US	1800
#define SYNC_MIN_GAP_US	500	/* never two passes closer than this */
#define SYNC_STALE_US	100000u	/* no reads for this long: not locked */
#define SYNC_NEAR_US	500	/* a read this close to forecast nudges it */

struct usb_sync {
	uint32_t anchor;	/* a console read, smoothed */
	bool ok;
};

/* The console collected a report at t. */
static inline void usb_sync_read(struct usb_sync *s, uint32_t t)
{
	uint32_t since = t - s->anchor;
	int32_t err;

	if (!s->ok || since > SYNC_STALE_US) {
		s->anchor = t;
		s->ok = true;
		return;
	}
	/* The distance to the nearest forecast read, either side */
	err = (int32_t)(since % SYNC_PERIOD_US);
	if (err > SYNC_PERIOD_US / 2) {
		err -= SYNC_PERIOD_US;
	}
	if (err > SYNC_NEAR_US || err < -SYNC_NEAR_US) {
		s->anchor = t;
	} else {
		s->anchor = t - (uint32_t)err + (uint32_t)(err / 8);
	}
}

/* How long from now until the next RF pass, or 0 when not locked. */
static inline uint32_t usb_sync_wait(const struct usb_sync *s, uint32_t now)
{
	int32_t ahead;

	if (!s->ok || (int32_t)(now - s->anchor) > (int32_t)SYNC_STALE_US) {
		return 0;
	}
	ahead = (int32_t)(s->anchor - SYNC_LEAD_US - now);
	while (ahead < SYNC_MIN_GAP_US) {
		ahead += SYNC_PERIOD_US;
	}
	return (uint32_t)ahead;
}

#endif /* USB_SYNC_H */
