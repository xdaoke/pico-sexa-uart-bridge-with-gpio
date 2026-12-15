// SPDX-License-Identifier: MIT
/*
 * Copyright 2021 Álvaro Fernández Rojas <noltari@gmail.com>
 * Copyright (c) 2022 Nicolai Electronics
 * Copyright (c) 2023 Chris Burton
 */

#include "bsp/board.h"
#include <hardware/irq.h>
#include <hardware/structs/sio.h>
#include <hardware/uart.h>
#include <hardware/structs/pio.h>
#include <pico/multicore.h>
#include <pico/stdlib.h>
#include <pico/util/queue.h>
#include <string.h>
#include <tusb.h>
#include <uart_rx.pio.h>
#include <uart_tx.pio.h>
#include <hardware/flash.h>
#include <hardware/watchdog.h>
#include "serial.h"

#if !defined(MIN)
#define MIN(a, b) ((a > b) ? b : a)
#endif /* MIN */

// might as well use our RAM
#define BUFFER_SIZE 2560

#define DEF_BIT_RATE 9600
#define DEF_STOP_BITS 1
#define DEF_PARITY 0
#define DEF_DATA_BITS 8

// GPIO command protocol (on the 7th CDC interface)
#define UART_PORT_COUNT 6
#define GPIO_CMD_ITF 6
#define CMD_REPLY_OK     "OK\r\n"
#define CMD_REPLY_ERR    "ERR\r\n"
#define CMD_REPLY_PONG   "PONG\r\n"
#define GPIO_EVT_QUEUE_SIZE 32

/* ---------------- Watchdog (dual-core cross-check) ----------------
 * 两个核各自刷新自己的心跳，任一核在 WDT_HEARTBEAT_US 内没有更新，
 * 另一个核就停止喂狗，让硬件看门狗复位整片。任一核卡死都能被拉起来。
 */
#define WDT_TIMEOUT_MS        5000
#define WDT_HEARTBEAT_US      (WDT_TIMEOUT_MS * 1000)
#define RST_REPORT_INTERVAL_US  1000000   // 复位通知重发间隔 1s
#define RST_REPORT_WINDOW_US   30000000   // 开机后 30s 内持续上报，确保上位机重连后收得到

static volatile uint32_t g_core0_beat;
static volatile uint32_t g_core1_beat;
static volatile bool     g_report_reset;       // 本次启动由看门狗复位引起，需上报
static uint32_t          g_report_next_us;
static uint32_t          g_report_deadline_us;

static inline bool wdt_beat_fresh(uint32_t beat, uint32_t now)
{
	return (uint32_t)(now - beat) < WDT_HEARTBEAT_US;
}

// 只有两个核的心跳都新鲜才喂狗；任一核停摆 -> 自然超时复位
static inline void wdt_feed(uint32_t now)
{
	if (wdt_beat_fresh(g_core0_beat, now) && wdt_beat_fresh(g_core1_beat, now))
		watchdog_update();
}

typedef struct {
	uart_inst_t *const inst;
	uint8_t tx_pin;
	uint8_t rx_pin;
	uint    sm;
} uart_id_t;

typedef struct {
	cdc_line_coding_t usb_lc;
	cdc_line_coding_t uart_lc;
	mutex_t lc_mtx;
	uint8_t uart_rx_buffer[BUFFER_SIZE];
	uint32_t uart_rx_pos;
	uint8_t uart_to_usb_buffer[BUFFER_SIZE];
	uint32_t uart_to_usb_pos;
	mutex_t uart_mtx;
	uint8_t usb_to_uart_buffer[BUFFER_SIZE];
	uint32_t usb_to_uart_pos;
	uint32_t usb_to_uart_snd;
	mutex_t usb_mtx;
} uart_data_t;

