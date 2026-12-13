/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file usb_midi.c
 * @brief USB MIDI 2.0 (MIDI 1.0 in UMP) device transport implementation.
 *
 * Exposes Zephyrphonic as a USB MIDI 2.0 class device on ``zephyr_udc0``
 * advertising MIDI 1.0 protocol capability (MT=2 Channel Voice, MT=1 System
 * Common/Real-Time, MT=3 SysEx7) with automatic USB MIDI 1.0 Alt Setting 0
 * fallback for legacy hosts.
 *
 * @note USB MIDI 2.0 class setup and UMP Stream Responder integration are
 *       based on the Zephyr USB MIDI sample by Titouan Christophe
 *       (Copyright (c) 2024 Titouan Christophe, Apache-2.0). USB device stack
 *       descriptor and configuration boilerplate is based on Zephyr's
 *       ``samples/subsys/usb/common/sample_usbd_init.c``
 *       (Copyright (c) 2023 Nordic Semiconductor ASA, Apache-2.0).
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_midi2.h>
#include <ump_stream_responder.h>
#include "midi_handler.h"
#include "usb_midi.h"

LOG_MODULE_DECLARE(midi_synth, CONFIG_LOG_DEFAULT_LEVEL);

/** @brief Devicetree node for the USB MIDI 2.0 device instance. */
#define USB_MIDI_DT_NODE DT_NODELABEL(usb_midi)

/** @brief Open-source development USB Vendor ID (pid.codes test range). */
#define USB_MIDI_VID 0x1209U

/** @brief Development USB Product ID for Zephyrphonic. */
#define USB_MIDI_PID 0x0001U

/** @brief USB maximum bus power draw in 2 mA units (125 = 250 mA). */
#define USB_MIDI_MAX_POWER_2MA 125U

/** @brief USB Interface Association Descriptor subclass and protocol. */
#define USB_IAD_SUBCLASS 0x02U
#define USB_IAD_PROTOCOL 0x01U

/** @brief First USB configuration value. */
#define USB_MIDI_CFG_NUM 1U

/** @brief Encapsulated runtime state for the USB MIDI transport. */
struct usb_midi_state {
	atomic_t ready;
};

static struct usb_midi_state m_usb_midi = {
	.ready = ATOMIC_INIT(0),
};

static const struct device *const m_usb_midi_dev = DEVICE_DT_GET(USB_MIDI_DT_NODE);

static const struct ump_endpoint_dt_spec m_ump_ep_dt =
	UMP_ENDPOINT_DT_SPEC_GET(USB_MIDI_DT_NODE);

static const struct ump_stream_responder_cfg m_responder_cfg =
	UMP_STREAM_RESPONDER(m_usb_midi_dev, usbd_midi_send, &m_ump_ep_dt);

USBD_DEVICE_DEFINE(zephyrphonic_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   USB_MIDI_VID, USB_MIDI_PID);

USBD_DESC_LANG_DEFINE(zephyrphonic_lang);
USBD_DESC_MANUFACTURER_DEFINE(zephyrphonic_mfr, "Jan-Willem Smaal");
USBD_DESC_PRODUCT_DEFINE(zephyrphonic_product, "Zephyrphonic");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(zephyrphonic_sn)));

USBD_DESC_CONFIG_DEFINE(zephyrphonic_fs_cfg_desc, "FS Configuration");
USBD_DESC_CONFIG_DEFINE(zephyrphonic_hs_cfg_desc, "HS Configuration");

USBD_CONFIGURATION_DEFINE(zephyrphonic_fs_config,
			  USB_SCD_SELF_POWERED,
			  USB_MIDI_MAX_POWER_2MA,
			  &zephyrphonic_fs_cfg_desc);

USBD_CONFIGURATION_DEFINE(zephyrphonic_hs_config,
			  USB_SCD_SELF_POWERED,
			  USB_MIDI_MAX_POWER_2MA,
			  &zephyrphonic_hs_cfg_desc);

static void usb_midi_rx_packet_cb(const struct device *dev, const struct midi_ump ump)
{
	ARG_UNUSED(dev);

	if (UMP_MT(ump) == UMP_MT_UMP_STREAM) {
		(void)ump_stream_respond(&m_responder_cfg, ump);
		return;
	}

	midi_handler_rx_ump(ump);
}

