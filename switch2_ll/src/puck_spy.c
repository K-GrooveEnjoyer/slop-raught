/*
 * Input spy. See puck_spy.h for the wire format and why it is a UART.
 *
 * The frame layout is checked against the PC side by
 * tools/input-spy/selftest.py.
 *
 * A thread of its own at the lowest priority in the firmware, below the RF
 * thread and the console at 7. It only reads the decoded input the output
 * modes already share and never touches USB or the radio, so the worst it can
 * do to either is lose its turn. Transmission is uart_tx(), which hands the
 * frame to the UARTE's DMA and returns: no byte is waited for.
 *
 * Commands from the wire run on a second thread, one priority lower still.
 * What they print is taken from printk by thread, so a reply goes out of the
 * wire and nothing another thread prints gets into it.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/printk-hooks.h>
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
static uint32_t g_sent, g_skipped;
static int g_tx_err;

/* Taken by whoever fills g_tx, given back by UART_TX_DONE or UART_TX_ABORTED.
 * A waiting frame goes before a waiting packet, by thread priority.
 */
static K_SEM_DEFINE(g_tx_free, 1, 1);
static uint8_t g_tx[PUCK_WIRE_MAX + 6];

#define WIRE_LINE_MAX 1300	/* the longest command, see console_thread() */