// Pin numbers are GPIO numbers. Physical header pin in parentheses.
// UART0/1 use hardware UART; UART2-5 use PIO state machines.
//   UART0  GPIO0/GPIO1   (header 1,2)   uart0
//   UART1  GPIO2/GPIO3   (header 4,5)   pio sm0
//   UART2  GPIO4/GPIO5   (header 6,7)   uart1
//   UART3  GPIO6/GPIO7   (header 9,10)  pio sm1
//   UART4  GPIO8/GPIO9   (header 11,12) pio sm2
//   UART5  GPIO10/GPIO11 (header 14,15) pio sm3
uart_id_t UART_ID[CFG_TUD_CDC] = {
	{
		.inst = uart0,
		.tx_pin = 0,
		.rx_pin = 1,
	},{
		.inst = 0,
		.tx_pin = 2,
		.rx_pin = 3,
		.sm = 0,
	},{
		.inst = uart1,
		.tx_pin = 4,
		.rx_pin = 5,
	},{
		.inst = 0,
		.tx_pin = 6,
		.rx_pin = 7,
		.sm = 1,
	},{
		.inst = 0,
		.tx_pin = 8,
		.rx_pin = 9,
		.sm = 2,
	},{
		.inst = 0,
		.tx_pin = 10,
		.rx_pin = 11,
		.sm = 3,
	},
	// index 6 = GPIO command CDC, no UART attached
	{
		.inst = 0,
		.tx_pin = 0,
		.rx_pin = 0,
		.sm = 0,
	}
};

uart_data_t UART_DATA[CFG_TUD_CDC];

uint rx_offset=0;
uint rxp_offset=0;

uint tx_offset=0;
uint txp_offset=0;

static inline uint databits_usb2uart(uint8_t data_bits)
{
	switch (data_bits) {
		case 5:
			return 5;
		case 6:
			return 6;
		case 7:
			return 7;
		default:
			return 8;
	}
}

static inline uart_parity_t parity_usb2uart(uint8_t usb_parity)
{
	switch (usb_parity) {
		case 1:
			return UART_PARITY_ODD;
		case 2:
			return UART_PARITY_EVEN;
		default:
			return UART_PARITY_NONE;
	}
}

static inline uint stopbits_usb2uart(uint8_t stop_bits)
{
	switch (stop_bits) {
		case 2:
			return 2;
		default:
			return 1;
	}
}

void update_uart_cfg(uint8_t itf)
{
	uart_id_t *ui = &UART_ID[itf];
	uart_data_t *ud = &UART_DATA[itf];

	if (mutex_try_enter(&ud->lc_mtx, NULL)) {
		if (ui->inst != 0) { //regular uart
			if (ud->usb_lc.bit_rate != ud->uart_lc.bit_rate) {
				uart_set_baudrate(ui->inst, ud->usb_lc.bit_rate);
				ud->uart_lc.bit_rate = ud->usb_lc.bit_rate;
			}

			if ((ud->usb_lc.stop_bits != ud->uart_lc.stop_bits) ||
			   (ud->usb_lc.parity != ud->uart_lc.parity) ||
			   (ud->usb_lc.data_bits != ud->uart_lc.data_bits)) {
				uart_set_format(ui->inst,
					databits_usb2uart(ud->usb_lc.data_bits),
					stopbits_usb2uart(ud->usb_lc.stop_bits),
					parity_usb2uart(ud->usb_lc.parity));
				ud->uart_lc.data_bits = ud->usb_lc.data_bits;
				ud->uart_lc.parity = ud->usb_lc.parity;
				ud->uart_lc.stop_bits = ud->usb_lc.stop_bits;
			}
		} else {
			if (ud->usb_lc.bit_rate != ud->uart_lc.bit_rate) {
				uart_baud(pio0,ui->sm,ud->usb_lc.bit_rate);
				uart_baud(pio1,ui->sm,ud->usb_lc.bit_rate);
				ud->uart_lc.bit_rate = ud->usb_lc.bit_rate;
			}
			if (ud->usb_lc.parity != ud->uart_lc.parity) {
				ud->uart_lc.parity = ud->usb_lc.parity;
				if (ud->usb_lc.parity == UART_PARITY_NONE) {
					uart_rx_program_init(pio0, ui->sm, rx_offset, ui->rx_pin, ud->uart_lc.bit_rate);
					uart_tx_program_init(pio1, ui->sm, tx_offset, ui->tx_pin, ud->uart_lc.bit_rate);
				} else {
					uart_rx_program_init(pio0, ui->sm, rxp_offset, ui->rx_pin, ud->uart_lc.bit_rate);
					uart_tx_program_init(pio1, ui->sm, txp_offset, ui->tx_pin, ud->uart_lc.bit_rate);
				}
			}
		}
		mutex_exit(&ud->lc_mtx);
	}
}