static void usb_midi_ready_cb(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);

	if (ready) {
		atomic_set(&m_usb_midi.ready, 1);
		LOG_INF("USB MIDI interface ready");
	} else {
		atomic_set(&m_usb_midi.ready, 0);
		LOG_INF("USB MIDI interface disconnected");
	}
}

static const struct usbd_midi_ops m_usb_midi_ops = {
	.rx_packet_cb = usb_midi_rx_packet_cb,
	.ready_cb = usb_midi_ready_cb,
};

static int usb_midi_register_speed(struct usbd_context *ctx, enum usbd_speed speed,
				   struct usbd_config_node *cfg)
{
	int ret;

	ret = usbd_add_configuration(ctx, speed, cfg);
	if (ret < 0) {
		LOG_ERR("Failed to add USB configuration (%d)", ret);
		return ret;
	}

	ret = usbd_register_all_classes(ctx, speed, USB_MIDI_CFG_NUM, NULL);
	if (ret < 0) {
		LOG_ERR("Failed to register USB classes (%d)", ret);
		return ret;
	}

	/* USB MIDI 2.0 uses an Interface Association Descriptor (IAD) */
	ret = usbd_device_set_code_triple(ctx, speed, USB_BCC_MISCELLANEOUS,
					  USB_IAD_SUBCLASS, USB_IAD_PROTOCOL);
	if (ret < 0) {
		LOG_ERR("Failed to set USB device code triple (%d)", ret);
		return ret;
	}

	return 0;
}

int usb_midi_init(void)
{
	int ret;

	if (!device_is_ready(m_usb_midi_dev)) {
		LOG_ERR("USB MIDI device not ready");
		return -ENODEV;
	}

	usbd_midi_set_ops(m_usb_midi_dev, &m_usb_midi_ops);

	ret = usbd_add_descriptor(&zephyrphonic_usbd, &zephyrphonic_lang);
	if (ret < 0) {
		LOG_ERR("Failed to add USB language descriptor (%d)", ret);
		return ret;
	}

	ret = usbd_add_descriptor(&zephyrphonic_usbd, &zephyrphonic_mfr);
	if (ret < 0) {
		LOG_ERR("Failed to add USB manufacturer descriptor (%d)", ret);
		return ret;
	}

	ret = usbd_add_descriptor(&zephyrphonic_usbd, &zephyrphonic_product);
	if (ret < 0) {
		LOG_ERR("Failed to add USB product descriptor (%d)", ret);
		return ret;
	}

	IF_ENABLED(CONFIG_HWINFO, (
		ret = usbd_add_descriptor(&zephyrphonic_usbd, &zephyrphonic_sn);
	))
	if (ret < 0) {
		LOG_ERR("Failed to add USB serial descriptor (%d)", ret);
		return ret;
	}

	if (USBD_SUPPORTS_HIGH_SPEED &&
	    usbd_caps_speed(&zephyrphonic_usbd) == USBD_SPEED_HS) {
		ret = usb_midi_register_speed(&zephyrphonic_usbd, USBD_SPEED_HS,
					      &zephyrphonic_hs_config);
		if (ret < 0) {
			return ret;
		}
	}

	ret = usb_midi_register_speed(&zephyrphonic_usbd, USBD_SPEED_FS,
				      &zephyrphonic_fs_config);
	if (ret < 0) {
		return ret;
	}

	usbd_self_powered(&zephyrphonic_usbd, true);

	ret = usbd_init(&zephyrphonic_usbd);
	if (ret < 0) {
		LOG_ERR("Failed to initialise USB device stack (%d)", ret);
		return ret;
	}

	ret = usbd_enable(&zephyrphonic_usbd);
	if (ret < 0) {
		LOG_ERR("Failed to enable USB device stack (%d)", ret);
		return ret;
	}

	LOG_INF("USB MIDI 2.0 device enabled (Zephyrphonic)");
	return 0;
}

bool usb_midi_is_ready(void)
{
	return atomic_get(&m_usb_midi.ready) != 0;
}
