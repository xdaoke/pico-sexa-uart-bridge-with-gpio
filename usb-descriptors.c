// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2021 Álvaro Fernández Rojas <noltari@gmail.com>
 *
 * This file is based on a file originally part of the
 * MicroPython project, http://micropython.org/
 *
 * Copyright (c) 2020 Raspberry Pi (Trading) Ltd.
 * Copyright (c) 2019 Damien P. George
 */

#include <tusb.h>

#include "serial.h"

#define DESC_STR_MAX 20

#define USBD_VID 0x3171 /* 8086 Consultancy */
#define USBD_PID 0x0060 /* PicoUART6 */

#define USBD_MAX_POWER_MA 500

/*
 * USB 配置：7 个 CDC（0~5 = 6 路 UART，6 = GPIO 命令口），无 vendor/I2C。
 *
 * 重要（修复枚举失败）：
 * 配置描述符的总长度（wTotalLength）与数组大小，一律由实际写入的描述符
 * 字节数自动推导（sizeof），不再依赖 tusb_config.h 里的 CFG_TUD_CDC 宏。
 * 旧写法 usbd_desc_cfg[9 + TUD_CDC_DESC_LEN * CFG_TUD_CDC] 在两台机器配置
 * 不一致时会导致 wTotalLength 与实际字节数错位，主机读到尾部全 0 字节，
 * 报 "invalid descriptor of length 0" 并 SET_CONFIGURATION 失败（-32）。
 */

#define USBD_ITF_CDC_0 0
#define USBD_ITF_CDC_1 2
#define USBD_ITF_CDC_2 4
#define USBD_ITF_CDC_3 6
#define USBD_ITF_CDC_4 8
#define USBD_ITF_CDC_5 10
#define USBD_ITF_CDC_6 12
#define USBD_ITF_MAX 14

// 每个 CDC 用 3 个端点：通知 IN（中断）、数据 OUT（批量）、数据 IN（批量）。
// 端点号必须 < CFG_TUD_ENDPPOINT_MAX（RP2040 = 16，即 0~15）。
#define USBD_CDC_0_EP_CMD 0x81
#define USBD_CDC_1_EP_CMD 0x83
#define USBD_CDC_2_EP_CMD 0x85
#define USBD_CDC_3_EP_CMD 0x87
#define USBD_CDC_4_EP_CMD 0x89
#define USBD_CDC_5_EP_CMD 0x8B
#define USBD_CDC_6_EP_CMD 0x8A

#define USBD_CDC_0_EP_OUT 0x01
#define USBD_CDC_1_EP_OUT 0x03
#define USBD_CDC_2_EP_OUT 0x05
#define USBD_CDC_3_EP_OUT 0x07
#define USBD_CDC_4_EP_OUT 0x09
#define USBD_CDC_5_EP_OUT 0x0B
#define USBD_CDC_6_EP_OUT 0x0E

#define USBD_CDC_0_EP_IN 0x82
#define USBD_CDC_1_EP_IN 0x84
#define USBD_CDC_2_EP_IN 0x86
#define USBD_CDC_3_EP_IN 0x88
#define USBD_CDC_4_EP_IN 0x8E
#define USBD_CDC_5_EP_IN 0x8C
#define USBD_CDC_6_EP_IN 0x8F

#define USBD_CDC_CMD_MAX_SIZE 8
#define USBD_CDC_IN_OUT_MAX_SIZE 64

#define USBD_STR_0 0x00
#define USBD_STR_MANUF 0x01
#define USBD_STR_PRODUCT 0x02
#define USBD_STR_SERIAL 0x03
#define USBD_STR_CDC 0x04