void usb_read_bytes(uint8_t itf) {
	uint32_t len = tud_cdc_n_available(itf);

	if (len) {
		uart_data_t *ud = &UART_DATA[itf];

		mutex_enter_blocking(&ud->usb_mtx);

		len = MIN(len, BUFFER_SIZE - ud->usb_to_uart_pos);
		if (len) {
			uint32_t count;

			count = tud_cdc_n_read(itf, &ud->usb_to_uart_buffer[ud->usb_to_uart_pos], len);
			ud->usb_to_uart_pos += count;
		}

		mutex_exit(&ud->usb_mtx);
	}
}

void usb_write_bytes(uint8_t itf) {
	uart_data_t *ud = &UART_DATA[itf];

	if (ud->uart_to_usb_pos && mutex_try_enter(&ud->uart_mtx, NULL)) {
		uint32_t count;

		count = tud_cdc_n_write(itf, ud->uart_to_usb_buffer, ud->uart_to_usb_pos);
		if (count < ud->uart_to_usb_pos)
			memcpy(ud->uart_to_usb_buffer, &ud->uart_to_usb_buffer[count],
			      ud->uart_to_usb_pos - count);
		ud->uart_to_usb_pos -= count;

		mutex_exit(&ud->uart_mtx);

		if (count)
			tud_cdc_n_write_flush(itf);
	}
}

void usb_cdc_process(uint8_t itf)
{
	uart_data_t *ud = &UART_DATA[itf];

	mutex_enter_blocking(&ud->lc_mtx);
	tud_cdc_n_get_line_coding(itf, &ud->usb_lc);
	mutex_exit(&ud->lc_mtx);

	usb_read_bytes(itf);
	usb_write_bytes(itf);
}

/* ---------------- GPIO command interface (CDC 6) ---------------- */

typedef struct {
	uint8_t pin;
	uint8_t level;
	uint32_t ms;
} gpio_evt_t;

static queue_t gpio_evt_queue;
static char gpio_cmd_line[128];
static uint gpio_cmd_len;

static void gpio_cmd_reply(const char *s)
{
	if (!tud_cdc_n_connected(GPIO_CMD_ITF))
		return;
	uint32_t n = strlen(s);
	if (tud_cdc_n_write_available(GPIO_CMD_ITF) >= n) {
		tud_cdc_n_write(GPIO_CMD_ITF, (const void *) s, n);
		tud_cdc_n_write_flush(GPIO_CMD_ITF);
	}
}

static bool pin_is_reserved(uint pin)
{
	for (int i = 0; i < UART_PORT_COUNT; i++) {
		if (pin == UART_ID[i].tx_pin || pin == UART_ID[i].rx_pin)
			return true;
	}
	return false;
}

static bool parse_uint(const char *s, uint *out)
{
	if (!s || !*s)
		return false;
	uint v = 0;
	while (*s) {
		if (*s < '0' || *s > '9')
			return false;
		v = v * 10 + (uint) (*s - '0');
		s++;
	}
	*out = v;
	return true;
}

// Shared GPIO IRQ callback: only pushes events; never touches USB here.
static void gpio_irq_cb(uint gpio, uint32_t event_mask)
{
	(void) event_mask;
	gpio_evt_t e = {
		.pin = (uint8_t) gpio,
		.level = (uint8_t) gpio_get(gpio),
		.ms = time_us_32() / 1000
	};
	queue_try_add(&gpio_evt_queue, &e);
}