K_MSGQ_DEFINE(g_wire_q, 1, WIRE_LINE_MAX, 1);
static uint8_t g_rx[2][64];
static uint8_t g_rx_next;
static volatile bool g_rx_down = true;	/* the wire thread turns it back on */
static uint32_t g_cmds, g_bad_lines, g_rx_errs;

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
	ARG_UNUSED(ud);

	switch (evt->type) {
	case UART_TX_DONE:
	case UART_TX_ABORTED:
		k_sem_give(&g_tx_free);
		break;
	case UART_RX_RDY:
		for (size_t i = 0; i < evt->data.rx.len; i++) {
			(void)k_msgq_put(&g_wire_q, evt->data.rx.buf +
					 evt->data.rx.offset + i, K_NO_WAIT);
		}
		break;
	case UART_RX_BUF_REQUEST:
		(void)uart_rx_buf_rsp(dev, g_rx[g_rx_next], sizeof g_rx[0]);
		g_rx_next ^= 1;
		break;
	case UART_RX_STOPPED:
		g_rx_errs++;
		break;
	case UART_RX_DISABLED:
		/* Not turned back on from here: an adapter with no power can
		 * hold the line low, an error every few microseconds.
		 */
		g_rx_down = true;
		break;
	default:
		break;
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
		if (k_sem_take(&g_tx_free, K_MSEC(2))) {
			/* Something is still going out. Try again next pass:
			 * `last` is not updated, so nothing is lost.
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

		g_tx_err = uart_tx(g_uart, g_tx, PUCK_SPY_FRAME_LEN, SYS_FOREVER_US);
		if (g_tx_err) {
			k_sem_give(&g_tx_free);
			continue;
		}
		memcpy(last, state, sizeof last);
		last_tx = k_uptime_get();
		g_sent++;
	}
}

K_THREAD_DEFINE(spy_tid, 1024, spy_thread, NULL, NULL, NULL, 9, 0, 0);

/* --- commands from the wire ---------------------------------------------- */

static k_tid_t g_wire_tid;
static printk_hook_fn_t g_console_out;
static uint8_t g_text[PUCK_WIRE_MAX];
static uint8_t g_text_n, g_text_seq;

/* `line`, without its $ and newline: cut at the * and true if the CRC holds. */
static bool wire_check(char *line)
{
	char *star = strrchr(line, '*');
	uint16_t want = 0;

	if (!star || strlen(star + 1) != 4) {
		return false;
	}
	for (const char *p = star + 1; *p; p++) {
		int d = *p >= '0' && *p <= '9' ? *p - '0' :
			*p >= 'a' && *p <= 'f' ? *p - 'a' + 10 :
			*p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;

		if (d < 0) {
			return false;
		}
		want = (uint16_t)(want << 4 | d);
	}
	*star = '\0';
	return crc16((const uint8_t *)line, (int)(star - line)) == want;
}

/* One packet around `n` bytes of text. Returns its length. */
static int wire_packet(uint8_t *p, const uint8_t *text, uint8_t n, uint8_t seq)
{
	uint16_t crc;

	p[0] = 0xA5;
	p[1] = 0x5C;
	p[2] = n;
	p[3] = seq;
	memcpy(&p[4], text, n);
	crc = crc16(&p[2], n + 2);
	p[4 + n] = (uint8_t)(crc & 0xFF);
	p[5 + n] = (uint8_t)(crc >> 8);
	return n + 6;
}

static void wire_flush(void)
{
	/* Waits its turn, so a long reply needs no buffer of its own */
	if (!g_text_n) {
		return;
	}
	if (!k_sem_take(&g_tx_free, K_MSEC(100)) &&
	    uart_tx(g_uart, g_tx, wire_packet(g_tx, g_text, g_text_n, g_text_seq++),
		    SYS_FOREVER_US)) {
		k_sem_give(&g_tx_free);
	}
	g_text_n = 0;
}

static int wire_out(int c)
{
	if (k_is_in_isr() || k_current_get() != g_wire_tid) {
		return g_console_out(c);
	}
	g_text[g_text_n++] = (uint8_t)c;
	/* By line, so a command that reboots has sent its reply first */
	if (c == '\n' || g_text_n == sizeof g_text) {
		wire_flush();
	}
	return c;
}

bool puck_spy_is_wire(void)
{
	return g_wire_tid && !k_is_in_isr() && k_current_get() == g_wire_tid;
}

static void wire_thread(void *a, void *b, void *c)
{
	static char line[WIRE_LINE_MAX];
	size_t used = 0;
	bool in_cmd = false;
	uint8_t ch;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (!g_up) {
		k_msleep(100);
	}
	g_console_out = __printk_get_hook();
	g_wire_tid = k_current_get();
	__printk_hook_install(wire_out);

	while (1) {
		if (g_rx_down) {
			g_rx_down = false;
			g_rx_next = 1;
			if (uart_rx_enable(g_uart, g_rx[0], sizeof g_rx[0], 2000)) {
				g_rx_down = true;
			}
		}
		if (k_msgq_get(&g_wire_q, &ch, K_MSEC(100))) {
			continue;
		}
		if (ch == '$') {
			in_cmd = true;
			used = 0;
		} else if (!in_cmd) {
			continue;
		} else if (ch == '\n' || ch == '\r') {
			in_cmd = false;
			line[used] = '\0';
			if (!wire_check(line)) {
				g_bad_lines++;
				continue;
			}
			g_cmds++;
			puck_settings_command(line);
			wire_flush();
		} else if (used < sizeof line - 1 && ch >= ' ' && ch < 127) {
			line[used++] = (char)ch;
		} else {
			in_cmd = false;		/* too long, or noise */
			g_bad_lines++;
		}
	}
}

K_THREAD_DEFINE(wire_tid, 2048, wire_thread, NULL, NULL, NULL, 10, 0, 0);

void puck_spy_dump(void)
{
	printk("spy: %s%s, %u frames sent, %u passes waited on the UART, "
	       "last uart_tx -> %d\n", g_up ? "up" : "OFF",
	       (g_cfg.pad_sticks & CFG_SPY_OFF) ? " but switched off in settings" : "", (unsigned)g_sent,
	       (unsigned)g_skipped, g_tx_err);
	printk("wire: %u commands, %u bad lines, %u receive errors\n",
	       (unsigned)g_cmds, (unsigned)g_bad_lines, (unsigned)g_rx_errs);
}

#else

bool puck_spy_is_wire(void)
{
	return false;
}

void puck_spy_dump(void)
{
	printk("spy: not built in (uart0 disabled or no async UART API)\n");
}

#endif