static const tusb_desc_device_t usbd_desc_device = {
	.bLength = sizeof(tusb_desc_device_t),
	.bDescriptorType = TUSB_DESC_DEVICE,
	.bcdUSB = 0x0200,
	.bDeviceClass = TUSB_CLASS_MISC,
	.bDeviceSubClass = MISC_SUBCLASS_COMMON,
	.bDeviceProtocol = MISC_PROTOCOL_IAD,
	.bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
	.idVendor = USBD_VID,
	.idProduct = USBD_PID,
	.bcdDevice = 0x0100,
	.iManufacturer = USBD_STR_MANUF,
	.iProduct = USBD_STR_PRODUCT,
	.iSerialNumber = USBD_STR_SERIAL,
	.bNumConfigurations = 1,
};

/* 7 个 CDC 描述符（不含 config header），用宏定义一次以便计算长度 */
#define USBD_CDC_DESCRIPTORS \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_0, USBD_STR_CDC, USBD_CDC_0_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_0_EP_OUT, USBD_CDC_0_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_1, USBD_STR_CDC, USBD_CDC_1_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_1_EP_OUT, USBD_CDC_1_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_2, USBD_STR_CDC, USBD_CDC_2_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_2_EP_OUT, USBD_CDC_2_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_3, USBD_STR_CDC, USBD_CDC_3_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_3_EP_OUT, USBD_CDC_3_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_4, USBD_STR_CDC, USBD_CDC_4_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_4_EP_OUT, USBD_CDC_4_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_5, USBD_STR_CDC, USBD_CDC_5_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_5_EP_OUT, USBD_CDC_5_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE), \
	TUD_CDC_DESCRIPTOR(USBD_ITF_CDC_6, USBD_STR_CDC, USBD_CDC_6_EP_CMD, \
		USBD_CDC_CMD_MAX_SIZE, USBD_CDC_6_EP_OUT, USBD_CDC_6_EP_IN, \
		USBD_CDC_IN_OUT_MAX_SIZE)

/* CDC 描述符区单独放一个数组，其 sizeof 即为 CDC 部分字节数 */
static const uint8_t usbd_desc_cdc[7 * TUD_CDC_DESC_LEN] = {
	USBD_CDC_DESCRIPTORS
};

/* 总长度由真实字节数推导，杜绝 wTotalLength 与实际不符 */
#define USBD_DESC_LEN (TUD_CONFIG_DESC_LEN + sizeof(usbd_desc_cdc))

static const uint8_t usbd_desc_cfg[USBD_DESC_LEN] = {
	TUD_CONFIG_DESCRIPTOR(1, USBD_ITF_MAX, USBD_STR_0, USBD_DESC_LEN,
		TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, USBD_MAX_POWER_MA),

	USBD_CDC_DESCRIPTORS
};

/* 编译期兜底：若描述符数量与声明长度不符，直接编译失败而不必烧录碰运气 */
TU_VERIFY_STATIC(sizeof(usbd_desc_cfg) ==
	(TUD_CONFIG_DESC_LEN + 7 * TUD_CDC_DESC_LEN),
	"USB descriptor length mismatch: expected 7 CDC descriptors");

char serial[17];

static char *const usbd_desc_str[] = {
	[USBD_STR_MANUF] = "8086 Consultancy",
	[USBD_STR_PRODUCT] = "PicoUART6",
	[USBD_STR_SERIAL] = serial,
	[USBD_STR_CDC] = "CDC Serial",
};

const uint8_t *tud_descriptor_device_cb(void)
{
	return (const uint8_t *) &usbd_desc_device;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
	(void) index;
	return usbd_desc_cfg;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
	static uint16_t desc_str[DESC_STR_MAX];
	uint8_t len;

	(void) langid;

	if (index == 0) {
		desc_str[1] = 0x0409;
		len = 1;
	} else {
		const char *str;

		if (index >= sizeof(usbd_desc_str) / sizeof(usbd_desc_str[0]))
			return NULL;

		str = usbd_desc_str[index];
		for (len = 0; len < DESC_STR_MAX - 1 && str[len]; ++len)
			desc_str[1 + len] = str[len];
	}

	desc_str[0] = (TUSB_DESC_STRING << 8) | (2 * len + 2);

	return desc_str;
}