static void gpio_cmd_exec(char *line)
{
	char *tok[4];
	int nt = 0;
	char *p = line;

	while (*p && nt < 4) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		tok[nt++] = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;
		if (*p)
			*p++ = '\0';
	}
	if (nt == 0)
		return;

	if (strcmp(tok[0], "PING") == 0) {
		gpio_cmd_reply(CMD_REPLY_PONG);
		return;
	}
	if (strcmp(tok[0], "HELP") == 0) {
		gpio_cmd_reply("PING|INIT p d|SET p|CLR p|WRITE p v|READ p|PULL p m|MON p e\r\n");
		return;
	}

	uint pin, val;
	if (nt < 2 || !parse_uint(tok[1], &pin) || pin > 28 || pin_is_reserved(pin)) {
		gpio_cmd_reply(CMD_REPLY_ERR);
		return;
	}

	if (strcmp(tok[0], "INIT") == 0) {
		// d: 0 = input, 1 = output
		if (nt < 3 || !parse_uint(tok[2], &val) || val > 1) {
			gpio_cmd_reply(CMD_REPLY_ERR);
			return;
		}
		gpio_init(pin);
		gpio_set_dir(pin, val ? GPIO_OUT : GPIO_IN);
		gpio_cmd_reply(CMD_REPLY_OK);
	} else if (strcmp(tok[0], "SET") == 0 || strcmp(tok[0], "CLR") == 0) {
		// Drive output high / low (also initializes the pin as output)
		gpio_init(pin);
		gpio_set_dir(pin, GPIO_OUT);
		gpio_put(pin, tok[0][1] == 'E' ? 1 : 0);
		gpio_cmd_reply(CMD_REPLY_OK);
	} else if (strcmp(tok[0], "WRITE") == 0) {
		if (nt < 3 || !parse_uint(tok[2], &val) || val > 1) {
			gpio_cmd_reply(CMD_REPLY_ERR);
			return;
		}
		gpio_init(pin);
		gpio_set_dir(pin, GPIO_OUT);
		gpio_put(pin, val);
		gpio_cmd_reply(CMD_REPLY_OK);
	} else if (strcmp(tok[0], "READ") == 0) {
		char r[16];
		snprintf(r, sizeof(r), "%u\r\n", (uint) gpio_get(pin));
		gpio_cmd_reply(r);
	} else if (strcmp(tok[0], "PULL") == 0) {
		// m: 0 = none, 1 = pull-up, 2 = pull-down
		if (nt < 3 || !parse_uint(tok[2], &val) || val > 2) {
			gpio_cmd_reply(CMD_REPLY_ERR);
			return;
		}
		gpio_init(pin);
		gpio_set_dir(pin, GPIO_IN);
		if (val == 1)
			gpio_pull_up(pin);
		else if (val == 2)
			gpio_pull_down(pin);
		else
			gpio_disable_pulls(pin);
		gpio_cmd_reply(CMD_REPLY_OK);
	} else if (strcmp(tok[0], "MON") == 0) {
		// e: 0 = off, 1 = rising, 2 = falling, 3 = both
		if (nt < 3 || !parse_uint(tok[2], &val) || val > 3) {
			gpio_cmd_reply(CMD_REPLY_ERR);
			return;
		}
		uint32_t mask = 0;
		if (val & 1)
			mask |= GPIO_IRQ_EDGE_RISE;
		if (val & 2)
			mask |= GPIO_IRQ_EDGE_FALL;
		gpio_init(pin);
		gpio_set_dir(pin, GPIO_IN);
		if (mask)
			gpio_set_irq_enabled(pin, mask, true);
		else
			gpio_set_irq_enabled(pin, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, false);  // MON p 0: really disable
		gpio_cmd_reply(CMD_REPLY_OK);
	} else {
		gpio_cmd_reply(CMD_REPLY_ERR);
	}
}

static void gpio_cmd_poll(void)
{
	// Report a watchdog reboot on the command port. Repeat every second for a
	// 30s window after boot: the host often re-enumerates/reconnects late and
	// may miss the first send, so keep pushing until the window closes.
	if (g_report_reset && tud_cdc_n_connected(GPIO_CMD_ITF)) {
		uint32_t now = time_us_32();
		if ((int32_t)(now - g_report_deadline_us) < 0 &&
		    (int32_t)(now - g_report_next_us) >= 0) {
			gpio_cmd_reply("RST WDT\r\n");
			g_report_next_us = now + RST_REPORT_INTERVAL_US;
		}
	}

	// Receive command bytes, split on CR/LF
	uint8_t buf[64];
	uint32_t avail = tud_cdc_n_available(GPIO_CMD_ITF);
	if (avail) {
		uint32_t room = MIN(avail, (uint32_t) sizeof(buf));
		if (room) {
			uint32_t got = tud_cdc_n_read(GPIO_CMD_ITF, buf, room);
			for (uint32_t i = 0; i < got; i++) {
				char c = (char) buf[i];
				if (c == '\n' || c == '\r') {
					if (gpio_cmd_len) {
						gpio_cmd_line[gpio_cmd_len] = '\0';
						gpio_cmd_exec(gpio_cmd_line);
						gpio_cmd_len = 0;
					}
				} else if (gpio_cmd_len < sizeof(gpio_cmd_line) - 1) {
					gpio_cmd_line[gpio_cmd_len++] = c;
				}
			}
		}
	}

	// Push queued level-change events up to the host
	gpio_evt_t e;
	while (queue_try_remove(&gpio_evt_queue, &e)) {
		char r[48];
		snprintf(r, sizeof(r), "EVT %u %u %lu\r\n",
		         (uint) e.pin, (uint) e.level, (unsigned long) e.ms);
		gpio_cmd_reply(r);
	}
}

