/*
 * Input spy. See puck_spy.h for the wire format and why it is a UART.
 *
 * NOT YET RUN ON HARDWARE. It builds; the frame layout is checked against the
 * PC side by tools/input-spy/selftest.py; nothing here has been on a board.
 *
 * A thread of its own at the lowest priority in the firmware, below the RF
 * thread and the console at 7. It only reads the decoded input the output
 * modes already share and never touches USB or the radio, so the worst it can
 * do to either is lose its turn. Transmission is uart_tx(), which hands the
 * frame to the UARTE's DMA and returns: no byte is waited for.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <string.h>

#include "puck_input.h"
#include "puck_settings.h"
#include "puck_spy.h"
#include "puck_usb.h"
#include "rf_link.h"
#include "switch_pro.h"

#define SPY_UART_NODE DT_NODELABEL(uart0)

#if DT_NODE_HAS_STATUS(SPY_UART_NODE, okay) && defined(CONFIG_UART_ASYNC_API)

static const struct device *const g_uart = DEVICE_DT_GET(SPY_UART_NODE);

static bool g_up;
static volatile bool g_busy;	/* a frame is with the DMA */
static uint32_t g_sent, g_skipped;
static int g_tx_err;

/* Owned by the driver from uart_tx() until UART_TX_DONE or UART_TX_ABORTED. */
static uint8_t g_tx[PUCK_SPY_FRAME_LEN];

static uint16_t crc16(const uint8_t *p, int n)
{
	uint16_t c = 0xFFFF;

	while (n--) {
		c ^= (uint16_t)(*p++ << 8);
		for (int i = 0; i < 8; i++) {
			c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021)
					 : (uint16_t)(c << 1);
		}
	}
	return c;
}

static void uart_cb(const struct device *dev, struct uart_event *evt, void *ud)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ud);

	if (evt->type == UART_TX_DONE || evt->type == UART_TX_ABORTED) {
		g_busy = false;
	}
}

static void put16(uint8_t *p, int16_t v)
{
	p[0] = (uint8_t)((uint16_t)v & 0xFF);
	p[1] = (uint8_t)((uint16_t)v >> 8);
}

/*
 * Bytes 2..19 of a frame: the state, without the header, sequence or CRC, so
 * two of them compare equal exactly when nothing the PC shows has changed.
 */
#define SPY_STATE_LEN 18

static void build_state(uint8_t *s)
{
	struct puck_input in;
	uint32_t jc;
	bool gl = false, gr = false;
	int16_t lx, ly, rx, ry;

	memset(s, 0, SPY_STATE_LEN);
	if (!rf_link_slot_live(0) || !puck_input_get(0, &in)) {
		return;			/* flags 0: no controller */
	}

	/* The same mapping the console is sent, chords and remaps included. A
	 * Pro Controller 2 carries L4/R4 as its own GL/GR; every other type
	 * presses their configured targets.
	 */
	if (puck_usb_is_pro2()) {
		jc = switch_pro_buttons_grips(&in, &gl, &gr);
	} else {
		jc = switch_pro_buttons(&in);
	}

	lx = in.lx;
	ly = in.ly;
	rx = in.rx;
	ry = in.ry;
	/* A touched pad stands in for its stick, as in ns2_live_input(). */
	if (puck_usb_is_pro2()) {
		if ((g_cfg.pad_sticks & PAD_STICK_LEFT) && (in.buttons & TB_LPADT)) {
			lx = in.lpx;
			ly = in.lpy;
		}
		if ((g_cfg.pad_sticks & PAD_STICK_RIGHT) && (in.buttons & TB_RPADT)) {
			rx = in.rpx;
			ry = in.rpy;
		}
	}

	s[0] = PUCK_SPY_F_LIVE | (gl ? PUCK_SPY_F_GL : 0) |
	       (gr ? PUCK_SPY_F_GR : 0);
	s[1] = (uint8_t)(jc & 0xFF);
	s[2] = (uint8_t)((jc >> 8) & 0xFF);
	s[3] = (uint8_t)((jc >> 16) & 0xFF);
	s[4] = (uint8_t)(in.buttons & 0xFF);
	s[5] = (uint8_t)((in.buttons >> 8) & 0xFF);
	s[6] = (uint8_t)((in.buttons >> 16) & 0xFF);
	s[7] = (uint8_t)((in.buttons >> 24) & 0xFF);
	put16(&s[8], lx);
	put16(&s[10], ly);
	put16(&s[12], rx);
	put16(&s[14], ry);
	s[16] = in.lt;
	s[17] = in.rt;
}

static void spy_thread(void *a, void *b, void *c)
{
	uint8_t state[SPY_STATE_LEN], last[SPY_STATE_LEN];
	int64_t last_tx = 0;
	uint8_t seq = 0;
	uint16_t crc;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	if (!device_is_ready(g_uart)) {
		printk("spy: uart0 not ready, input spy off\n");
		return;
	}
	if (uart_callback_set(g_uart, uart_cb, NULL)) {
		printk("spy: uart0 has no async API, input spy off\n");
		return;
	}
	g_up = true;
	memset(last, 0xFF, sizeof last);	/* never equal: send the first */

	while (1) {
		k_msleep(PUCK_SPY_PERIOD_MS);

		if (g_cfg.pad_sticks & CFG_SPY_OFF) {
			/* Switched off on the config page: build nothing, send
			 * nothing, and look again only now and then.
			 */
			memset(last, 0xFF, sizeof last);	/* resend at once if turned back on */
			k_msleep(200);
			continue;
		}

		build_state(state);
		if (!memcmp(state, last, sizeof state) &&
		    k_uptime_get() - last_tx < PUCK_SPY_KEEPALIVE_MS) {
			continue;
		}
		if (g_busy) {
			/* The last frame is still going out. Try again next
			 * pass: `last` is not updated, so nothing is lost.
			 */
			g_skipped++;
			continue;
		}

		g_tx[0] = 0xA5;
		g_tx[1] = 0x5A;
		memcpy(&g_tx[2], state, SPY_STATE_LEN);
		g_tx[20] = seq++;
		crc = crc16(&g_tx[2], 19);
		g_tx[21] = (uint8_t)(crc & 0xFF);
		g_tx[22] = (uint8_t)(crc >> 8);

		g_busy = true;
		g_tx_err = uart_tx(g_uart, g_tx, sizeof g_tx, SYS_FOREVER_US);
		if (g_tx_err) {
			g_busy = false;
			continue;
		}
		memcpy(last, state, sizeof last);
		last_tx = k_uptime_get();
		g_sent++;
	}
}

K_THREAD_DEFINE(spy_tid, 1024, spy_thread, NULL, NULL, NULL, 9, 0, 0);

void puck_spy_dump(void)
{
	printk("spy: %s%s, %u frames sent, %u passes waited on the UART, "
	       "last uart_tx -> %d\n", g_up ? "up" : "OFF",
	       (g_cfg.pad_sticks & CFG_SPY_OFF) ? " but switched off in settings" : "", (unsigned)g_sent,
	       (unsigned)g_skipped, g_tx_err);
}

#else

void puck_spy_dump(void)
{
	printk("spy: not built in (uart0 disabled or no async UART API)\n");
}

#endif