void core1_entry(void)
{
	tusb_init();

	// Install the GPIO IRQ callback ON CORE1 and enable the bank IRQ here.
	// gpio_set_irq_enabled() later (from MON, also on core1) writes core1's
	// INTE bits; both halves must live on the same core. Passing mask=0 means
	// no pin is enabled yet — MON enables individual pins as needed.
	gpio_set_irq_enabled_with_callback(0, 0, true, gpio_irq_cb);

	while (1) {
		int itf;

		g_core1_beat = time_us_32();
		wdt_feed(g_core1_beat);

		tud_task();

		for (itf = 0; itf < CFG_TUD_CDC; itf++) {
			if (!tud_cdc_n_connected(itf))
				continue;
			if (itf == GPIO_CMD_ITF)
				gpio_cmd_poll();
			else
				usb_cdc_process(itf);
		}
	}
}

void uart_read_bytes(uint8_t itf)
{
	const uart_id_t *ui = &UART_ID[itf];
	uart_data_t *ud = &UART_DATA[itf];

	if (ui->inst != 0) {
		if (uart_is_readable(ui->inst)) {
			while (uart_is_readable(ui->inst) &&
					ud->uart_rx_pos < BUFFER_SIZE) {
				ud->uart_rx_buffer[ud->uart_rx_pos] = uart_getc(ui->inst);
				ud->uart_rx_pos++;
			}
		}
	} else {
		if (!pio_sm_is_rx_fifo_empty(pio0, ui->sm)) {
			while (!pio_sm_is_rx_fifo_empty(pio0, ui->sm) &&
			      ud->uart_rx_pos < BUFFER_SIZE) {
				ud->uart_rx_buffer[ud->uart_rx_pos] =  uart_rx_program_getc(pio0, ui->sm);
				ud->uart_rx_pos++;
			}
		}
	}
	// If we can get the uart mutex then copy the UART data to the uart USB sender, otherwise we'll get it next time around
	if (mutex_try_enter(&ud->uart_mtx, NULL)) {
		// Ensure we don't overflow the uart_to_usb_buffer
		uint32_t len = MIN(ud->uart_rx_pos, BUFFER_SIZE - ud->uart_to_usb_pos);
		memcpy(&ud->uart_to_usb_buffer[ud->uart_to_usb_pos], ud->uart_rx_buffer, len);
		ud->uart_to_usb_pos += len;
		ud->uart_rx_pos = 0;
		mutex_exit(&ud->uart_mtx);
	}
}

void uart_write_bytes(uint8_t itf) {
	const uart_id_t *ui = &UART_ID[itf];
	uart_data_t *ud = &UART_DATA[itf];

	// Try to get the usb_mutex and don't block if we cannot get it, we'll TX the data next passs
	if ((ud->usb_to_uart_pos) && (ud->usb_to_uart_snd < ud->usb_to_uart_pos) &&
	    mutex_try_enter(&ud->usb_mtx, NULL)) {

		if (ui->inst != 0){
			while (uart_is_writable(ui->inst)&&(ud->usb_to_uart_snd < ud->usb_to_uart_pos)) {
				uart_putc(ui->inst, ud->usb_to_uart_buffer[ud->usb_to_uart_snd++]);
			}
		} else {
			size_t bufspace=7-pio_sm_get_tx_fifo_level(pio1,ui->sm);
			size_t tosend=ud->usb_to_uart_pos-ud->usb_to_uart_snd;
			tosend = MIN(tosend,bufspace);

			for (size_t i = 0; i<tosend; ++i) {
				uart_tx_program_putc(pio1, ui->sm, ud->usb_to_uart_buffer[ud->usb_to_uart_snd+i],ud->usb_lc.parity);
			}
			ud->usb_to_uart_snd+=tosend;
		}
		// only reset buffers if we've sent everything
		if (ud->usb_to_uart_snd == ud->usb_to_uart_pos) {
			ud->usb_to_uart_pos = 0;
			ud->usb_to_uart_snd = 0;
		}
		mutex_exit(&ud->usb_mtx);
	}
}

static inline void init_usb_cdc_serial_num() {
	uint8_t id[8];
	flash_get_unique_id(id);
	for (int i = 0; i < 8; ++i) {
		sprintf(serial + 2 * i, "%X", id[i]);
	}
	serial[16] = '\0';
}

void init_uart_data(uint8_t itf) {
	uart_id_t *ui = &UART_ID[itf];
	uart_data_t *ud = &UART_DATA[itf];

	if (ui->inst != 0) {
		/* Pinmux */
		gpio_set_function(ui->tx_pin, GPIO_FUNC_UART);
		gpio_set_function(ui->rx_pin, GPIO_FUNC_UART);
	}

	/* USB CDC LC */
	ud->usb_lc.bit_rate = DEF_BIT_RATE;
	ud->usb_lc.data_bits = DEF_DATA_BITS;
	ud->usb_lc.parity = DEF_PARITY;
	ud->usb_lc.stop_bits = DEF_STOP_BITS;

	/* UART LC */
	ud->uart_lc.bit_rate = DEF_BIT_RATE;
	ud->uart_lc.data_bits = DEF_DATA_BITS;
	ud->uart_lc.parity = DEF_PARITY;
	ud->uart_lc.stop_bits = DEF_STOP_BITS;

	/* Buffer */
	ud->uart_rx_pos = 0;
	ud->uart_to_usb_pos = 0;
	ud->usb_to_uart_pos = 0;
	ud->usb_to_uart_snd = 0;

	/* Mutex */
	mutex_init(&ud->lc_mtx);
	mutex_init(&ud->uart_mtx);
	mutex_init(&ud->usb_mtx);

	if (ui->inst != 0){
		/* UART start */
		uart_init(ui->inst, ud->usb_lc.bit_rate);
		uart_set_hw_flow(ui->inst, false, false);
		uart_set_format(ui->inst, databits_usb2uart(ud->usb_lc.data_bits),
		stopbits_usb2uart(ud->usb_lc.stop_bits),
		parity_usb2uart(ud->usb_lc.parity));
	} else {
		// Set up the state machine we're going to use to for rx/tx
		uart_rx_program_init(pio0, ui->sm, rx_offset, ui->rx_pin, ud->uart_lc.bit_rate);
		uart_tx_program_init(pio1, ui->sm, tx_offset, ui->tx_pin, ud->uart_lc.bit_rate);
	}
}

int main(void)
{
	int itf;
	uint32_t now;

	// Capture reboot cause BEFORE watchdog_enable(), which sets the marker.
	g_report_reset = watchdog_enable_caused_reboot();
	now = time_us_32();
	g_report_next_us = now;
	g_report_deadline_us = now + RST_REPORT_WINDOW_US;

	// store our PIO programs in tbe instruction registers
	// we'll use pio0 for RX and pio1 for tx so only one copy of each is needed
	// however we'll use a different program to send/receive with parity
	rx_offset = pio_add_program(pio0, &uart_rx_program);
	tx_offset = pio_add_program(pio1, &uart_tx_program);
	rxp_offset = pio_add_program(pio0, &uart_rxp_program);
	txp_offset = pio_add_program(pio1, &uart_txp_program);

	board_init();

	// GPIO command interface: event queue only.
	// NOTE: GPIO IRQ state (callback + INTE enable bits) is PER-CORE on RP2040.
	// The MON command is parsed on core1, so the callback must be registered
	// there too; registering it here on core0 leaves core1's IO_IRQ_BANK0 with
	// no handler and no IRQ enabled, so edges never reach gpio_irq_cb.
	queue_init(&gpio_evt_queue, sizeof(gpio_evt_t), GPIO_EVT_QUEUE_SIZE);

	init_usb_cdc_serial_num();

	// Only 6 real UART ports; index 6 is the GPIO command CDC (no UART)
	for (itf = 0; itf < UART_PORT_COUNT; itf++)
		init_uart_data(itf);

	// Seed both heartbeats so the cross-check does not trip during startup.
	g_core0_beat = g_core1_beat = time_us_32();
	watchdog_enable(WDT_TIMEOUT_MS, true);

	multicore_launch_core1(core1_entry);

	while (1) {
		g_core0_beat = time_us_32();
		wdt_feed(g_core0_beat);

		for (itf = 0; itf < UART_PORT_COUNT; itf++) {
			update_uart_cfg(itf);
			uart_read_bytes(itf);
			uart_write_bytes(itf);
		}
	}

	return 0;
}

