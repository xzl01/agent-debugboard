/*
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Copyright (c) Radxa Computer (Shenzhen) Co., Ltd.
 * Copyright (c) Jiali Chen <chenjiali@radxa.com>
 */

#ifndef LINKR_DEBUGGER_WS_POOL_HOST_TEST
#include <stdbool.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "linkr_debugger_json_cursor.h"
#include "linkr_debugger_model.h"
#include "linkr_debugger_reboot.h"
#include "linkr_debugger_capture_arena.h"
#include "linkr_debugger_serial.h"
#include "linkr_debugger_serial_net.h"

#define LINKR_DEBUGGER_WS_ADC_MAX_SAMPLE_RATE_HZ 250U
#define LINKR_DEBUGGER_WS_ADC_FRAME_BUFFER_SIZE 6144U
#define LINKR_DEBUGGER_WS_ADC_MAX_BATCH_SIZE 18U
#define LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE 6144U
#define LINKR_DEBUGGER_WS_TELEMETRY_ADC_CHANNELS \
	LINKR_DEBUGGER_ADC_TELEMETRY_CHANNEL_COUNT
#define LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE 173U
#define LINKR_DEBUGGER_WS_MAX_BATCH_SIZE LINKR_DEBUGGER_WS_ADC_MAX_BATCH_SIZE
#define LINKR_DEBUGGER_WS_SAMPLER_READ_BATCH_SIZE 1U
#define LINKR_DEBUGGER_WS_MESSAGE_MAX 480U

enum linkr_debugger_ws_frame_flag {
	LINKR_DEBUGGER_WS_FRAME_FINAL = 0x01U,
	LINKR_DEBUGGER_WS_FRAME_TEXT = 0x02U,
	LINKR_DEBUGGER_WS_FRAME_BINARY = 0x04U,
	LINKR_DEBUGGER_WS_FRAME_CLOSE = 0x08U,
	LINKR_DEBUGGER_WS_FRAME_PING = 0x10U,
	LINKR_DEBUGGER_WS_FRAME_PONG = 0x20U,
};

enum linkr_debugger_ws_rx_result {
	LINKR_DEBUGGER_WS_RX_MORE = 0,
	LINKR_DEBUGGER_WS_RX_TEXT,
	LINKR_DEBUGGER_WS_RX_BINARY,
	LINKR_DEBUGGER_WS_RX_PING,
	LINKR_DEBUGGER_WS_RX_PONG,
	LINKR_DEBUGGER_WS_RX_CLOSE,
};

#define LINKR_DEBUGGER_WS_CONTROL_PAYLOAD_MAX 125U
#define LINKR_DEBUGGER_WS_UNREPORTED_OVERFLOW \
	(SIZE_MAX ^ (SIZE_MAX >> 1U))
#define LINKR_DEBUGGER_WS_UNREPORTED_COUNT(value) \
	((value) & ~LINKR_DEBUGGER_WS_UNREPORTED_OVERFLOW)

struct linkr_debugger_ws_rx_assembly {
	uint8_t data[LINKR_DEBUGGER_WS_MESSAGE_MAX];
	uint64_t frame_remaining;
	size_t length;
	size_t unreported_length;
	uint32_t message_kind;
	uint32_t frame_flags;
	bool active;
	bool frame_open;
	bool discarding;
};

static void linkr_debugger_ws_rx_reset(
	struct linkr_debugger_ws_rx_assembly *assembly)
{
	assembly->frame_remaining = 0U;
	assembly->length = 0U;
	assembly->unreported_length = 0U;
	assembly->message_kind = 0U;
	assembly->frame_flags = 0U;
	assembly->active = false;
	assembly->frame_open = false;
	assembly->discarding = false;
}

static void linkr_debugger_ws_rx_append(
	struct linkr_debugger_ws_rx_assembly *assembly, const uint8_t *data,
	size_t length)
{
	if (assembly->discarding) {
		return;
	}
	if (length > sizeof(assembly->data) - assembly->length) {
		assembly->discarding = true;
		return;
	}
	if (length != 0U) {
		memcpy(assembly->data + assembly->length, data, length);
		assembly->length += length;
	}
}

/*
 * Zephyr v4.2 websocket_recv_msg() can return payload bytes after a
 * nonblocking short read without updating message_type/remaining. Such bytes
 * remain unreported until a later call reaches either the frame boundary or
 * the caller buffer limit. Keep them, but never dispatch a message until
 * metadata is available, the current frame has no remaining payload, and the
 * WebSocket FIN bit closes the complete (possibly fragmented) message.
 */
static int linkr_debugger_ws_rx_assembly_feed(
	struct linkr_debugger_ws_rx_assembly *assembly, uint8_t *scratch,
	size_t scratch_capacity, const uint8_t *data, size_t length,
	bool metadata_valid, uint32_t frame_flags, uint64_t remaining,
	const uint8_t **message, size_t *message_length)
{
	bool unreported_overflow;
	size_t unreported_length;
	uint32_t control;
	uint32_t kind;
	uint64_t segment_length;
	int result;

	if (assembly == NULL || (data == NULL && length != 0U) ||
	    scratch == NULL || scratch_capacity == 0U || message == NULL ||
	    message_length == NULL) {
		return -EINVAL;
	}
	*message = NULL;
	*message_length = 0U;
	unreported_overflow =
		(assembly->unreported_length &
		 LINKR_DEBUGGER_WS_UNREPORTED_OVERFLOW) != 0U;
	unreported_length = LINKR_DEBUGGER_WS_UNREPORTED_COUNT(
		assembly->unreported_length);
	if (unreported_length > scratch_capacity ||
	    length > scratch_capacity - unreported_length) {
		unreported_overflow = true;
		unreported_length = 0U;
	}
	if (length != 0U && !unreported_overflow) {
		uint8_t *destination = scratch + unreported_length;

		if (destination != data) {
			memmove(destination, data, length);
		}
		unreported_length += length;
	}
	assembly->unreported_length = unreported_length |
		(unreported_overflow ? LINKR_DEBUGGER_WS_UNREPORTED_OVERFLOW : 0U);
	if (!metadata_valid) {
		return LINKR_DEBUGGER_WS_RX_MORE;
	}

	control = frame_flags & (LINKR_DEBUGGER_WS_FRAME_CLOSE |
				 LINKR_DEBUGGER_WS_FRAME_PING |
				 LINKR_DEBUGGER_WS_FRAME_PONG);
	if (control != 0U) {
		uint32_t allowed = LINKR_DEBUGGER_WS_FRAME_FINAL | control;

		if (assembly->frame_open || unreported_overflow || remaining != 0U ||
		    unreported_length > LINKR_DEBUGGER_WS_CONTROL_PAYLOAD_MAX ||
		    (control == LINKR_DEBUGGER_WS_FRAME_CLOSE &&
		     unreported_length == 1U) ||
		    (control != LINKR_DEBUGGER_WS_FRAME_CLOSE &&
		     control != LINKR_DEBUGGER_WS_FRAME_PING &&
		     control != LINKR_DEBUGGER_WS_FRAME_PONG) ||
		    frame_flags != allowed) {
			linkr_debugger_ws_rx_reset(assembly);
			return -EPROTO;
		}
		assembly->unreported_length = 0U;
		*message = scratch;
		*message_length = unreported_length;
		if (control == LINKR_DEBUGGER_WS_FRAME_PING) {
			return LINKR_DEBUGGER_WS_RX_PING;
		}
		if (control == LINKR_DEBUGGER_WS_FRAME_PONG) {
			return LINKR_DEBUGGER_WS_RX_PONG;
		}
		linkr_debugger_ws_rx_reset(assembly);
		return LINKR_DEBUGGER_WS_RX_CLOSE;
	}
	if (unreported_overflow) {
		assembly->discarding = true;
	}
	linkr_debugger_ws_rx_append(assembly, scratch, unreported_length);
	kind = frame_flags &
	       (LINKR_DEBUGGER_WS_FRAME_TEXT | LINKR_DEBUGGER_WS_FRAME_BINARY);
	if (kind == (LINKR_DEBUGGER_WS_FRAME_TEXT |
		     LINKR_DEBUGGER_WS_FRAME_BINARY)) {
		linkr_debugger_ws_rx_reset(assembly);
		return -EPROTO;
	}
	segment_length = unreported_length;

	if (assembly->frame_open) {
		if ((!unreported_overflow &&
		     remaining > UINT64_MAX - segment_length) ||
		    frame_flags != assembly->frame_flags ||
		    (!unreported_overflow &&
		     assembly->frame_remaining != segment_length + remaining)) {
			linkr_debugger_ws_rx_reset(assembly);
			return -EPROTO;
		}
	} else if (assembly->active) {
		/* A subsequent RFC 6455 data frame must be CONTINUE (type bits
		 * clear); FIN belongs to that continuation frame.
		 */
		if (kind != 0U) {
			linkr_debugger_ws_rx_reset(assembly);
			return -EPROTO;
		}
		assembly->frame_flags = frame_flags;
	} else {
		if (kind != LINKR_DEBUGGER_WS_FRAME_TEXT &&
		    kind != LINKR_DEBUGGER_WS_FRAME_BINARY) {
			linkr_debugger_ws_rx_reset(assembly);
			return -EPROTO;
		}
		assembly->active = true;
		assembly->message_kind = kind;
		assembly->frame_flags = frame_flags;
	}
	assembly->unreported_length = 0U;
	assembly->frame_remaining = remaining;
	assembly->frame_open = remaining != 0U;
	if (assembly->frame_open ||
	    (frame_flags & LINKR_DEBUGGER_WS_FRAME_FINAL) == 0U) {
		return LINKR_DEBUGGER_WS_RX_MORE;
	}
	if (assembly->discarding) {
		linkr_debugger_ws_rx_reset(assembly);
		return -EMSGSIZE;
	}

	*message = assembly->data;
	*message_length = assembly->length;
	result = assembly->message_kind == LINKR_DEBUGGER_WS_FRAME_BINARY ?
			 LINKR_DEBUGGER_WS_RX_BINARY : LINKR_DEBUGGER_WS_RX_TEXT;
	linkr_debugger_ws_rx_reset(assembly);
	return result;
}

typedef int (*linkr_debugger_ws_pong_sender_t)(
	void *context, const uint8_t *payload, size_t length);

static int linkr_debugger_ws_rx_client_step(
	struct linkr_debugger_ws_rx_assembly *assembly, uint8_t *scratch,
	size_t scratch_capacity, const uint8_t *data, size_t length,
	bool metadata_valid, uint32_t frame_flags, uint64_t remaining,
	linkr_debugger_ws_pong_sender_t pong_sender, void *pong_context,
	const uint8_t **message, size_t *message_length)
{
	int result = linkr_debugger_ws_rx_assembly_feed(
		assembly, scratch, scratch_capacity, data, length, metadata_valid,
		frame_flags, remaining, message, message_length);

	if (result == LINKR_DEBUGGER_WS_RX_PING) {
		int ret;

		if (pong_sender == NULL) {
			return -EINVAL;
		}
		ret = pong_sender(pong_context, *message, *message_length);
		return ret < 0 ? ret : LINKR_DEBUGGER_WS_RX_MORE;
	}
	if (result == LINKR_DEBUGGER_WS_RX_PONG) {
		return LINKR_DEBUGGER_WS_RX_MORE;
	}
	return result;
}

static uint64_t linkr_debugger_ws_serial_drop_delta(uint64_t previous,
						     uint64_t total)
{
	return total >= previous ? total - previous : total;
}

enum linkr_debugger_ws_stream_mode {
	LINKR_DEBUGGER_WS_MODE_IDLE = 0,
	LINKR_DEBUGGER_WS_MODE_LIVE_ADC,
	LINKR_DEBUGGER_WS_MODE_SERIAL_J4,
	LINKR_DEBUGGER_WS_MODE_SIGROK,
};

static int linkr_debugger_ws_subscribe_mode(
	enum linkr_debugger_ws_stream_mode current, const char *topic,
	enum linkr_debugger_ws_stream_mode *next)
{
	enum linkr_debugger_ws_stream_mode requested;

	if (topic == NULL || topic[0] == '\0' || strcmp(topic, "live") == 0) {
		requested = LINKR_DEBUGGER_WS_MODE_LIVE_ADC;
	} else if (strcmp(topic, "serial.j4") == 0) {
		requested = LINKR_DEBUGGER_WS_MODE_SERIAL_J4;
	} else {
		return -EINVAL;
	}
	if (current != LINKR_DEBUGGER_WS_MODE_IDLE && current != requested) {
		return -EBUSY;
	}
	if (next != NULL) {
		*next = requested;
	}
	return 0;
}

static int linkr_debugger_ws_binary_mode(
	enum linkr_debugger_ws_stream_mode current,
	enum linkr_debugger_ws_stream_mode *next)
{
	if (current == LINKR_DEBUGGER_WS_MODE_LIVE_ADC) {
		return -EBUSY;
	}
	if (next != NULL) {
		*next = current == LINKR_DEBUGGER_WS_MODE_IDLE ?
			       LINKR_DEBUGGER_WS_MODE_SIGROK : current;
	}
	return 0;
}

#define LINKR_DEBUGGER_WS_SIDECAR_COUNT 4U

struct linkr_debugger_ws_serial_signature {
	struct linkr_debugger_serial_config config;
	uint64_t generation;
	uint64_t active_event_id;
	uint64_t pause_dropped;
	uint64_t tx_canceled;
	uint64_t completion_overflow;
	uint64_t responder_generation;
	enum linkr_debugger_serial_state state;
	uint8_t tx_used_slots;
	/* -1 none, 0 CDC, 1..4 websocket slot + 1. */
	int8_t responder_id;
	bool dtr;
	bool rts;
	bool usb_configured;
	bool admission_frozen;
};

/* New serial/WS state deliberately lives in ordinary BSS. Keeping it out of
 * linkr_debugger_ws_client preserves the exact pre-capture linker contract.
 */
struct linkr_debugger_ws_client_sidecar {
	struct linkr_debugger_ws_rx_assembly rx_assembly;
	struct linkr_debugger_serial_sink_pending serial_pending;
	struct linkr_debugger_ws_serial_signature serial_signature;
	uint64_t serial_last_drops;
	enum linkr_debugger_ws_stream_mode stream_mode;
	bool serial_state_valid;
};

static struct linkr_debugger_ws_client_sidecar
	linkr_debugger_ws_client_sidecars[LINKR_DEBUGGER_WS_SIDECAR_COUNT];

static struct linkr_debugger_ws_client_sidecar *
linkr_debugger_ws_sidecar_at(uint8_t slot)
{
	return slot < LINKR_DEBUGGER_WS_SIDECAR_COUNT ?
		       &linkr_debugger_ws_client_sidecars[slot] : NULL;
}

static bool linkr_debugger_ws_sidecar_reset_slot(uint8_t slot)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar_at(slot);

	if (sidecar == NULL) {
		return false;
	}
	memset(sidecar, 0, sizeof(*sidecar));
	linkr_debugger_ws_rx_reset(&sidecar->rx_assembly);
	sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_IDLE;
	return true;
}

static int8_t linkr_debugger_ws_serial_responder_id(
	const struct linkr_debugger_serial_terminal_responder *responder)
{
	return !responder->valid ? -1 :
		responder->transport ==
			LINKR_DEBUGGER_SERIAL_TERMINAL_RESPONDER_CDC ? 0 :
			(int8_t)(responder->slot + 1);
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
static void linkr_debugger_ws_serial_signature_get(
	const struct linkr_debugger_serial_status *status,
	const struct linkr_debugger_serial_terminal_responder *responder,
	struct linkr_debugger_ws_serial_signature *signature)
{
	memset(signature, 0, sizeof(*signature));
	signature->config = status->current_config;
	signature->generation = status->generation;
	signature->active_event_id = status->active_event_id;
	signature->pause_dropped =
		status->runtime_counters.uart_rx_pause_dropped;
	signature->tx_canceled = status->tx_canceled;
	signature->completion_overflow =
		status->runtime_counters.completion_overflow;
	signature->responder_generation = status->cdc_responder_generation;
	signature->state = status->state;
	signature->tx_used_slots = status->tx_used_slots;
	signature->responder_id = linkr_debugger_ws_serial_responder_id(responder);
	signature->dtr = status->dtr;
	signature->rts = status->rts;
	signature->usb_configured = status->usb_configured;
	signature->admission_frozen = status->admission_frozen;
}
#endif

static size_t linkr_debugger_ws_json_string_size(const char *value)
{
	size_t size = 2U;

	if (value == NULL) {
		return size;
	}
	for (const unsigned char *cursor = (const unsigned char *)value;
	     *cursor != '\0'; cursor++) {
		switch (*cursor) {
		case '"':
		case '\\':
		case '\b':
		case '\f':
		case '\n':
		case '\r':
		case '\t':
			size += 2U;
			break;
		default:
			size += *cursor < 0x20U ? 6U : 1U;
			break;
		}
	}

	return size;
}

/* Exact upper bound for the compact batch encoder with valid low-four-bit
 * masks and the current descriptor metadata. Kept allocation-free so the
 * registered host test also exercises the production encoder at 18 and 19.
 */
static inline size_t linkr_debugger_ws_adc_batch_worst_case_size_from(
	const struct linkr_debugger_current_desc *channels,
	size_t channel_count,
	size_t current_count,
	size_t sample_count,
	const char *schema)
{
	size_t size = sizeof("{\"type\":\"telemetry-batch\",\"topic\":\"adc\",\"schema\":") - 1U;

	size += linkr_debugger_ws_json_string_size(schema);
	size += sizeof(",\"dropped_samples\":") - 1U + 10U;
	size += sizeof(",\"channels\":[") - 1U;
	for (size_t i = 0U; i < channel_count; i++) {
		const struct linkr_debugger_current_desc *channel = &channels[i];
		const char *kind = channel->kind == LINKR_DEBUGGER_ADC_KIND_CURRENT ?
			"current" : "voltage";
		const char *role = linkr_debugger_adc_role_name(channel->role);

		size += i > 0U ? 1U : 0U;
		size += sizeof("{\"name\":") - 1U +
			linkr_debugger_ws_json_string_size(channel->name);
		size += sizeof(",\"signal\":") - 1U +
			linkr_debugger_ws_json_string_size(channel->signal);
		size += sizeof(",\"kind\":") - 1U +
			linkr_debugger_ws_json_string_size(kind);
		size += sizeof(",\"unit\":") - 1U +
			linkr_debugger_ws_json_string_size(channel->unit);
		size += sizeof(",\"role\":") - 1U +
			linkr_debugger_ws_json_string_size(role);
		if (channel->note != NULL && channel->note[0] != '\0') {
			size += sizeof(",\"note\":") - 1U +
				linkr_debugger_ws_json_string_size(channel->note);
		}
		size += 1U;
	}
	size += sizeof("],\"samples\":[") - 1U;
	for (size_t i = 0U; i < sample_count; i++) {
		size += i > 0U ? 1U : 0U;
		size += sizeof("{\"sequence\":") - 1U + 20U;
		size += sizeof(",\"uptime_us\":") - 1U + 20U;
		size += sizeof(",\"power_enabled_mask\":") - 1U + 2U;
		size += sizeof(",\"voltage_valid_mask\":") - 1U + 2U;
		size += sizeof(",\"values\":[") - 1U + channel_count * 11U +
			(channel_count > 0U ? channel_count - 1U : 0U);
		size += sizeof("],\"voltages_uv\":[") - 1U + current_count * 11U +
			(current_count > 0U ? current_count - 1U : 0U);
		size += sizeof("]}") - 1U;
	}
	size += sizeof("]}") - 1U;

	return size;
}

static bool linkr_debugger_ws_adc_sample_rate_supported(int rate_hz)
{
	return rate_hz >= 1 &&
		(uint32_t)rate_hz <= LINKR_DEBUGGER_WS_ADC_MAX_SAMPLE_RATE_HZ;
}

static uint32_t linkr_debugger_ws_sampler_delay_us(int64_t deadline_us,
						   int64_t now_us)
{
	uint64_t delay_us;

	if (deadline_us <= now_us) {
		return 0U;
	}
	delay_us = (uint64_t)(deadline_us - now_us);
	return delay_us > UINT32_MAX ? UINT32_MAX : (uint32_t)delay_us;
}

static uint32_t linkr_debugger_ws_sampler_advance_deadline(
	int64_t *deadline_us, int64_t now_us, uint32_t period_us)
{
	uint64_t skipped_periods = 0U;
	int64_t next_deadline_us = *deadline_us + period_us;

	if (next_deadline_us <= now_us) {
		skipped_periods = (uint64_t)(now_us - next_deadline_us) / period_us + 1U;
		next_deadline_us += (int64_t)(skipped_periods * period_us);
	}
	*deadline_us = next_deadline_us;
	return skipped_periods > UINT32_MAX ? UINT32_MAX : (uint32_t)skipped_periods;
}

struct linkr_debugger_ws_gpio_layout_context {
	char *buf;
	size_t size;
	size_t *cursor;
};

static int linkr_debugger_ws_gpio_layout_write(void *context, const char *text,
					      size_t len)
{
	struct linkr_debugger_ws_gpio_layout_context *state = context;
	size_t remaining;

	if (state == NULL || state->buf == NULL || state->cursor == NULL ||
	    text == NULL || *state->cursor >= state->size) {
		return -ENOMEM;
	}
	remaining = state->size - *state->cursor;
	if (len >= remaining) {
		*state->cursor = state->size - 1U;
		state->buf[*state->cursor] = '\0';
		return -ENOMEM;
	}

	memcpy(state->buf + *state->cursor, text, len);
	*state->cursor += len;
	state->buf[*state->cursor] = '\0';
	return 0;
}

static int linkr_debugger_ws_gpio_layout_append_literal(
	struct linkr_debugger_ws_gpio_layout_context *context, const char *text)
{
	return linkr_debugger_ws_gpio_layout_write(context, text, strlen(text));
}

static int linkr_debugger_ws_gpio_layout_append_string(
	struct linkr_debugger_ws_gpio_layout_context *context, const char *value)
{
	if (value == NULL || !linkr_debugger_json_utf8_valid(value, strlen(value))) {
		return -EINVAL;
	}

	return linkr_debugger_json_append_string(
		context, linkr_debugger_ws_gpio_layout_write, value, strlen(value)) == 0 ?
		0 : -ENOMEM;
}

static int linkr_debugger_ws_append_gpio_layout_groups_from(
	char *buf, size_t size, size_t *cursor,
	const struct linkr_debugger_gpio_layout_group_desc *groups,
	size_t group_count)
{
	struct linkr_debugger_ws_gpio_layout_context context = {
		.buf = buf,
		.size = size,
		.cursor = cursor,
	};
	char order[4];
	int written;

	if (buf == NULL || cursor == NULL || size == 0U ||
	    (group_count > 0U && groups == NULL)) {
		return -EINVAL;
	}
	if (*cursor >= size) {
		return -ENOMEM;
	}
	for (size_t i = 0; i < group_count; i++) {
		if (groups[i].name == NULL || groups[i].edge == NULL ||
		    !linkr_debugger_json_utf8_valid(groups[i].name, strlen(groups[i].name)) ||
		    !linkr_debugger_json_utf8_valid(groups[i].edge, strlen(groups[i].edge))) {
			return -EINVAL;
		}
	}
	if (linkr_debugger_ws_gpio_layout_append_literal(&context, "[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < group_count; i++) {
		const struct linkr_debugger_gpio_layout_group_desc *group = &groups[i];

		written = snprintf(order, sizeof(order), "%u", (unsigned int)group->order);
		if (written < 0 || (size_t)written >= sizeof(order)) {
			return -EINVAL;
		}
		if ((i > 0U &&
		     linkr_debugger_ws_gpio_layout_append_literal(&context, ",") < 0) ||
		    linkr_debugger_ws_gpio_layout_append_literal(&context, "{\"name\":") < 0 ||
		    linkr_debugger_ws_gpio_layout_append_string(&context, group->name) < 0 ||
		    linkr_debugger_ws_gpio_layout_append_literal(&context, ",\"edge\":") < 0 ||
		    linkr_debugger_ws_gpio_layout_append_string(&context, group->edge) < 0 ||
		    linkr_debugger_ws_gpio_layout_append_literal(&context, ",\"order\":") < 0 ||
		    linkr_debugger_ws_gpio_layout_write(
			    &context, order, (size_t)written) < 0 ||
		    linkr_debugger_ws_gpio_layout_append_literal(&context, "}") < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_ws_gpio_layout_append_literal(&context, "]");
}

static int linkr_debugger_ws_append_safe_gpio_layout_from(
	char *buf, size_t size, size_t *cursor,
	const struct linkr_debugger_safe_gpio_desc *desc)
{
	struct linkr_debugger_ws_gpio_layout_context context = {
		.buf = buf,
		.size = size,
		.cursor = cursor,
	};
	char coordinates[48];
	int written;

	if (buf == NULL || cursor == NULL || desc == NULL || size == 0U) {
		return -EINVAL;
	}
	if (*cursor >= size) {
		return -ENOMEM;
	}
	if (desc->layout_group == NULL || desc->layout_group[0] == '\0') {
		return 0;
	}
	if (desc->layout_label == NULL ||
	    !linkr_debugger_json_utf8_valid(desc->layout_group,
					    strlen(desc->layout_group)) ||
	    !linkr_debugger_json_utf8_valid(desc->layout_label,
					    strlen(desc->layout_label))) {
		return -EINVAL;
	}
	written = snprintf(coordinates, sizeof(coordinates),
		",\"layoutRow\":%u,\"layoutColumn\":%u",
		(unsigned int)desc->layout_row, (unsigned int)desc->layout_column);
	if (written < 0 || (size_t)written >= sizeof(coordinates)) {
		return -EINVAL;
	}

	if (linkr_debugger_ws_gpio_layout_append_literal(&context,
						  ",\"layoutGroup\":") < 0 ||
	    linkr_debugger_ws_gpio_layout_append_string(&context,
						 desc->layout_group) < 0 ||
	    linkr_debugger_ws_gpio_layout_append_literal(&context,
						  ",\"layoutLabel\":") < 0 ||
	    linkr_debugger_ws_gpio_layout_append_string(&context,
						 desc->layout_label) < 0 ||
	    linkr_debugger_ws_gpio_layout_write(
		    &context, coordinates, (size_t)written) < 0) {
		return -ENOMEM;
	}

	return 0;
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST

#include "linkr_debugger_ws.h"
#include "linkr_debugger_ws_sampler_sync.h"

#include "linkr_debugger_control.h"
#include "linkr_debugger_config_summary.h"
#include "linkr_debugger_gpio_error.h"
#include "linkr_debugger_logic_analyzer.h"
#include "linkr_debugger_monitoring.h"
#include "linkr_debugger_sigrok_linkr.h"
#include "linkr_debugger_capture_arbiter.h"

#include <zephyr/data/json.h>
#include <zephyr/kernel.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/websocket.h>
#include <zephyr/posix/poll.h>
#include <zephyr/posix/sys/socket.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(linkr_debugger_ws, LOG_LEVEL_INF);

#define LINKR_DEBUGGER_WS_STACK_SIZE 4096
#define LINKR_DEBUGGER_WS_PRIORITY K_PRIO_PREEMPT(8)
/* Sampling at 250 Hz must not be preempted by the client thread while it
 * serializes and sends each 18-sample batch. The sampler sleeps to an absolute
 * deadline after every read, so priority 1 remains bounded. WIDE11/FAST8
 * capture uses the same producer priority but explicitly pauses telemetry.
 */
#define LINKR_DEBUGGER_ADC_SAMPLER_PRIORITY K_PRIO_PREEMPT(1)
#define LINKR_DEBUGGER_WS_IDLE_WAIT_MS 100
#define LINKR_DEBUGGER_WS_SIGROK_QDEPTH_LIMIT LINKR_DEBUGGER_SIGROK_LINKR_STREAM_QDEPTH_LIMIT
#define LINKR_DEBUGGER_WS_SIGROK_DRAIN_BATCH 16
#define LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_FRAMES 16U
#define LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE
#define LINKR_DEBUGGER_WS_SIGROK_QBYTES_LIMIT LINKR_DEBUGGER_CAPTURE_ARENA_SIGROK_WS_POOL_BYTES
#define LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS 1000
#define LINKR_DEBUGGER_WS_SIGROK_SEND_RATE_CAP 600
#define LINKR_DEBUGGER_WS_SIGROK_SEND_SLOW_US 5000U
#define LINKR_DEBUGGER_WS_SESSION_IDLE_TIMEOUT_MS 30000U
#define LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_COUNT \
	LINKR_DEBUGGER_SIGROK_LINKR_WS_DATA_SLOT_COUNT
#define LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES \
	LINKR_DEBUGGER_SIGROK_LINKR_WS_MAX_FRAME_BYTES
#define LINKR_DEBUGGER_WS_SIGROK_TERMINAL_SLOT_BYTES \
	(LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES + LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES)
#define LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT 2U
#define LINKR_DEBUGGER_WS_SIGROK_BURST_TERMINAL_SLOT_COUNT 1U
#define LINKR_DEBUGGER_WS_SIGROK_BURST_SLOT_WAIT_MS 1000U
#define LINKR_DEBUGGER_POWER_CAPTURE_CURRENT_CHANNELS \
	LINKR_DEBUGGER_CURRENT_SENSOR_COUNT
#define LINKR_DEBUGGER_WS_ADC_I2C_BUS_HZ 200000U
#define LINKR_DEBUGGER_WS_ADC_INA_REGISTER_READS_PER_SAMPLE 2U
#define LINKR_DEBUGGER_WS_ADC_I2C_CLOCKS_PER_REGISTER_READ 45U
#define LINKR_DEBUGGER_WS_ADC_I2C_BUDGET_PERCENT 50U
#define LINKR_DEBUGGER_WS_SIGROK_SLOW_SEND_LOG_LIMIT 4U
#define LINKR_DEBUGGER_WS_SERIAL_SEND_TIMEOUT_MS 20
#define LINKR_DEBUGGER_WS_SERIAL_DRAIN_FRAMES 4U

BUILD_ASSERT(LINKR_DEBUGGER_WS_FRAME_FINAL == WEBSOCKET_FLAG_FINAL &&
	     LINKR_DEBUGGER_WS_FRAME_TEXT == WEBSOCKET_FLAG_TEXT &&
	     LINKR_DEBUGGER_WS_FRAME_BINARY == WEBSOCKET_FLAG_BINARY &&
	     LINKR_DEBUGGER_WS_FRAME_CLOSE == WEBSOCKET_FLAG_CLOSE &&
	     LINKR_DEBUGGER_WS_FRAME_PING == WEBSOCKET_FLAG_PING &&
	     LINKR_DEBUGGER_WS_FRAME_PONG == WEBSOCKET_FLAG_PONG,
	     "WS assembly flags must match the pinned Zephyr websocket API");

BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_QDEPTH_LIMIT == 32,
	"Sigrok WS jitter buffer depth must match the measured HIL value");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_FRAMES == 16U,
	"Sigrok WS coalesce frame cap must remain at the measured HIL value");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES == LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
	"Sigrok WS coalesce byte cap must use the already allocated client tx buffer");
BUILD_ASSERT(LINKR_DEBUGGER_WS_ADC_FRAME_BUFFER_SIZE == LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
	"ADC frame budget must match the existing client tx buffer");
BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_NORMAL_BYTES <=
	LINKR_DEBUGGER_CAPTURE_ARENA_BURST_SOURCE_CANARY_OFFSET,
	"normal payloads must not overwrite the burst guard");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES <= LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
	"Sigrok WS coalesce cap must fit in the client tx buffer");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_COUNT + 1U <=
	LINKR_DEBUGGER_WS_SIGROK_QDEPTH_LIMIT, "reserve one terminal event");
BUILD_ASSERT(LINKR_DEBUGGER_SIGROK_LINKR_WS_TERMINAL_SLOT_COUNT == 1U,
	"Shared Sigrok pool must have exactly one terminal slot");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES ==
	(LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
	 LINKR_DEBUGGER_SIGROK_LINKR_DATA_META_BYTES + 4096U),
	"Sigrok WS DATA slot must fit one maximum packed protocol frame");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES <=
	LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES,
	"A maximum Sigrok WS DATA slot must be independently sendable by the coalescer");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SIGROK_TERMINAL_SLOT_BYTES <=
	LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES,
	"Sigrok WS terminal slot must be independently sendable by the coalescer");
BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_BURST_TX_SLOT_BYTES == 2068U,
	"Sigrok WS burst DATA slot capacity must stay 2068 bytes");
BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_BURST_TERMINAL_BYTES == 16U,
	"Sigrok WS burst terminal slot capacity must stay 16 bytes");

BUILD_ASSERT(LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE > LINKR_DEBUGGER_WS_MAX_BATCH_SIZE);
BUILD_ASSERT(LINKR_DEBUGGER_WS_TELEMETRY_ADC_CHANNELS == 8U,
	"WS telemetry must retain four current and four ADC voltage channels");
BUILD_ASSERT(LINKR_DEBUGGER_POWER_CAPTURE_CURRENT_CHANNELS == 4U,
	"power capture must retain four current channels");
/* Each INA sample reads current and voltage. A register-pointer write plus a
 * two-byte read consumes at least 45 I2C clocks. Keeping those eight reads
 * below 50% of the 200 kHz bus leaves margin for driver, ADC and scheduler
 * overhead; 250 Hz uses about 45% of the raw wire budget.
 */
BUILD_ASSERT(LINKR_DEBUGGER_WS_ADC_MAX_SAMPLE_RATE_HZ *
	LINKR_DEBUGGER_POWER_CAPTURE_CURRENT_CHANNELS *
	LINKR_DEBUGGER_WS_ADC_INA_REGISTER_READS_PER_SAMPLE *
	LINKR_DEBUGGER_WS_ADC_I2C_CLOCKS_PER_REGISTER_READ * 100U <=
	LINKR_DEBUGGER_WS_ADC_I2C_BUS_HZ * LINKR_DEBUGGER_WS_ADC_I2C_BUDGET_PERCENT,
	"WS ADC sample rate exceeds the budgeted INA I2C bus utilization");

struct linkr_debugger_ws_request {
	char type[16];
	char id[32];
	char command[16];
	char topic[32];
	char output[16];
	char mode[24];
	char state[8];
	char route[16];
	char gpio[64];
	char direction[8];
	char trigger[16];
	char edge[8];
	int value;
	int rate_hz;
	int threshold_ua;
	int pre_samples;
	int post_samples;
	int batch_size;
	bool subscribed;
	bool telemetry;
};

static const struct json_obj_descr linkr_debugger_ws_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, type, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, id, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, command, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, topic, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, output, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, mode, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, state, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, route, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, gpio, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, direction, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, trigger, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, edge, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, value, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, rate_hz, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, threshold_ua, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, pre_samples, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, post_samples, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, batch_size, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, subscribed, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_ws_request, telemetry, JSON_TOK_TRUE),
};

enum linkr_debugger_capture_state {
	LINKR_DEBUGGER_CAPTURE_IDLE,
	LINKR_DEBUGGER_CAPTURE_ARMED,
	LINKR_DEBUGGER_CAPTURE_TRIGGERED,
};

struct linkr_debugger_capture {
	enum linkr_debugger_capture_state state;
	char trigger[16];
	char source[64];
	char edge[8];
	int32_t threshold_ua;
	uint16_t rate_hz;
	int64_t next_sample_due_us;
	bool last_level;
	bool trigger_pending;
	bool trigger_notice_pending;
	uint32_t capture_id;
	uint64_t trigger_device_t_mono_us;
	uint64_t trigger_sample_sequence;
};

struct linkr_debugger_ws_client {
	uint8_t slot;
	uint32_t session_id;
	int ws_sock;
	bool active;
	bool connected;
	bool telemetry_enabled;
	int telemetry_rate_hz;
	uint8_t telemetry_batch_size;
	uint64_t next_sample_sequence;
	uint64_t telemetry_dropped_samples;
	int64_t next_sample_due_us;
	uint64_t sequence;
	int64_t session_created_ms;
	struct k_event events;
	struct k_mutex lock;
	uint8_t recv_buffer[LINKR_DEBUGGER_WS_RECV_BUFFER_SIZE];
	uint8_t tx_buffer[LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE];
	k_tid_t thread;
	struct k_thread thread_data;
	struct linkr_debugger_sigrok_linkr_session sigrok_session;
	bool sigrok_active;
	struct k_fifo sigrok_stream_fifo;
	atomic_t sigrok_stream_qdepth;
	atomic_t sigrok_stream_qbytes;
	atomic_t sigrok_stream_dropped;
	atomic_t sigrok_stream_stop_pending;
	atomic_t sigrok_stream_abort_pending;
	atomic_t sigrok_stream_deferred_wake_pending;
	struct k_work_delayable sigrok_stream_wake_work;
	struct k_spinlock sigrok_stream_metrics_lock;
	struct linkr_debugger_sigrok_linkr_ws_transport_metrics sigrok_stream_metrics;
	int64_t sigrok_rate_window_ms;
	int sigrok_rate_used;
	uint32_t sigrok_stream_slow_send_logs;
	uint32_t sigrok_stream_generation;
};

static struct linkr_debugger_ws_client_sidecar *
linkr_debugger_ws_sidecar(struct linkr_debugger_ws_client *client)
{
	__ASSERT_NO_MSG(client != NULL);
	__ASSERT_NO_MSG(client->slot < LINKR_DEBUGGER_WS_SIDECAR_COUNT);
	return &linkr_debugger_ws_client_sidecars[client->slot];
}

static int linkr_debugger_ws_send_json(struct linkr_debugger_ws_client *client,
				     const char *payload);
static int linkr_debugger_ws_send_json_timeout(struct linkr_debugger_ws_client *client,
					     const char *payload, int32_t timeout_ms);

#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */

static int linkr_debugger_ws_emit_error(struct linkr_debugger_ws_client *client,
				    const char *command,
				    const char *code,
				    const char *message)
{
	char *buf = (char *)client->tx_buffer;

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"error\",\"schema\":\"%s\",\"command\":\"%s\","
		 "\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
		 linkr_debugger_json_schema(), command, code, message);
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_handle_reboot(struct linkr_debugger_ws_client *client,
					  const char *id)
{
	char *buf = (char *)client->tx_buffer;
	int ret = linkr_debugger_reboot_schedule();

	if (ret == -EALREADY) {
		return linkr_debugger_ws_emit_error(client, "reboot", "reboot_pending",
						    "normal cold reboot already pending");
	}
	if (ret < 0) {
		return linkr_debugger_ws_emit_error(client, "reboot", "reboot_failed",
						    "failed to schedule normal cold reboot");
	}

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"result\",\"schema\":\"%s\",\"command\":\"reboot\","
		 "\"id\":\"%s\",\"ok\":true,\"status\":\"rebooting\",\"mode\":\"normal\","
		 "\"reboot_delay_ms\":%u,\"message\":\"normal cold reboot (not BOOTSEL)\"}",
		 linkr_debugger_json_schema(), id != NULL ? id : "",
		 LINKR_DEBUGGER_REBOOT_DELAY_MS);
	/* Send the acknowledgement within the deferred reboot's 250 ms window. */
	return linkr_debugger_ws_send_json_timeout(client, buf,
						 LINKR_DEBUGGER_REBOOT_DELAY_MS / 2U);
}

struct linkr_debugger_ws_adc_sample {
	struct linkr_debugger_current_sample readings[LINKR_DEBUGGER_WS_TELEMETRY_ADC_CHANNELS];
	uint64_t sequence;
	int64_t uptime_us;
	int source_rate_hz;
	uint32_t source_dropped_before;
};

struct linkr_debugger_ws_sampler_workspace {
	struct linkr_debugger_current_sample
		readings[LINKR_DEBUGGER_WS_SAMPLER_READ_BATCH_SIZE]
			[LINKR_DEBUGGER_WS_TELEMETRY_ADC_CHANNELS];
	int64_t timestamps_us[LINKR_DEBUGGER_WS_SAMPLER_READ_BATCH_SIZE];
	struct linkr_debugger_ws_adc_sample ingest_sample;
};

BUILD_ASSERT(sizeof(struct linkr_debugger_ws_adc_sample) == 248U,
	"eight-channel WS ADC sample size changed");
BUILD_ASSERT(LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE *
	     sizeof(struct linkr_debugger_ws_adc_sample) <=
	     LINKR_DEBUGGER_CAPTURE_ARENA_WS_SAMPLE_RING_BYTES,
	"173 WS ADC samples must fit the fixed arena slice");
BUILD_ASSERT((LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE + 1U) *
	     sizeof(struct linkr_debugger_ws_adc_sample) >
	     LINKR_DEBUGGER_CAPTURE_ARENA_WS_SAMPLE_RING_BYTES,
	"the fixed arena slice must not fit a 174th WS ADC sample");
BUILD_ASSERT(sizeof(struct linkr_debugger_ws_sampler_workspace) == 480U,
	"single-sample WS ADC workspace size changed");

#define linkr_debugger_ws_sample_ring \
	((struct linkr_debugger_ws_adc_sample *)linkr_debugger_capture_arena_ws_sample_ring())

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
struct linkr_debugger_ws_client_thread_arg {
	struct linkr_debugger_ws_client *client;
	int ws_sock;
	uint32_t session_id;
};

static struct linkr_debugger_ws_client linkr_debugger_ws_clients[LINKR_DEBUGGER_WS_MAX_CLIENTS]
	Z_GENERIC_SECTION(.bss.pre_capture.ws_clients);
BUILD_ASSERT(LINKR_DEBUGGER_WS_MAX_CLIENTS == LINKR_DEBUGGER_WS_SIDECAR_COUNT,
	"every WS client slot must have exactly one sidecar");
BUILD_ASSERT(sizeof(struct linkr_debugger_ws_client_sidecar) == 1096U,
	"WS serial sidecar ARM layout changed");
BUILD_ASSERT(sizeof(linkr_debugger_ws_client_sidecars) == 4384U,
	"four WS serial sidecars must occupy exactly 4384 bytes");
BUILD_ASSERT(sizeof(linkr_debugger_ws_clients) == 28768U);
static struct linkr_debugger_ws_client_thread_arg linkr_debugger_ws_thread_args[LINKR_DEBUGGER_WS_MAX_CLIENTS];
static K_THREAD_STACK_ARRAY_DEFINE(linkr_debugger_ws_stacks, LINKR_DEBUGGER_WS_MAX_CLIENTS,
	LINKR_DEBUGGER_WS_STACK_SIZE);
static struct k_mutex linkr_debugger_ws_clients_lock;
static struct k_mutex linkr_debugger_capture_lock;
static uint32_t linkr_debugger_ws_next_session_id = 1U;
#define LINKR_DEBUGGER_POWER_CAPTURE \
	(*((struct linkr_debugger_capture *)linkr_debugger_capture_arena_power_capture()))
static uint32_t linkr_debugger_capture_owner_session_id;
static uint32_t linkr_debugger_next_capture_id = 1U;

static struct linkr_debugger_ws_sampler_workspace linkr_debugger_ws_sampler_workspace;
static struct k_mutex linkr_debugger_ws_sample_ring_lock;
static struct k_event linkr_debugger_ws_sampler_events;
static struct k_sem linkr_debugger_ws_sampler_pause_ack;
static bool linkr_debugger_ws_sampler_pause_requested;
static bool linkr_debugger_ws_sigrok_telemetry_pause_requested;
static bool linkr_debugger_ws_arena_quiesced;
static struct linkr_debugger_ws_sampler_sync linkr_debugger_ws_sampler_sync;
static uint64_t linkr_debugger_ws_latest_sample_sequence;
static K_THREAD_STACK_DEFINE(linkr_debugger_adc_sampler_stack, 2048);
static struct k_thread linkr_debugger_adc_sampler_thread_data;

BUILD_ASSERT(sizeof(struct linkr_debugger_capture) == 136U,
	"host-stream-v1 power capture ARM state must occupy exactly 136 bytes");
BUILD_ASSERT(sizeof(struct linkr_debugger_capture) ==
	LINKR_DEBUGGER_CAPTURE_ARENA_POWER_CAPTURE_BYTES,
	"power capture arena slice size mismatch");
BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_POWER_CAPTURE_OFFSET %
	_Alignof(struct linkr_debugger_capture) == 0U,
	"power capture arena slice must retain its ARM alignment");

enum {
	LINKR_DEBUGGER_WS_EVENT_STATE = BIT(0),
	LINKR_DEBUGGER_WS_EVENT_SAMPLE = BIT(1),
	LINKR_DEBUGGER_WS_EVENT_STREAM_DATA = BIT(2),
	LINKR_DEBUGGER_WS_EVENT_SERIAL = BIT(3),
};

enum {
	LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG = BIT(0),
	LINKR_DEBUGGER_WS_SAMPLER_EVENT_RESUME = BIT(1),
};

static void sigrok_ws_release_capture_if_held(struct linkr_debugger_ws_client *client);
static void sigrok_ws_stream_cancel_deferred_wake(struct linkr_debugger_ws_client *client);
static void sigrok_ws_stream_cancel_deferred_wake_sync(struct linkr_debugger_ws_client *client);
static void sigrok_ws_stream_reset_queue(struct linkr_debugger_ws_client *client);
static int linkr_debugger_ws_capture_arena_quiesce(int32_t timeout_ms, void *user_data);
static void linkr_debugger_ws_capture_arena_resume(void *user_data);

static int linkr_debugger_ws_send_json_timeout(struct linkr_debugger_ws_client *client,
					       const char *payload, int32_t timeout_ms)
{
	int ret;

	ret = websocket_send_msg(client->ws_sock, (const uint8_t *)payload,
				 strlen(payload), WEBSOCKET_OPCODE_DATA_TEXT,
				 false, true, timeout_ms);
	if (ret < 0) {
		LOG_ERR("websocket_send_msg failed: %d", ret);
		client->telemetry_enabled = false;
	}

	return ret;
}

static int linkr_debugger_ws_send_json(struct linkr_debugger_ws_client *client, const char *payload)
{
	return linkr_debugger_ws_send_json_timeout(client, payload, SYS_FOREVER_MS);
}

static int linkr_debugger_ws_send_pong(void *context, const uint8_t *payload,
				       size_t length)
{
	struct linkr_debugger_ws_client *client = context;
	int ret = websocket_send_msg(
		client->ws_sock, payload, length, WEBSOCKET_OPCODE_PONG, false,
		true, LINKR_DEBUGGER_WS_SERIAL_SEND_TIMEOUT_MS);

	if (ret < 0) {
		LOG_ERR("websocket PONG send failed: %d", ret);
		return ret;
	}
	if ((size_t)ret != length) {
		LOG_ERR("websocket PONG short send: %d/%u", ret,
			(unsigned int)length);
		return -EIO;
	}
	return 0;
}

static struct linkr_debugger_ws_client *linkr_debugger_ws_client_allocate(void)
{
	struct linkr_debugger_ws_client *client = NULL;

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		if (!linkr_debugger_ws_clients[i].active && linkr_debugger_ws_clients[i].thread == NULL) {
			client = &linkr_debugger_ws_clients[i];
			(void)linkr_debugger_ws_sidecar_reset_slot(client->slot);
			client->active = true;
			client->connected = false;
			client->session_id = linkr_debugger_ws_next_session_id++;
			if (client->session_id == 0U) {
				client->session_id = linkr_debugger_ws_next_session_id++;
			}
			client->session_created_ms = k_uptime_get();
			break;
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	return client;
}

static void linkr_debugger_ws_client_reset(struct linkr_debugger_ws_client *client)
{
	(void)linkr_debugger_ws_sidecar_reset_slot(client->slot);
	client->session_id = 0U;
	client->ws_sock = -1;
	client->connected = false;
	client->telemetry_enabled = false;
	client->telemetry_rate_hz = 10;
	client->telemetry_batch_size = 1U;
	client->next_sample_sequence = 0U;
	client->telemetry_dropped_samples = 0U;
	client->next_sample_due_us = 0;
	client->sequence = 1U;
	client->session_created_ms = 0;
	client->thread = NULL;
}

static void linkr_debugger_ws_client_release(struct linkr_debugger_ws_client *client, uint32_t session_id)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	if (client->session_id != session_id) {
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		return;
	}
	client->active = false;
	k_event_clear(&client->events, UINT32_MAX);
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	sigrok_ws_release_capture_if_held(client);
	sigrok_ws_stream_reset_queue(client);
	if (sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
		(void)linkr_debugger_serial_net_ws_detach(client->slot);
	}

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	if (client->session_id == session_id) {
		linkr_debugger_ws_client_reset(client);
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id == session_id) {
		memset(&LINKR_DEBUGGER_POWER_CAPTURE, 0, sizeof(LINKR_DEBUGGER_POWER_CAPTURE));
		linkr_debugger_capture_owner_session_id = 0U;
	}
	k_mutex_unlock(&linkr_debugger_capture_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
}

static struct linkr_debugger_ws_client *linkr_debugger_ws_client_find_by_session_id(uint32_t session_id)
{
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		if (linkr_debugger_ws_clients[i].active && linkr_debugger_ws_clients[i].session_id == session_id) {
			return &linkr_debugger_ws_clients[i];
		}
	}

	return NULL;
}

static struct linkr_debugger_ws_client *linkr_debugger_ws_client_find_by_slot(uint8_t slot)
{
	if (slot >= ARRAY_SIZE(linkr_debugger_ws_clients)) {
		return NULL;
	}

	if (!linkr_debugger_ws_clients[slot].active) {
		return NULL;
	}

	return &linkr_debugger_ws_clients[slot];
}

static void linkr_debugger_ws_session_reap_expired(void)
{
	int64_t now = k_uptime_get();

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		struct linkr_debugger_ws_client *client = &linkr_debugger_ws_clients[i];

		if (!client->active || client->connected) {
			continue;
		}

		if (client->thread == NULL &&
		    (now - client->session_created_ms) >= LINKR_DEBUGGER_WS_SESSION_IDLE_TIMEOUT_MS) {
			sigrok_ws_stream_reset_queue(client);
			client->active = false;
			linkr_debugger_ws_client_reset(client);
			k_event_clear(&client->events, UINT32_MAX);
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
}

static void linkr_debugger_ws_publish(uint32_t event_mask)
{
	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		if (linkr_debugger_ws_clients[i].active) {
			k_event_post(&linkr_debugger_ws_clients[i].events, event_mask);
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
}

#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */

static int linkr_debugger_ws_append(char *buf, size_t size, size_t *cursor, const char *fmt, ...)
{
	va_list args;
	int ret;

	if (*cursor >= size) {
		return -ENOMEM;
	}

	va_start(args, fmt);
	ret = vsnprintk(buf + *cursor, size - *cursor, fmt, args);
	va_end(args);
	if (ret < 0) {
		return ret;
	}
	if ((size_t)ret >= size - *cursor) {
		*cursor = size - 1U;
		return -ENOMEM;
	}

	*cursor += (size_t)ret;
	return 0;
}

struct linkr_debugger_ws_string_context {
	char *buf;
	size_t size;
	size_t *cursor;
};

static int linkr_debugger_ws_write(void *context, const char *text, size_t len)
{
	struct linkr_debugger_ws_string_context *state = context;

	return linkr_debugger_ws_append(state->buf, state->size, state->cursor,
					"%.*s", (int)len, text);
}

static int linkr_debugger_ws_append_json_string(char *buf, size_t size, size_t *cursor,
						const char *value)
{
	struct linkr_debugger_ws_string_context context = {
		.buf = buf, .size = size, .cursor = cursor,
	};

	return linkr_debugger_json_append_string(
		&context, linkr_debugger_ws_write,
		value != NULL ? value : "", value != NULL ? strlen(value) : 0U);
}

static bool linkr_debugger_ws_is_terminal_responder(
	const struct linkr_debugger_serial_terminal_responder *responder,
	uint8_t slot)
{
	return responder->valid &&
	       responder->transport ==
		       LINKR_DEBUGGER_SERIAL_TERMINAL_RESPONDER_WEBSOCKET &&
	       responder->slot == (int8_t)slot;
}

static struct linkr_debugger_serial_terminal_responder
linkr_debugger_ws_effective_terminal_responder(
	const struct linkr_debugger_serial_status *serial,
	const struct linkr_debugger_serial_terminal_responder *network)
{
	if (serial->dtr) {
		return (struct linkr_debugger_serial_terminal_responder){
			.valid = true,
			.transport = LINKR_DEBUGGER_SERIAL_TERMINAL_RESPONDER_CDC,
			.slot = 0,
		};
	}
	return *network;
}

static int linkr_debugger_ws_append_terminal_responder(
	char *buf, size_t size, size_t *cursor,
	const struct linkr_debugger_serial_terminal_responder *responder,
	uint8_t slot)
{
	if (linkr_debugger_ws_append(buf, size, cursor, "\"responder\":") < 0) {
		return -ENOMEM;
	}
	if (responder->valid) {
		const char *transport =
			responder->transport ==
					LINKR_DEBUGGER_SERIAL_TERMINAL_RESPONDER_CDC ?
				"cdc" : "websocket";

		if (linkr_debugger_ws_append(
			    buf, size, cursor,
			    "{\"transport\":\"%s\",\"slot\":%d}", transport,
			    (int)responder->slot) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_ws_append(buf, size, cursor, "null") < 0) {
		return -ENOMEM;
	}
	return linkr_debugger_ws_append(
		buf, size, cursor, ",\"terminal_responder\":%s",
		linkr_debugger_ws_is_terminal_responder(responder, slot) ?
			"true" : "false");
}

typedef int (*linkr_debugger_ws_serial_guard_step_t)(void *context);

/* Production and host tests share this exact read-to-send ordering seam. */
static int linkr_debugger_ws_serial_post_read_guard(
	linkr_debugger_ws_serial_guard_step_t refresh,
	linkr_debugger_ws_serial_guard_step_t validate, void *context)
{
	for (size_t pass = 0U; pass < 3U; ++pass) {
		int ret = refresh(context);

		if (ret < 0) {
			return ret;
		}
		ret = validate(context);
		if (ret < 0) {
			return ret;
		}
	}
	return 0;
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
static const char *linkr_debugger_ws_serial_state_name(
	enum linkr_debugger_serial_state state)
{
	switch (state) {
	case LINKR_DEBUGGER_SERIAL_READY:
		return "ready";
	case LINKR_DEBUGGER_SERIAL_RECONFIG:
		return "reconfig";
	case LINKR_DEBUGGER_SERIAL_PAUSED:
		return "paused";
	case LINKR_DEBUGGER_SERIAL_FAULTED:
	default:
		return "faulted";
	}
}

static const char *linkr_debugger_ws_serial_parity_name(
	enum linkr_debugger_serial_parity parity)
{
	switch (parity) {
	case LINKR_DEBUGGER_SERIAL_PARITY_ODD:
		return "odd";
	case LINKR_DEBUGGER_SERIAL_PARITY_EVEN:
		return "even";
	case LINKR_DEBUGGER_SERIAL_PARITY_NONE:
	default:
		return "none";
	}
}

static int linkr_debugger_ws_emit_serial_state(
	struct linkr_debugger_ws_client *client,
	const struct linkr_debugger_serial_status *status,
	const struct linkr_debugger_serial_terminal_responder *responder)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);
	char *buf = (char *)client->tx_buffer;
	size_t cursor = 0U;

	if (linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    "{\"type\":\"serial_state\",\"topic\":\"serial.j4\","
		    "\"schema\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    linkr_debugger_json_schema()) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"state\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    linkr_debugger_ws_serial_state_name(status->state)) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"generation\":%llu,\"line_coding\":{"
		    "\"baud\":%u,\"data_bits\":%u,\"parity\":",
		    (unsigned long long)status->generation,
		    (unsigned int)status->current_config.baud,
		    (unsigned int)status->current_config.data_bits) < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    linkr_debugger_ws_serial_parity_name(
			    status->current_config.parity)) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"stop_bits\":%u,\"flow_control\":\"none\"},"
		    "\"dtr\":%s,\"rts\":%s,\"usb_configured\":%s,",
		    (unsigned int)status->current_config.stop_bits,
		    status->dtr ? "true" : "false",
		    status->rts ? "true" : "false",
		    status->usb_configured ? "true" : "false") < 0) {
		return -ENOMEM;
	}
	if (linkr_debugger_ws_append_terminal_responder(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, responder,
		    client->slot) < 0) {
		return -ENOMEM;
	}
	if (linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"responder_generation\":%llu,"
		    "\"queue\":{\"used\":%u,\"capacity\":%u,"
		    "\"active_event_id\":%llu,\"admission_frozen\":%s},"
		    "\"counters\":{\"pause_dropped\":%llu,"
		    "\"tx_canceled\":%llu,\"completion_overflow\":%llu}}",
		    (unsigned long long)status->cdc_responder_generation,
		    (unsigned int)status->tx_used_slots,
		    (unsigned int)LINKR_DEBUGGER_SERIAL_TX_SLOT_COUNT,
		    (unsigned long long)status->active_event_id,
		    status->admission_frozen ? "true" : "false",
		    (unsigned long long)
			    status->runtime_counters.uart_rx_pause_dropped,
		    (unsigned long long)status->tx_canceled,
		    (unsigned long long)
			    status->runtime_counters.completion_overflow) < 0) {
		return -ENOMEM;
	}
	linkr_debugger_ws_serial_signature_get(status, responder,
					       &sidecar->serial_signature);
	sidecar->serial_state_valid = true;
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_emit_serial_write_accepted(
	struct linkr_debugger_ws_client *client, uint64_t event_id,
	size_t length)
{
	char *buf = (char *)client->tx_buffer;

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"serial_write_accepted\","
		 "\"topic\":\"serial.j4\",\"event_id\":%llu,"
		 "\"bytes\":%u}",
		 (unsigned long long)event_id, (unsigned int)length);
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_emit_serial_write_complete(
	struct linkr_debugger_ws_client *client,
	const struct linkr_debugger_serial_completion *completion)
{
	char *buf = (char *)client->tx_buffer;

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"serial_write_complete\","
		 "\"topic\":\"serial.j4\",\"event_id\":%llu,"
		 "\"disposition\":\"%s\"}",
		 (unsigned long long)completion->event_id,
		 completion->disposition == LINKR_DEBUGGER_SERIAL_COMPLETED ?
			 "completed" : "canceled");
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_emit_serial_overrun(
	struct linkr_debugger_ws_client *client, uint64_t drops)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);
	char *buf = (char *)client->tx_buffer;
	uint64_t delta = linkr_debugger_ws_serial_drop_delta(
		sidecar->serial_last_drops, drops);

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"serial_overrun\",\"topic\":\"serial.j4\","
		 "\"dropped_bytes\":%llu,\"total_dropped_bytes\":%llu}",
		 (unsigned long long)delta, (unsigned long long)drops);
	sidecar->serial_last_drops = drops;
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_serial_refresh_state(
	struct linkr_debugger_ws_client *client,
	struct linkr_debugger_ws_client_sidecar *sidecar,
	struct linkr_debugger_serial_status *serial_status,
	struct linkr_debugger_serial_net_status *net_status)
{
	struct linkr_debugger_serial_terminal_responder responder;
	struct linkr_debugger_ws_serial_signature signature;
	int ret;

	ret = linkr_debugger_serial_status_snapshot(serial_status);
	if (ret < 0) {
		return ret;
	}
	ret = linkr_debugger_serial_net_responder_sync(serial_status);
	if (ret < 0) {
		return ret;
	}
	ret = linkr_debugger_serial_net_status_snapshot(net_status);
	if (ret < 0) {
		return ret;
	}
	responder = linkr_debugger_ws_effective_terminal_responder(
		serial_status, &net_status->terminal_responder);
	linkr_debugger_ws_serial_signature_get(
		serial_status, &responder, &signature);
	if (!sidecar->serial_state_valid ||
	    memcmp(&sidecar->serial_signature, &signature,
		   sizeof(signature)) != 0) {
		return linkr_debugger_ws_emit_serial_state(
			client, serial_status, &responder);
	}
	return 0;
}

struct linkr_debugger_ws_serial_guard_context {
	struct linkr_debugger_ws_client *client;
	struct linkr_debugger_ws_client_sidecar *sidecar;
	struct linkr_debugger_serial_status *serial_status;
	struct linkr_debugger_serial_net_status *net_status;
};

static int linkr_debugger_ws_serial_guard_refresh(void *context)
{
	struct linkr_debugger_ws_serial_guard_context *guard = context;

	return linkr_debugger_ws_serial_refresh_state(
		guard->client, guard->sidecar, guard->serial_status,
		guard->net_status);
}

static int linkr_debugger_ws_serial_guard_validate(void *context)
{
	struct linkr_debugger_ws_serial_guard_context *guard = context;

	return linkr_debugger_serial_net_ws_pending_validate(
		guard->client->slot, &guard->sidecar->serial_pending);
}

static int linkr_debugger_ws_serial_drain(
	struct linkr_debugger_ws_client *client)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);
	struct linkr_debugger_serial_net_status net_status;
	struct linkr_debugger_serial_status serial_status;
	struct linkr_debugger_serial_completion completion;
	struct linkr_debugger_ws_serial_guard_context guard = {
		.client = client,
		.sidecar = sidecar,
		.serial_status = &serial_status,
		.net_status = &net_status,
	};
	const uint8_t *data;
	size_t length;
	int ret;

	while (linkr_debugger_serial_net_ws_completion_poll(
		       client->slot, &completion) == 0) {
		ret = linkr_debugger_ws_emit_serial_write_complete(client,
							 &completion);
		if (ret < 0) {
			return ret;
		}
	}
	ret = linkr_debugger_ws_serial_refresh_state(
		client, sidecar, &serial_status, &net_status);
	if (ret < 0) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "unavailable", "J4 serial is unavailable");
	}
	if (serial_status.state != LINKR_DEBUGGER_SERIAL_READY) {
		return 0;
	}
	if (net_status.ws[client->slot].inferred_rx_drops !=
		    sidecar->serial_last_drops) {
		ret = linkr_debugger_ws_emit_serial_overrun(
			client,
			net_status.ws[client->slot].inferred_rx_drops);
		if (ret < 0) {
			return ret;
		}
	}

	for (size_t frame = 0U; frame < LINKR_DEBUGGER_WS_SERIAL_DRAIN_FRAMES;
	     ++frame) {
		bool pending_valid = false;

		for (size_t attempt = 0U; attempt < 2U; ++attempt) {
			ret = linkr_debugger_serial_net_ws_read(
				client->slot, &sidecar->serial_pending,
				LINKR_DEBUGGER_SERIAL_TX_MESSAGE_MAX, &data,
				&length);
			if (ret == -EAGAIN) {
				return 0;
			}
			if (ret < 0) {
				return ret;
			}
			if (length == 0U) {
				return 0;
			}

			/* DTR/responder state is emitted before any bytes fetched by
			 * this iteration. Promotion rearms one sink; epoch validation
			 * discards an already-copied pre-promotion query.
			 */
			ret = linkr_debugger_ws_serial_post_read_guard(
				linkr_debugger_ws_serial_guard_refresh,
				linkr_debugger_ws_serial_guard_validate, &guard);
			if (ret == -ESTALE) {
				continue;
			}
			if (ret < 0) {
				return ret;
			}
			if (serial_status.state != LINKR_DEBUGGER_SERIAL_READY) {
				return 0;
			}
			pending_valid = true;
			break;
		}
		if (!pending_valid) {
			k_event_post(&client->events,
				     LINKR_DEBUGGER_WS_EVENT_SERIAL);
			return 0;
		}
		ret = websocket_send_msg(
			client->ws_sock, data, length, WEBSOCKET_OPCODE_DATA_BINARY,
			false, true, LINKR_DEBUGGER_WS_SERIAL_SEND_TIMEOUT_MS);
		if (ret == -EAGAIN) {
			k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_SERIAL);
			return 0;
		}
		if (ret < 0) {
			return ret;
		}
		ret = linkr_debugger_serial_net_ws_consume(
			client->slot, &sidecar->serial_pending, length);
		if (ret < 0) {
			return ret;
		}
	}
	k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_SERIAL);
	return 0;
}
#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */

static int linkr_debugger_ws_append_adc_note(
	char *buf, size_t size, size_t *cursor,
	const struct linkr_debugger_current_desc *adc)
{
	if (adc->note == NULL || adc->note[0] == '\0') {
		return 0;
	}
	if (linkr_debugger_ws_append(buf, size, cursor, ",\"note\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor, adc->note) < 0) {
		return -ENOMEM;
	}

	return 0;
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
static int linkr_debugger_ws_append_availability(char *buf, size_t size, size_t *cursor,
					    bool available, const char *reason)
{
	if (linkr_debugger_ws_append(buf, size, cursor,
				    "{\"available\":%s,\"reason\":",
				    available ? "true" : "false") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_ws_append_json_string(buf, size, cursor, reason);
}

static int linkr_debugger_ws_append_board_monitoring(char *buf, size_t size, size_t *cursor)
{
	struct linkr_debugger_monitoring_snapshot snapshot;

	linkr_debugger_monitoring_snapshot_get(&snapshot);

	if (linkr_debugger_ws_append(buf, size, cursor, "\"board_monitoring\":{\"temperature\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor, snapshot.temperature.available,
					      snapshot.temperature.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.temperature.available) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"source\":") < 0 ||
		    linkr_debugger_ws_append_json_string(buf, size, cursor,
						  snapshot.temperature.source) < 0 ||
		    linkr_debugger_ws_append(buf, size, cursor,
					     ",\"celsius\":{\"val1\":%d,\"val2\":%d}}",
					     snapshot.temperature.celsius_val1,
					     snapshot.temperature.celsius_val2) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.temperature.error != 0) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"error\":%d}",
					     snapshot.temperature.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_ws_append(buf, size, cursor, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, size, cursor, ",\"heap\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor, snapshot.heap.available,
					      snapshot.heap.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.heap.available) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"source\":") < 0 ||
		    linkr_debugger_ws_append_json_string(buf, size, cursor, snapshot.heap.source) < 0 ||
		    linkr_debugger_ws_append(buf, size, cursor,
					     ",\"free_bytes\":%u,\"allocated_bytes\":%u,"
					     "\"max_allocated_bytes\":%u,\"total_bytes\":%u}",
					     (unsigned int)snapshot.heap.free_bytes,
					     (unsigned int)snapshot.heap.allocated_bytes,
					     (unsigned int)snapshot.heap.max_allocated_bytes,
					     (unsigned int)snapshot.heap.total_bytes) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.heap.error != 0) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"error\":%d}", snapshot.heap.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_ws_append(buf, size, cursor, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, size, cursor, ",\"memory\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor, snapshot.memory.available,
					      snapshot.memory.reason) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"source\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor, snapshot.memory.source) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"coverage\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor, snapshot.memory.coverage) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.pressure_pct_x100) < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.limiting_component) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor, snapshot.memory.limiting_name) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor,
				     ",\"system_heap_pressure_pct_x100\":%u,"
				     "\"physical\":{\"total_bytes\":%u,\"image_reserved_bytes\":%u,"
				     "\"reserved_pct_x100\":%u},"
				     "\"stacks\":{\"thread_count\":%u,\"measured_count\":%u,"
				     "\"error_count\":%u,\"total_bytes\":%u,"
				     "\"used_high_water_bytes\":%u,\"max_pressure_pct_x100\":%u,"
				     "\"max_pressure_thread\":",
				     (unsigned int)snapshot.memory.system_heap_pressure_pct_x100,
				     (unsigned int)snapshot.memory.physical.total_bytes,
				     (unsigned int)snapshot.memory.physical.image_reserved_bytes,
				     (unsigned int)snapshot.memory.physical.reserved_pct_x100,
				     (unsigned int)snapshot.memory.stacks.thread_count,
				     (unsigned int)snapshot.memory.stacks.measured_count,
				     (unsigned int)snapshot.memory.stacks.error_count,
				     (unsigned int)snapshot.memory.stacks.total_bytes,
				     (unsigned int)snapshot.memory.stacks.used_high_water_bytes,
				     (unsigned int)snapshot.memory.stacks.max_pressure_pct_x100) < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.stacks.max_pressure_thread) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, "},\"current_pressure\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor,
					       snapshot.memory.current_pressure.available,
					       snapshot.memory.current_pressure.reason) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"coverage\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.current_pressure.coverage) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.current_pressure.pressure_pct_x100) < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.current_pressure.limiting_component) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.current_pressure.limiting_name) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"tie_count\":%u},\"peak_pressure\":",
				     (unsigned int)snapshot.memory.current_pressure.tie_count) < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor,
					       snapshot.memory.peak_pressure.available,
					       snapshot.memory.peak_pressure.reason) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"coverage\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.peak_pressure.coverage) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.peak_pressure.pressure_pct_x100) < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.peak_pressure.limiting_component) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor,
					  snapshot.memory.peak_pressure.limiting_name) < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, ",\"tie_count\":%u,\"since\":",
				     (unsigned int)snapshot.memory.peak_pressure.tie_count) < 0 ||
	    linkr_debugger_ws_append_json_string(buf, size, cursor, "boot") < 0 ||
	    linkr_debugger_ws_append(buf, size, cursor, "}}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, size, cursor, ",\"runtime\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor, snapshot.runtime.available,
					      snapshot.runtime.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.runtime.available) {
		if (linkr_debugger_ws_append(buf, size, cursor,
					     ",\"uptime_ms\":%lld,\"uptime_seconds\":%llu}",
					     (long long)snapshot.runtime.uptime_ms,
					     (unsigned long long)snapshot.runtime.uptime_seconds) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.runtime.error != 0) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"error\":%d}", snapshot.runtime.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_ws_append(buf, size, cursor, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, size, cursor, ",\"cpu\":") < 0 ||
	    linkr_debugger_ws_append_availability(buf, size, cursor, snapshot.cpu.available,
					      snapshot.cpu.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.cpu.available) {
		if (linkr_debugger_ws_append(buf, size, cursor,
					     ",\"active_pct_x100\":%u,\"window_ms\":%u,"
					     "\"busy_cycles_delta\":%llu,\"total_cycles_delta\":%llu}",
					     (unsigned int)snapshot.cpu.active_pct_x100,
					     (unsigned int)snapshot.cpu.window_ms,
					     snapshot.cpu.busy_cycles_delta,
					     snapshot.cpu.total_cycles_delta) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.cpu.error != 0) {
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"error\":%d}", snapshot.cpu.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_ws_append(buf, size, cursor, "}") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_ws_append(buf, size, cursor, "}");
}

static int linkr_debugger_ws_append_safe_gpios(char *buf, size_t size, size_t *cursor)
{
	char name[LINKR_DEBUGGER_GPIO_NAME_BUFSZ];
	int value;
	int ret;

	for (size_t i = 0; i < linkr_debugger_safe_gpio_count; i++) {
		const struct linkr_debugger_safe_gpio_desc *desc = &linkr_debugger_safe_gpios[i];

		if (i > 0U && linkr_debugger_ws_append(buf, size, cursor, ",") < 0) {
			return -ENOMEM;
		}

		if (!linkr_debugger_format_gpio_name(desc->pin, name, sizeof(name))) {
			strcpy(name, "GP?");
		}

		ret = linkr_debugger_gpio_get(desc, &value);
		if (ret < 0) {
			value = 0;
		}

		if (linkr_debugger_ws_append(buf, size, cursor,
					"{\"name\":\"%s\",\"pin\":%u,\"note\":\"%s\"",
					name, (unsigned int)desc->pin, desc->note) < 0) {
			return -ENOMEM;
		}
		if (linkr_debugger_ws_append_safe_gpio_layout_from(
			    buf, size, cursor, desc) < 0) {
			return -ENOMEM;
		}
		if (linkr_debugger_ws_append(buf, size, cursor,
					",\"value\":%d,\"direction\":\"%s\"}",
					value > 0 ? 1 : 0,
					linkr_debugger_safe_gpio_direction_name(i)) < 0) {
			return -ENOMEM;
		}
	}

	return 0;
}

static int linkr_debugger_ws_append_gpio_layout_groups(char *buf, size_t size,
					      size_t *cursor)
{
	return linkr_debugger_ws_append_gpio_layout_groups_from(
		buf, size, cursor, linkr_debugger_gpio_layout_groups,
		linkr_debugger_gpio_layout_group_count);
}

static int linkr_debugger_ws_emit_status_snapshot(struct linkr_debugger_ws_client *client)
{
	char *buf = (char *)client->tx_buffer;
	struct linkr_debugger_config_service_status config_status;
	const struct linkr_debugger_config_service_status *config_status_ptr = NULL;
	struct linkr_debugger_config_summary_buffer config_summary_buffer;
	struct linkr_debugger_watchdog_status watchdog;
	size_t cursor = 0U;

	if (linkr_debugger_config_service_status_get(&config_status) ==
	    LINKR_DEBUGGER_CONFIG_SERVICE_OK) {
		config_status_ptr = &config_status;
	}

	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 "{\"type\":\"snapshot\",\"topic\":\"status\","
				 "\"schema\":\"%s\",\"power_capture_protocol\":\"%s\","
				 "\"sequence\":%llu,\"power_outputs\":[",
				 linkr_debugger_json_schema(),
				 linkr_debugger_power_capture_protocol(),
				 (unsigned long long)client->sequence++) < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < linkr_debugger_rail_count; i++) {
		const struct linkr_debugger_rail_desc *output = &linkr_debugger_rails[i];
		bool enabled = linkr_debugger_power_output_enabled(output);

		if (i > 0U && linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, ",") < 0) {
			return -ENOMEM;
		}

		if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
					 "{\"name\":\"%s\",\"state\":\"%s\",\"value\":%d}",
					 output->name,
					 enabled ? "on" : "off",
					 enabled ? 1 : 0) < 0) {
			return -ENOMEM;
		}
	}

	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 "],\"sd\":{\"route\":\"%s\"},",
				 linkr_debugger_sd_route_name()) < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 "\"switches\":{\"sd\":{\"route\":\"%s\","
				 "\"routes\":[\"target\",\"usb-reader\"],\"requires_confirm\":false},"
				 "\"tf_wp\":{\"route\":\"%s\","
				 "\"routes\":[\"writable\",\"protected\"],\"requires_confirm\":false}",
				 linkr_debugger_sd_route_name(),
				 linkr_debugger_tf_wp_route_name()) < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "},") < 0) {
		return -ENOMEM;
	}

	linkr_debugger_watchdog_status_get(&watchdog);
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 "\"watchdog\":{\"supported\":%s,\"automatic\":%s,\"healthy\":%s,"
				 "\"armed\":%s,\"timeout_ms\":%u,\"bootloader_on_timeout\":%s,"
				 "\"failing_service\":",
				 watchdog.supported ? "true" : "false",
				 watchdog.automatic ? "true" : "false",
				 watchdog.healthy ? "true" : "false",
				 watchdog.armed ? "true" : "false",
				 (unsigned int)watchdog.timeout_ms,
				 watchdog.bootloader_on_timeout ? "true" : "false") < 0) {
		return -ENOMEM;
	}
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "%s",
				 watchdog.failing_service == NULL ? "\"\"}" : "") < 0) {
		return -ENOMEM;
	}
	if (watchdog.failing_service != NULL) {
		if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
					 "\"%s\"}", watchdog.failing_service) < 0) {
			return -ENOMEM;
		}
	}
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				     ",\"gpio_layout_groups\":") < 0 ||
	    linkr_debugger_ws_append_gpio_layout_groups(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor) < 0 ||
	    linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				     ",\"gpios\":[") < 0 ||
	    linkr_debugger_ws_append_safe_gpios(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor) < 0 ||
	    linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "],") < 0 ||
	    linkr_debugger_ws_append_board_monitoring(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					      &cursor) < 0) {
		return -ENOMEM;
	}
	config_summary_buffer = (struct linkr_debugger_config_summary_buffer){
		.data = buf,
		.capacity = LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		.length = cursor,
		.tail_reserve = 1U,
	};
	(void)linkr_debugger_config_summary_append(&config_summary_buffer, config_status_ptr);
	cursor = config_summary_buffer.length;
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "}") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_requested_sample_rate(void)
{
	int rate_hz = 0;

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		const struct linkr_debugger_ws_client *client = &linkr_debugger_ws_clients[i];

		if (client->active && client->connected && client->telemetry_enabled &&
		    client->telemetry_rate_hz > rate_hz) {
			rate_hz = client->telemetry_rate_hz;
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id != 0U &&
	    LINKR_DEBUGGER_POWER_CAPTURE.state == LINKR_DEBUGGER_CAPTURE_ARMED &&
	    LINKR_DEBUGGER_POWER_CAPTURE.rate_hz > rate_hz) {
		rate_hz = LINKR_DEBUGGER_POWER_CAPTURE.rate_hz;
	}
	k_mutex_unlock(&linkr_debugger_capture_lock);

	return rate_hz;
}

static void linkr_debugger_ws_publish_unbatched_sample(void)
{
	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		struct linkr_debugger_ws_client *client = &linkr_debugger_ws_clients[i];

		if (client->active && client->connected && client->telemetry_enabled &&
		    client->telemetry_batch_size == 1U) {
			k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_SAMPLE);
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
}

static int linkr_debugger_ws_current_index(const char *name)
{
	const struct linkr_debugger_current_desc *current = linkr_debugger_find_current(name);

	if (current == NULL) {
		return -1;
	}
	for (size_t i = 0; i < linkr_debugger_current_count; i++) {
		if (&linkr_debugger_currents[i] == current) {
			return (int)i;
		}
	}
	return -1;
}

static void linkr_debugger_ws_wake_session(uint32_t session_id, uint32_t event_mask)
{
	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		struct linkr_debugger_ws_client *client = &linkr_debugger_ws_clients[i];

		if (client->active && client->session_id == session_id) {
			k_event_post(&client->events, event_mask);
			break;
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
}

static bool linkr_debugger_capture_should_trigger(struct linkr_debugger_capture *capture,
						  const struct linkr_debugger_ws_adc_sample *sample)
{
	bool level = false;
	bool triggered = capture->trigger_pending;

	if (strcmp(capture->trigger, "current") == 0) {
		int index = linkr_debugger_ws_current_index(capture->source);
		triggered = index >= 0 && sample->readings[index].rail_enabled &&
			sample->readings[index].current_ua >= capture->threshold_ua;
	} else if (strcmp(capture->trigger, "gpio") == 0) {
		const struct linkr_debugger_safe_gpio_desc *gpio =
			linkr_debugger_find_safe_gpio_by_identifier(capture->source);
		int value = 0;

		if (gpio != NULL && linkr_debugger_gpio_get(gpio, &value) == 0) {
			level = value > 0;
			if (strcmp(capture->edge, "rising") == 0) {
				triggered = !capture->last_level && level;
			} else if (strcmp(capture->edge, "falling") == 0) {
				triggered = capture->last_level && !level;
			} else {
				triggered = capture->last_level != level;
			}
			capture->last_level = level;
		}
	} else if (strcmp(capture->trigger, "power_on") == 0) {
		int index = linkr_debugger_ws_current_index(capture->source);

		if (index >= 0) {
			level = sample->readings[index].rail_enabled;
			triggered = !capture->last_level && level;
			capture->last_level = level;
		}
	}

	capture->trigger_pending = false;
	return triggered;
}

static bool linkr_debugger_capture_should_accept_sample(struct linkr_debugger_capture *capture,
						       const struct linkr_debugger_ws_adc_sample *sample)
{
	uint32_t period_us;

	if (sample->source_rate_hz <= capture->rate_hz) {
		capture->next_sample_due_us = sample->uptime_us;
		return true;
	}

	period_us = DIV_ROUND_UP(1000000U, (uint32_t)capture->rate_hz);
	if (capture->next_sample_due_us == 0) {
		capture->next_sample_due_us = sample->uptime_us + period_us;
		return true;
	}
	if (sample->uptime_us < capture->next_sample_due_us) {
		return false;
	}

	do {
		capture->next_sample_due_us += period_us;
	} while (capture->next_sample_due_us <= sample->uptime_us);

	return true;
}

static void linkr_debugger_capture_ingest_sample(const struct linkr_debugger_ws_adc_sample *sample)
{
	uint32_t wake_session_id = 0U;

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id == 0U ||
	    LINKR_DEBUGGER_POWER_CAPTURE.state != LINKR_DEBUGGER_CAPTURE_ARMED ||
	    !linkr_debugger_capture_should_accept_sample(&LINKR_DEBUGGER_POWER_CAPTURE, sample)) {
		k_mutex_unlock(&linkr_debugger_capture_lock);
		return;
	}

	if (linkr_debugger_capture_should_trigger(&LINKR_DEBUGGER_POWER_CAPTURE, sample)) {
		LINKR_DEBUGGER_POWER_CAPTURE.trigger_device_t_mono_us = (uint64_t)sample->uptime_us;
		LINKR_DEBUGGER_POWER_CAPTURE.trigger_sample_sequence = sample->sequence;
		LINKR_DEBUGGER_POWER_CAPTURE.trigger_notice_pending = true;
		LINKR_DEBUGGER_POWER_CAPTURE.state = LINKR_DEBUGGER_CAPTURE_TRIGGERED;
		wake_session_id = linkr_debugger_capture_owner_session_id;
	}
	k_mutex_unlock(&linkr_debugger_capture_lock);

	if (wake_session_id != 0U) {
		linkr_debugger_ws_wake_session(wake_session_id, LINKR_DEBUGGER_WS_EVENT_SAMPLE);
	}
}

void linkr_debugger_ws_sigrok_telemetry_pause_acquire(void)
{
	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	linkr_debugger_ws_sigrok_telemetry_pause_requested = true;
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
}

void linkr_debugger_ws_sigrok_telemetry_pause_release(void)
{
	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	linkr_debugger_ws_sigrok_telemetry_pause_requested = false;
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
}

static bool linkr_debugger_ws_adc_sampler_pause_if_requested(void)
{
	bool pause_requested;
	bool resumed;
	uint32_t pause_generation;

	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	pause_requested = linkr_debugger_ws_sampler_pause_requested;
	pause_generation = linkr_debugger_ws_sampler_sync.pause_generation;
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
	if (!pause_requested) {
		return false;
	}

	k_sem_give(&linkr_debugger_ws_sampler_pause_ack);
	do {
		k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
		resumed = linkr_debugger_ws_sampler_sync_is_resumed(
			&linkr_debugger_ws_sampler_sync, pause_generation);
		k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
		if (!resumed) {
			(void)k_event_wait_safe(&linkr_debugger_ws_sampler_events,
				LINKR_DEBUGGER_WS_SAMPLER_EVENT_RESUME, false, K_FOREVER);
		}
	} while (!resumed);
	return true;
}

#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */

static void linkr_debugger_ws_store_adc_samples(
	const struct linkr_debugger_current_sample
		readings[][LINKR_DEBUGGER_WS_TELEMETRY_ADC_CHANNELS],
	const int64_t *timestamps_us,
	size_t sample_count,
	int rate_hz,
	uint32_t source_dropped_before)
{
	for (size_t i = 0; i < sample_count; i++) {
		struct linkr_debugger_ws_adc_sample *sample;

		k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
		linkr_debugger_ws_latest_sample_sequence++;
		sample = &linkr_debugger_ws_sample_ring[
			(linkr_debugger_ws_latest_sample_sequence - 1U) %
			LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE];
		memcpy(sample->readings, readings[i], sizeof(sample->readings));
		sample->sequence = linkr_debugger_ws_latest_sample_sequence;
		sample->uptime_us = timestamps_us[i];
		sample->source_rate_hz = rate_hz;
		sample->source_dropped_before = i == 0U ? source_dropped_before : 0U;
		linkr_debugger_ws_sampler_workspace.ingest_sample = *sample;
		k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);

		linkr_debugger_capture_ingest_sample(
			&linkr_debugger_ws_sampler_workspace.ingest_sample);
	}
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
static void linkr_debugger_adc_sampler_thread(void *p1, void *p2, void *p3)
{
	const int64_t tick_us = k_ticks_to_us_ceil64(1);
	int64_t next_sample_deadline_us = 0;
	int64_t last_overrun_log_us = 0;
	uint64_t schedule_overruns = 0U;
	uint32_t pending_source_drops = 0U;
	int scheduled_rate_hz = 0;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		int rate_hz;
		uint32_t period_us;
		uint32_t events = 0U;
		uint32_t wait_us;
		uint32_t skipped_periods;
		int64_t now_us;
		int ret;
		bool telemetry_paused;

		if (linkr_debugger_ws_adc_sampler_pause_if_requested()) {
			next_sample_deadline_us = 0;
			scheduled_rate_hz = 0;
			pending_source_drops = 0U;
			continue;
		}

		k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
		telemetry_paused = linkr_debugger_ws_sigrok_telemetry_pause_requested;
		k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
		if (telemetry_paused) {
			next_sample_deadline_us = 0;
			scheduled_rate_hz = 0;
			pending_source_drops = 0U;
			(void)k_event_wait_safe(&linkr_debugger_ws_sampler_events,
					   LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG,
					   false, K_MSEC(50));
			continue;
		}

		rate_hz = linkr_debugger_ws_requested_sample_rate();

		if (rate_hz == 0) {
			next_sample_deadline_us = 0;
			scheduled_rate_hz = 0;
			pending_source_drops = 0U;
			(void)k_event_wait_safe(&linkr_debugger_ws_sampler_events,
					   LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG,
					   false, K_FOREVER);
			continue;
		}

		period_us = DIV_ROUND_UP(1000000, rate_hz);
		now_us = k_ticks_to_us_floor64(k_uptime_ticks());
		if (next_sample_deadline_us == 0 || scheduled_rate_hz != rate_hz) {
			next_sample_deadline_us = now_us + period_us;
			scheduled_rate_hz = rate_hz;
			pending_source_drops = 0U;
		}

		wait_us = linkr_debugger_ws_sampler_delay_us(next_sample_deadline_us, now_us);
		if (wait_us > (uint32_t)tick_us) {
			events = k_event_wait_safe(&linkr_debugger_ws_sampler_events,
						 LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG,
						 false, K_USEC(wait_us - (uint32_t)tick_us));
		}
		if (events != 0U) {
			continue;
		}
		now_us = k_ticks_to_us_floor64(k_uptime_ticks());
		wait_us = linkr_debugger_ws_sampler_delay_us(next_sample_deadline_us, now_us);
		if (wait_us != 0U) {
			k_busy_wait(wait_us);
		}

		ret = linkr_debugger_current_read_batch(
			&linkr_debugger_ws_sampler_workspace.readings[0][0], 1U,
			linkr_debugger_adc_count,
			linkr_debugger_ws_sampler_workspace.timestamps_us,
			0U);
		if (ret < 0) {
			LOG_ERR("ADC batch read failed: %d", ret);
			if (pending_source_drops < UINT32_MAX) {
				pending_source_drops++;
			}
		} else {
			linkr_debugger_ws_store_adc_samples(
				linkr_debugger_ws_sampler_workspace.readings,
				linkr_debugger_ws_sampler_workspace.timestamps_us,
				1U, rate_hz, pending_source_drops);
			pending_source_drops = 0U;
			/* Batch subscribers are intentionally timer-driven. Waking them for
			 * every ADC sample makes each wake emit a partial JSON frame,
			 * defeating batch_size and saturating USB-NCM. Single-sample
			 * subscribers still get the lowest possible latency.
			 */
			linkr_debugger_ws_publish_unbatched_sample();
		}

		now_us = k_ticks_to_us_floor64(k_uptime_ticks());
		skipped_periods = linkr_debugger_ws_sampler_advance_deadline(
			&next_sample_deadline_us, now_us, period_us);
		if (skipped_periods != 0U) {
			pending_source_drops = skipped_periods > UINT32_MAX - pending_source_drops ?
				UINT32_MAX : pending_source_drops + skipped_periods;
			schedule_overruns += skipped_periods;
			if (last_overrun_log_us == 0 ||
			    now_us - last_overrun_log_us >= 1000000LL) {
				LOG_WRN("ADC sampler overrun: skipped=%u total=%llu rate_hz=%d",
					(unsigned int)skipped_periods,
					(unsigned long long)schedule_overruns, rate_hz);
				last_overrun_log_us = now_us;
			}
		}
	}
}

static uint64_t linkr_debugger_ws_latest_sequence(void)
{
	uint64_t sequence;

	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	sequence = linkr_debugger_ws_latest_sample_sequence;
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);

	return sequence;
}

#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */

static bool linkr_debugger_ws_sample_get(struct linkr_debugger_ws_client *client,
					 struct linkr_debugger_ws_adc_sample *out_sample,
					 uint32_t *dropped_samples)
{
	uint32_t period_us = DIV_ROUND_UP(1000000U,
					   (uint32_t)client->telemetry_rate_hz);
	uint64_t scan_sequence;
	uint64_t latest;
	uint64_t oldest;

	*dropped_samples = 0U;
	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	if (!linkr_debugger_capture_arena_ws_sample_read_allowed(
	    linkr_debugger_ws_sampler_pause_requested,
	    linkr_debugger_ws_arena_quiesced)) {
		k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
		return false;
	}
	latest = linkr_debugger_ws_latest_sample_sequence;
	if (latest == 0U) {
		k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
		return false;
	}

	oldest = latest >= LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE ?
		 latest - LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE + 1U : 1U;
	scan_sequence = client->next_sample_sequence;
	if (scan_sequence < oldest) {
		*dropped_samples = (uint32_t)(oldest - scan_sequence);
		scan_sequence = oldest;
	}

	while (scan_sequence <= latest) {
		const struct linkr_debugger_ws_adc_sample *sample =
			&linkr_debugger_ws_sample_ring[(scan_sequence - 1U) %
						       LINKR_DEBUGGER_WS_SAMPLE_RING_SIZE];
		bool use_all_samples = client->telemetry_rate_hz >= sample->source_rate_hz;

		*dropped_samples = sample->source_dropped_before > UINT32_MAX - *dropped_samples ?
			UINT32_MAX : *dropped_samples + sample->source_dropped_before;

		if (use_all_samples || client->next_sample_due_us == 0 ||
		    sample->uptime_us >= client->next_sample_due_us) {
			*out_sample = *sample;
			if (!use_all_samples && client->next_sample_due_us == 0) {
				client->next_sample_due_us = sample->uptime_us;
			}
			if (!use_all_samples) {
				do {
					client->next_sample_due_us += period_us;
				} while (client->next_sample_due_us <= sample->uptime_us);
			}
			client->next_sample_sequence = scan_sequence + 1U;
			k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
			return true;
		}
		scan_sequence++;
	}
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);

	return false;
}

static const char *linkr_debugger_ws_adc_kind_name(
	const struct linkr_debugger_current_desc *adc)
{
	switch (adc->kind) {
	case LINKR_DEBUGGER_ADC_KIND_CURRENT:
		return "current";
	case LINKR_DEBUGGER_ADC_KIND_VOLTAGE:
		return "voltage";
	default:
		return "";
	}
}

static int32_t linkr_debugger_ws_adc_sample_value(
	const struct linkr_debugger_current_desc *adc,
	const struct linkr_debugger_current_sample *sample)
{
	switch (adc->kind) {
	case LINKR_DEBUGGER_ADC_KIND_CURRENT:
		return sample->current_ua;
	case LINKR_DEBUGGER_ADC_KIND_VOLTAGE:
		return (int32_t)(((int64_t)sample->value.val1 * 1000000LL) + sample->value.val2);
	default:
		return 0;
	}
}

static int linkr_debugger_ws_append_adc_readings(char *buf, size_t size, size_t *cursor,
					  const struct linkr_debugger_current_sample *readings)
{
	for (size_t i = 0; i < linkr_debugger_adc_count; i++) {
		const struct linkr_debugger_current_desc *adc = &linkr_debugger_currents[i];
		const struct linkr_debugger_current_sample *sample = &readings[i];
		int32_t value = linkr_debugger_ws_adc_sample_value(adc, sample);

		if (i > 0U && linkr_debugger_ws_append(buf, size, cursor, ",") < 0) {
			return -ENOMEM;
		}
		if (linkr_debugger_ws_append(buf, size, cursor,
					 "{\"name\":\"%s\",\"signal\":\"%s\",\"kind\":\"%s\","
					 "\"unit\":\"%s\",\"role\":\"%s\"",
					 adc->name, adc->signal, linkr_debugger_ws_adc_kind_name(adc), adc->unit,
					 linkr_debugger_adc_role_name(adc->role)) < 0) {
			return -ENOMEM;
		}
		if (linkr_debugger_ws_append_adc_note(buf, size, cursor, adc) < 0) {
			return -ENOMEM;
		}
		switch (adc->kind) {
		case LINKR_DEBUGGER_ADC_KIND_CURRENT:
			if (linkr_debugger_ws_append(buf, size, cursor,
						     ",\"power_enabled\":%s,\"current_ua\":%d,"
						     "\"voltage_valid\":%s,\"voltage_uv\":%d",
						     sample->rail_enabled ? "true" : "false",
						     sample->current_ua,
						     sample->voltage_valid ? "true" : "false",
						     sample->voltage_uv) < 0) {
				return -ENOMEM;
			}
			break;
		case LINKR_DEBUGGER_ADC_KIND_VOLTAGE:
			break;
		default:
			return -EINVAL;
		}
		if (linkr_debugger_ws_append(buf, size, cursor, ",\"value\":%d}", value) < 0) {
			return -ENOMEM;
		}
	}

	return 0;
}

static int linkr_debugger_ws_emit_adc_sample(struct linkr_debugger_ws_client *client)
{
	char *buf = (char *)client->tx_buffer;
	struct linkr_debugger_ws_adc_sample sample;
	uint32_t dropped_samples;
	size_t cursor = 0U;

	if (!linkr_debugger_ws_sample_get(client, &sample, &dropped_samples)) {
		return 0;
	}
	client->telemetry_dropped_samples += dropped_samples;
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 "{\"type\":\"telemetry\",\"topic\":\"adc\","
				 "\"schema\":\"%s\",\"sequence\":%llu,\"uptime_us\":%lld,"
				 "\"sample_sequence\":%llu,\"device_t_mono_us\":%lld",
				 linkr_debugger_json_schema(),
				 (unsigned long long)sample.sequence,
				 (long long)sample.uptime_us,
				 (unsigned long long)sample.sequence,
				 (long long)sample.uptime_us) < 0) {
		return -ENOMEM;
	}
	if (dropped_samples > 0U &&
	    linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				     ",\"dropped_samples\":%u", dropped_samples) < 0) {
		return -ENOMEM;
	}
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
				 ",\"readings\":[") < 0 ||
	    linkr_debugger_ws_append_adc_readings(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					     &cursor, sample.readings) < 0 ||
	    linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "]}") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_emit_adc_batch(struct linkr_debugger_ws_client *client)
{
	char *buf = (char *)client->tx_buffer;
	uint32_t total_dropped_samples = 0U;
	size_t dropped_samples_offset = 0U;
	uint8_t sample_count = 0U;
	size_t cursor = 0U;
	size_t worst_case_size = linkr_debugger_ws_adc_batch_worst_case_size_from(
		linkr_debugger_currents, linkr_debugger_adc_count,
		linkr_debugger_current_count, client->telemetry_batch_size,
		linkr_debugger_json_schema());

	if (worst_case_size >= LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE) {
		return -ENOMEM;
	}

	while (sample_count < client->telemetry_batch_size) {
		struct linkr_debugger_ws_adc_sample sample;
		uint32_t dropped_samples;

		if (!linkr_debugger_ws_sample_get(client, &sample, &dropped_samples)) {
			break;
		}
		total_dropped_samples += dropped_samples;

		if (sample_count == 0U) {
			if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
						 "{\"type\":\"telemetry-batch\",\"topic\":\"adc\","
						 "\"schema\":\"%s\",\"dropped_samples\":",
						 linkr_debugger_json_schema()) < 0) {
				return -ENOMEM;
			}
			dropped_samples_offset = cursor;
			if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
						 "0000000000,\"channels\":[") < 0) {
				return -ENOMEM;
			}
			for (size_t i = 0; i < linkr_debugger_adc_count; i++) {
				const struct linkr_debugger_current_desc *adc = &linkr_debugger_currents[i];

				if (i > 0U && linkr_debugger_ws_append(buf,
								    LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
								    &cursor, ",") < 0) {
					return -ENOMEM;
				}
				if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
							 &cursor,
							 "{\"name\":\"%s\",\"signal\":\"%s\",\"kind\":\"%s\","
							 "\"unit\":\"%s\",\"role\":\"%s\"",
							 adc->name, adc->signal, linkr_debugger_ws_adc_kind_name(adc),
							 adc->unit, linkr_debugger_adc_role_name(adc->role)) < 0) {
					return -ENOMEM;
				}
				if (linkr_debugger_ws_append_adc_note(
					    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					    &cursor, adc) < 0 ||
				    linkr_debugger_ws_append(
					    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					    &cursor, "}") < 0) {
					return -ENOMEM;
				}
			}
			if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
						 &cursor, "],\"samples\":[") < 0) {
				return -ENOMEM;
			}
		}

		if (sample_count > 0U && linkr_debugger_ws_append(buf,
							      LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
							      &cursor, ",") < 0) {
			return -ENOMEM;
		}
		uint8_t power_enabled_mask = 0U;
		uint8_t voltage_valid_mask = 0U;

		for (size_t current_index = 0; current_index < linkr_debugger_current_count;
		     current_index++) {
			if (sample.readings[current_index].rail_enabled) {
				power_enabled_mask |= BIT(current_index);
			}
			if (sample.readings[current_index].voltage_valid) {
				voltage_valid_mask |= BIT(current_index);
			}
		}
		if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
					 "{\"sequence\":%llu,\"uptime_us\":%lld,\"power_enabled_mask\":%u,"
					 "\"voltage_valid_mask\":%u,"
					 "\"values\":[",
					 (unsigned long long)sample.sequence,
					 (long long)sample.uptime_us,
					 (unsigned int)power_enabled_mask,
					 (unsigned int)voltage_valid_mask) < 0) {
			return -ENOMEM;
		}
		for (size_t j = 0; j < linkr_debugger_adc_count; j++) {
			const struct linkr_debugger_current_desc *adc = &linkr_debugger_currents[j];
			const struct linkr_debugger_current_sample *reading = &sample.readings[j];

			if (j > 0U && linkr_debugger_ws_append(buf,
							    LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
							    &cursor, ",") < 0) {
				return -ENOMEM;
			}
			if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
						     &cursor, "%d",
						     linkr_debugger_ws_adc_sample_value(adc, reading)) < 0) {
				return -ENOMEM;
			}
		}
		if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					     &cursor, "],\"voltages_uv\":[") < 0) {
			return -ENOMEM;
		}
		for (size_t j = 0; j < linkr_debugger_current_count; j++) {
			if (j > 0U && linkr_debugger_ws_append(buf,
							    LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
							    &cursor, ",") < 0) {
				return -ENOMEM;
			}
			if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
						     &cursor, "%d",
						     sample.readings[j].voltage_uv) < 0) {
				return -ENOMEM;
			}
		}
		if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
					     &cursor, "]}") < 0) {
			return -ENOMEM;
		}
		sample_count++;
	}
	if (sample_count == 0U) {
		return 0;
	}
	client->telemetry_dropped_samples += total_dropped_samples;
	if (linkr_debugger_ws_append(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
				     &cursor, "]}") < 0) {
		return -ENOMEM;
	}
	{
		char dropped_buf[11];
		int dropped_len = snprintk(dropped_buf, sizeof(dropped_buf), "%u",
						 total_dropped_samples);

		if (dropped_len < 0 || dropped_len >= (int)sizeof(dropped_buf)) {
			return -ENOMEM;
		}
		memmove(buf + dropped_samples_offset + dropped_len,
			buf + dropped_samples_offset + 10U,
			cursor - dropped_samples_offset - 10U + 1U);
		memcpy(buf + dropped_samples_offset, dropped_buf, (size_t)dropped_len);
		cursor = cursor - 10U + (size_t)dropped_len;
	}

	return linkr_debugger_ws_send_json(client, buf);
}

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST
static bool linkr_debugger_ws_client_has_capture_pending(const struct linkr_debugger_ws_client *client)
{
	bool pending;

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	pending = linkr_debugger_capture_owner_session_id == client->session_id &&
		  LINKR_DEBUGGER_POWER_CAPTURE.trigger_notice_pending;
	k_mutex_unlock(&linkr_debugger_capture_lock);

	return pending;
}

static int linkr_debugger_ws_emit_capture_triggered(struct linkr_debugger_ws_client *client)
{
	char *buf = (char *)client->tx_buffer;
	uint32_t capture_id;
	uint64_t device_t_mono_us;
	uint64_t sample_sequence;
	int ret;

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id != client->session_id ||
	    !LINKR_DEBUGGER_POWER_CAPTURE.trigger_notice_pending) {
		k_mutex_unlock(&linkr_debugger_capture_lock);
		return 0;
	}
	capture_id = LINKR_DEBUGGER_POWER_CAPTURE.capture_id;
	device_t_mono_us = LINKR_DEBUGGER_POWER_CAPTURE.trigger_device_t_mono_us;
	sample_sequence = LINKR_DEBUGGER_POWER_CAPTURE.trigger_sample_sequence;
	k_mutex_unlock(&linkr_debugger_capture_lock);

	snprintk(buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE,
		 "{\"type\":\"capture_triggered\",\"schema\":\"%s\",\"capture_id\":%u,"
		 "\"device_t_mono_us\":%llu,\"sample_sequence\":%llu,"
		 "\"dropped_samples\":%llu}",
		 linkr_debugger_json_schema(), (unsigned int)capture_id,
		 (unsigned long long)device_t_mono_us,
		 (unsigned long long)sample_sequence,
		 (unsigned long long)client->telemetry_dropped_samples);
	ret = linkr_debugger_ws_send_json(client, buf);
	if (ret < 0) {
		return ret;
	}

	/* Keep the notice pending until it has actually reached the owner. */
	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id == client->session_id &&
	    LINKR_DEBUGGER_POWER_CAPTURE.capture_id == capture_id) {
		LINKR_DEBUGGER_POWER_CAPTURE.trigger_notice_pending = false;
	}
	k_mutex_unlock(&linkr_debugger_capture_lock);

	return 0;
}

static int linkr_debugger_ws_emit_capture_pending(struct linkr_debugger_ws_client *client)
{
	return linkr_debugger_ws_emit_capture_triggered(client);
}

static int linkr_debugger_ws_emit_result(struct linkr_debugger_ws_client *client,
				     const char *id,
				     const char *command,
				     const char *status)
{
	char *buf = (char *)client->tx_buffer;
	size_t cursor = 0U;

	if (linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    "{\"type\":\"result\",\"schema\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    linkr_debugger_json_schema()) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"command\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, command) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, ",\"id\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    id != NULL ? id : "") < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor,
		    ",\"ok\":true,\"status\":") < 0 ||
	    linkr_debugger_ws_append_json_string(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, status) < 0 ||
	    linkr_debugger_ws_append(
		    buf, LINKR_DEBUGGER_WS_SEND_BUFFER_SIZE, &cursor, "}") < 0) {
		return -ENOMEM;
	}
	return linkr_debugger_ws_send_json(client, buf);
}

static int linkr_debugger_ws_emit_result_and_snapshot(struct linkr_debugger_ws_client *client,
					      const char *id,
					      const char *command,
					      const char *status)
{
	int ret;

	ret = linkr_debugger_ws_emit_result(client, id, command, status);
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_ws_emit_status_snapshot(client);
	if (ret < 0) {
		LOG_ERR("failed to emit status snapshot after %s: %d", command, ret);
	}

	return ret;
}

static int linkr_debugger_ws_capture_arm(struct linkr_debugger_ws_client *client,
					 const struct linkr_debugger_ws_request *request)
{
	struct linkr_debugger_capture *capture = &LINKR_DEBUGGER_POWER_CAPTURE;
	int rate_hz = request->rate_hz > 0 ? request->rate_hz : 100;
	const char *trigger = request->trigger[0] != '\0' ? request->trigger : "manual";

	if (strcmp(request->mode, linkr_debugger_power_capture_protocol()) != 0) {
		return linkr_debugger_ws_emit_error(
			client, "capture", "unsupported_capture_protocol",
			"capture_arm requires mode=host-stream-v1; update the Web UI or firmware");
	}

	if (!linkr_debugger_ws_adc_sample_rate_supported(rate_hz)) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_rate",
						"rate_hz must be between 1 and 250");
	}
	if (request->pre_samples < 0 || request->post_samples < 0) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_sample_count",
						"pre_samples and post_samples must be zero or greater");
	}
	if (strcmp(trigger, "manual") != 0 && strcmp(trigger, "current") != 0 &&
	    strcmp(trigger, "gpio") != 0 && strcmp(trigger, "power_on") != 0) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_trigger",
						"trigger must be manual, current, gpio, or power_on");
	}
	if ((strcmp(trigger, "current") == 0 || strcmp(trigger, "power_on") == 0) &&
	    linkr_debugger_find_current(request->output) == NULL) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_source",
						"output must name a current-monitored power rail");
	}
	if (strcmp(trigger, "current") == 0 && request->threshold_ua < 0) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_threshold",
						"threshold_ua must be zero or greater");
	}
	if (strcmp(trigger, "gpio") == 0 &&
	    linkr_debugger_find_safe_gpio_by_identifier(request->gpio) == NULL) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_source",
						"gpio must name an allowlisted GPIO");
	}
	if (strcmp(trigger, "gpio") == 0 && request->edge[0] != '\0' &&
	    strcmp(request->edge, "rising") != 0 && strcmp(request->edge, "falling") != 0 &&
	    strcmp(request->edge, "either") != 0) {
		return linkr_debugger_ws_emit_error(client, "capture", "invalid_edge",
						"edge must be rising, falling, or either");
	}

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	if (linkr_debugger_capture_owner_session_id != 0U ||
	    capture->state != LINKR_DEBUGGER_CAPTURE_IDLE) {
		k_mutex_unlock(&linkr_debugger_capture_lock);
		return linkr_debugger_ws_emit_error(client, "capture", "capture_busy",
						"cancel or finish the active capture first");
	}

	memset(capture, 0, sizeof(*capture));
	linkr_debugger_capture_owner_session_id = client->session_id;
	capture->state = LINKR_DEBUGGER_CAPTURE_ARMED;
	capture->capture_id = linkr_debugger_next_capture_id++;
	capture->rate_hz = (uint16_t)rate_hz;
	capture->threshold_ua = request->threshold_ua;
	strncpy(capture->trigger, trigger, sizeof(capture->trigger) - 1U);
	strncpy(capture->edge, request->edge[0] != '\0' ? request->edge : "either",
		sizeof(capture->edge) - 1U);
	strncpy(capture->source,
		strcmp(trigger, "gpio") == 0 ? request->gpio : request->output,
		sizeof(capture->source) - 1U);

	if (strcmp(trigger, "gpio") == 0) {
		const struct linkr_debugger_safe_gpio_desc *gpio =
			linkr_debugger_find_safe_gpio_by_identifier(capture->source);
		int value = 0;
		(void)linkr_debugger_gpio_get(gpio, &value);
		capture->last_level = value > 0;
	} else if (strcmp(trigger, "power_on") == 0) {
		int index = linkr_debugger_ws_current_index(capture->source);
		const struct linkr_debugger_current_desc *current = &linkr_debugger_currents[index];
		const struct linkr_debugger_rail_desc *rail = linkr_debugger_find_rail(current->name);
		capture->last_level = rail != NULL && linkr_debugger_power_output_enabled(rail);
	}

	k_mutex_unlock(&linkr_debugger_capture_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
	return linkr_debugger_ws_emit_result(client, request->id, "capture_arm", "armed");
}

static int linkr_debugger_ws_handle_control_message(struct linkr_debugger_ws_client *client,
					       const struct linkr_debugger_ws_request *request)
{
	if (strcmp(request->command, "capture_arm") == 0) {
		return linkr_debugger_ws_capture_arm(client, request);
	}
	if (strcmp(request->command, "capture_trigger") == 0) {
		k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
		if (linkr_debugger_capture_owner_session_id != client->session_id ||
		    LINKR_DEBUGGER_POWER_CAPTURE.state != LINKR_DEBUGGER_CAPTURE_ARMED) {
			k_mutex_unlock(&linkr_debugger_capture_lock);
			return linkr_debugger_ws_emit_error(client, "capture", "not_armed",
							"capture is not armed");
		}
		LINKR_DEBUGGER_POWER_CAPTURE.trigger_pending = true;
		k_mutex_unlock(&linkr_debugger_capture_lock);
		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return linkr_debugger_ws_emit_result(client, request->id, "capture_trigger", "triggered");
	}
	if (strcmp(request->command, "capture_stop") == 0) {
		k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
		if (linkr_debugger_capture_owner_session_id != client->session_id) {
			k_mutex_unlock(&linkr_debugger_capture_lock);
			return linkr_debugger_ws_emit_error(client, "capture_stop", "not_owner",
							"this session does not own the active capture");
		}
		if (LINKR_DEBUGGER_POWER_CAPTURE.state != LINKR_DEBUGGER_CAPTURE_TRIGGERED) {
			k_mutex_unlock(&linkr_debugger_capture_lock);
			return linkr_debugger_ws_emit_error(client, "capture_stop", "not_recording",
							"capture has not triggered");
		}
		memset(&LINKR_DEBUGGER_POWER_CAPTURE, 0, sizeof(LINKR_DEBUGGER_POWER_CAPTURE));
		linkr_debugger_capture_owner_session_id = 0U;
		k_mutex_unlock(&linkr_debugger_capture_lock);

		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return linkr_debugger_ws_emit_result(client, request->id, "capture_stop", "stopped");
	}
	if (strcmp(request->command, "capture_cancel") == 0) {
		k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
		if (linkr_debugger_capture_owner_session_id != client->session_id) {
			k_mutex_unlock(&linkr_debugger_capture_lock);
			return linkr_debugger_ws_emit_error(client, "capture", "not_owner",
							"this session does not own the active capture");
		}
		memset(&LINKR_DEBUGGER_POWER_CAPTURE, 0, sizeof(LINKR_DEBUGGER_POWER_CAPTURE));
		linkr_debugger_capture_owner_session_id = 0U;
		k_mutex_unlock(&linkr_debugger_capture_lock);
		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return linkr_debugger_ws_emit_result(client, request->id, "capture_cancel", "cancelled");
	}

	if (strcmp(request->command, "power_set") == 0) {
		const struct linkr_debugger_rail_desc *output = linkr_debugger_find_rail(request->output);
		bool enabled;
		int ret;

		if (output == NULL) {
			return linkr_debugger_ws_emit_error(client, "power", "unknown_power_output",
						"unknown power output");
		}
		if (!linkr_debugger_parse_bool_arg(request->state, &enabled)) {
			return linkr_debugger_ws_emit_error(client, "power", "invalid_state",
						"state must be on/off or 1/0");
		}
		ret = linkr_debugger_power_output_set(output, enabled);
		if (ret < 0) {
			return linkr_debugger_ws_emit_error(client, "power", "set_failed",
						"failed to set power output");
		}
		linkr_debugger_ws_publish_state_change();
		return linkr_debugger_ws_emit_result_and_snapshot(client, request->id, "power_set", "ok");
	}

	if (strcmp(request->command, "switch_route") == 0) {
		int ret;

		if (strcmp(request->output, "sd") == 0) {
			enum linkr_debugger_sd_route route;
			if (strcmp(request->route, "target") == 0) {
				route = LINKR_DEBUGGER_SD_ROUTE_TARGET;
			} else if (strcmp(request->route, "usb-reader") == 0 || strcmp(request->route, "reader") == 0) {
				route = LINKR_DEBUGGER_SD_ROUTE_USB_READER;
			} else {
				return linkr_debugger_ws_emit_error(client, "switch", "invalid_route",
						"sd route must be target or usb-reader");
			}
			ret = linkr_debugger_sd_route_set(route);
		} else if (strcmp(request->output, "tf_wp") == 0) {
			enum linkr_debugger_tf_wp_route route;
			if (!linkr_debugger_parse_tf_wp_route(request->route, &route)) {
				return linkr_debugger_ws_emit_error(client, "switch", "invalid_route",
						"tf_wp route must be writable or protected");
			}
			ret = linkr_debugger_tf_wp_route_set(route);
		} else {
			return linkr_debugger_ws_emit_error(client, "switch", "unknown_switch",
					"switch target must be sd or tf_wp");
		}

		if (ret < 0) {
			return linkr_debugger_ws_emit_error(client, "switch", "set_failed",
					"failed to set switch route");
		}
		linkr_debugger_ws_publish_state_change();
		return linkr_debugger_ws_emit_result_and_snapshot(client, request->id, "switch_route", "ok");
	}

	if (strcmp(request->command, "gpio_set") == 0) {
		const struct linkr_debugger_safe_gpio_desc *gpio;
		bool output_requested;
		int ret;

		gpio = linkr_debugger_find_safe_gpio_by_identifier(request->gpio);
		if (gpio == NULL) {
			return linkr_debugger_ws_emit_error(client, "gpio", "invalid_gpio",
					"GPIO target must be GP13, 13, or an allowlist note such as CON_MAS");
		}

		output_requested = strcmp(request->direction, "output") == 0;
		if (strcmp(request->direction, "input") == 0) {
			ret = linkr_debugger_gpio_set_input(gpio);
		} else if (output_requested) {
			ret = linkr_debugger_gpio_set_output(gpio, request->value != 0);
		} else {
			return linkr_debugger_ws_emit_error(client, "gpio", "invalid_request",
						"direction must be input or output");
		}

		if (ret < 0) {
			const struct linkr_debugger_gpio_error *gpio_error =
				linkr_debugger_gpio_configure_error(output_requested, ret);

			return linkr_debugger_ws_emit_error(client, "gpio", gpio_error->code,
							gpio_error->message);
		}

		linkr_debugger_ws_publish_state_change();
		return linkr_debugger_ws_emit_result_and_snapshot(client, request->id, "gpio_set", "ok");
	}

	if (strcmp(request->command, "reboot") == 0) {
		return linkr_debugger_ws_handle_reboot(client, request->id);
	}

	if (strcmp(request->command, "bootloader") == 0) {
		(void)linkr_debugger_ws_emit_result(client, request->id, "bootloader", "ok");
		linkr_debugger_ws_publish_state_change();
		(void)linkr_debugger_bootloader_now();
		return 0;
	}

	if (strcmp(request->command, "watchdog_feed") == 0) {
		return linkr_debugger_ws_emit_error(client, "watchdog", "manual_feed_removed",
					"watchdog is supervised by firmware and cannot be fed manually");
	}

	return linkr_debugger_ws_emit_error(client, "ws", "unknown_command",
					"unknown websocket command");
}

static int linkr_debugger_ws_handle_message(struct linkr_debugger_ws_client *client,
				 const uint8_t *payload,
				 size_t payload_len)
{
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);
	struct linkr_debugger_ws_request request = { 0 };
	int ret;

	ret = json_obj_parse((char *)payload, payload_len,
			     linkr_debugger_ws_request_descr,
			     ARRAY_SIZE(linkr_debugger_ws_request_descr), &request);
	if (ret < 0) {
		return linkr_debugger_ws_emit_error(client, "ws", "invalid_json",
					"invalid websocket JSON payload");
	}

	if (strcmp(request.type, "subscribe") == 0) {
		bool capture_active;
		int emit_ret;
		int mode_ret;
		int telemetry_rate_hz;
		uint8_t telemetry_batch_size;
		uint64_t next_sample_sequence;
		enum linkr_debugger_ws_stream_mode requested_mode;

		mode_ret = linkr_debugger_ws_subscribe_mode(
			sidecar->stream_mode, request.topic, &requested_mode);
		if (mode_ret == -EINVAL) {
			return linkr_debugger_ws_emit_error(client, "ws", "invalid_topic",
						"topic must be live or serial.j4");
		}
		if (mode_ret == -EBUSY) {
			return linkr_debugger_ws_emit_error(
				client, "subscribe", "mode_conflict",
				"live ADC, serial.j4, and sigrok are mutually exclusive");
		}
		k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
		capture_active = linkr_debugger_capture_owner_session_id == client->session_id &&
				 LINKR_DEBUGGER_POWER_CAPTURE.state != LINKR_DEBUGGER_CAPTURE_IDLE;
		k_mutex_unlock(&linkr_debugger_capture_lock);
		if (capture_active) {
			return linkr_debugger_ws_emit_error(client, "capture", "capture_active",
						"stream mode cannot change during an active capture");
		}
		if (requested_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
			struct linkr_debugger_serial_terminal_responder responder;
			struct linkr_debugger_serial_net_status net_status;
			struct linkr_debugger_serial_status serial_status;
			bool attached = sidecar->stream_mode ==
					LINKR_DEBUGGER_WS_MODE_SERIAL_J4;

			if (!attached) {
				mode_ret = linkr_debugger_serial_net_ws_attach(client->slot);
				if (mode_ret < 0) {
					return linkr_debugger_ws_emit_error(
						client, "subscribe", "serial_unavailable",
						"J4 serial adapter is unavailable");
				}
			}
			client->telemetry_enabled = false;
			sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_SERIAL_J4;
			sidecar->serial_state_valid = false;
			memset(&sidecar->serial_pending, 0,
			       sizeof(sidecar->serial_pending));
			mode_ret = linkr_debugger_serial_net_status_snapshot(&net_status);
			if (mode_ret < 0) {
				if (!attached) {
					(void)linkr_debugger_serial_net_ws_detach(client->slot);
				}
				sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_IDLE;
				return linkr_debugger_ws_emit_error(
					client, "subscribe", "serial_unavailable",
					"J4 serial adapter is unavailable");
			}
			if (!attached) {
				sidecar->serial_last_drops =
					net_status.ws[client->slot].inferred_rx_drops;
			}
			emit_ret = linkr_debugger_ws_emit_result(
				client, request.id, "subscribe", "ok");
			if (emit_ret == 0) {
				emit_ret = linkr_debugger_serial_status_snapshot(
					&serial_status);
			}
			if (emit_ret == 0) {
				responder = linkr_debugger_ws_effective_terminal_responder(
					&serial_status,
					&net_status.terminal_responder);
				emit_ret = linkr_debugger_ws_emit_serial_state(
					client, &serial_status,
					&responder);
			}
			if (emit_ret < 0 && !attached) {
				(void)linkr_debugger_serial_net_ws_detach(client->slot);
				sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_IDLE;
			}
			return emit_ret;
		}
		telemetry_rate_hz = request.rate_hz > 0 ? request.rate_hz : 10;
		if (!linkr_debugger_ws_adc_sample_rate_supported(telemetry_rate_hz)) {
			return linkr_debugger_ws_emit_error(client, "subscribe", "invalid_rate",
						"rate_hz must be between 1 and 250");
		}
		telemetry_batch_size = (uint8_t)CLAMP(request.batch_size,
							      1,
							      LINKR_DEBUGGER_WS_MAX_BATCH_SIZE);
		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		client->telemetry_enabled = false;
		client->telemetry_rate_hz = telemetry_rate_hz;
		client->telemetry_batch_size = telemetry_batch_size;
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		emit_ret = linkr_debugger_ws_emit_result_and_snapshot(client, request.id,
							      "subscribe", "ok");
		if (emit_ret < 0) {
			return emit_ret;
		}
		next_sample_sequence = linkr_debugger_ws_latest_sequence() + 1U;
		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		client->next_sample_sequence = next_sample_sequence;
		client->telemetry_dropped_samples = 0U;
		client->next_sample_due_us = 0;
		client->telemetry_enabled = true;
		sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_LIVE_ADC;
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return 0;
	}

	if (strcmp(request.type, "unsubscribe") == 0) {
		if (sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
			(void)linkr_debugger_serial_net_ws_detach(client->slot);
			memset(&sidecar->serial_pending, 0,
			       sizeof(sidecar->serial_pending));
			sidecar->serial_state_valid = false;
			sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_IDLE;
			return linkr_debugger_ws_emit_result(
				client, request.id, "unsubscribe", "ok");
		}
		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		client->telemetry_enabled = false;
		if (sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_LIVE_ADC) {
			sidecar->stream_mode = LINKR_DEBUGGER_WS_MODE_IDLE;
		}
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return linkr_debugger_ws_emit_result(client, request.id, "unsubscribe", "ok");
	}

	if (strcmp(request.type, "command") == 0) {
		return linkr_debugger_ws_handle_control_message(client, &request);
	}

	return linkr_debugger_ws_emit_error(client, "ws", "unknown_type",
					"unknown websocket message type");
}

static int linkr_debugger_ws_handle_serial_binary(
	struct linkr_debugger_ws_client *client, const uint8_t *payload,
	size_t payload_len)
{
	struct linkr_debugger_serial_status status;
	uint64_t event_id;
	int ret;

	if (payload_len > LINKR_DEBUGGER_SERIAL_TX_MESSAGE_MAX) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "message_too_large",
			"serial binary frames must be at most 480 bytes");
	}
	if (payload_len == 0U) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "empty_write",
			"serial binary frames must not be empty");
	}
	ret = linkr_debugger_serial_status_snapshot(&status);
	if (ret < 0) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "serial_unavailable",
			"J4 serial is unavailable");
	}
	if (status.state == LINKR_DEBUGGER_SERIAL_PAUSED) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "serial_paused",
			"J4 serial is paused; payload was not admitted");
	}
	if (status.state == LINKR_DEBUGGER_SERIAL_FAULTED) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "serial_faulted",
			"J4 serial is faulted; payload was not admitted");
	}
	if (status.state != LINKR_DEBUGGER_SERIAL_READY) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "serial_reconfiguring",
			"J4 serial is reconfiguring; payload was not admitted");
	}
	ret = linkr_debugger_serial_net_ws_write(
		client->slot, payload, payload_len, &event_id);
	if (ret == -EAGAIN) {
		int status_ret = linkr_debugger_serial_status_snapshot(&status);

		if (status_ret < 0) {
			return linkr_debugger_ws_emit_error(
				client, "serial", "serial_unavailable",
				"J4 serial is unavailable; payload was not admitted");
		}
		if (status.state == LINKR_DEBUGGER_SERIAL_PAUSED) {
			return linkr_debugger_ws_emit_error(
				client, "serial", "serial_paused",
				"J4 serial is paused; payload was not admitted");
		}
		if (status.state == LINKR_DEBUGGER_SERIAL_FAULTED) {
			return linkr_debugger_ws_emit_error(
				client, "serial", "serial_faulted",
				"J4 serial is faulted; payload was not admitted");
		}
		if (status.state == LINKR_DEBUGGER_SERIAL_RECONFIG) {
			return linkr_debugger_ws_emit_error(
				client, "serial", "serial_reconfiguring",
				"J4 serial is reconfiguring; payload was not admitted");
		}
		return linkr_debugger_ws_emit_error(
			client, "serial", "queue_full",
			"this websocket already has a serial write in flight");
	}
	if (ret < 0) {
		return linkr_debugger_ws_emit_error(
			client, "serial", "write_rejected",
			"serial write was rejected");
	}
	return linkr_debugger_ws_emit_serial_write_accepted(
		client, event_id, payload_len);
}

static int sigrok_ws_stream_sink_lease(uint32_t sample_count,
	uint8_t bytes_per_sample, void *user_data,
	struct linkr_debugger_la_stream_sink_lease *lease);
static int sigrok_ws_stream_sink_commit(
	const struct linkr_debugger_la_stream_sink_commit *commit, void *user_data);
static void sigrok_ws_stream_sink_abort(void *token, void *user_data);
static void sigrok_ws_stream_sink_terminal(
	enum linkr_debugger_la_ring_poll_result status, uint32_t sequence,
	void *user_data);
static bool sigrok_ws_queue_event_at(struct linkr_debugger_ws_client *client,
	enum linkr_debugger_sigrok_linkr_event_type event_type,
	uint32_t sample_index);
static bool sigrok_ws_queue_event(struct linkr_debugger_ws_client *client,
	enum linkr_debugger_sigrok_linkr_event_type event_type);
static size_t sigrok_ws_stream_qbytes(const struct linkr_debugger_ws_client *client);

enum sigrok_ws_stream_item_kind {
	SIGROK_WS_STREAM_ITEM_FREE = 0,
	SIGROK_WS_STREAM_ITEM_PREFRAMED,
};

#define SIGROK_WS_STREAM_PAYLOAD_OFFSET \
	(LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES + \
	 LINKR_DEBUGGER_SIGROK_LINKR_DATA_META_BYTES)

BUILD_ASSERT(SIGROK_WS_STREAM_PAYLOAD_OFFSET +
	LINKR_DEBUGGER_LA_STREAM_MAX_PACKED_CHUNK_SAMPLES <=
	LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES,
	"Sigrok WS packed or dense SINGLE payload must fit in an existing DATA slot");

static void sigrok_ws_release_capture_if_held(struct linkr_debugger_ws_client *client)
{
	if (client == NULL || !client->sigrok_session.capture_owner_held) {
		return;
	}

	(void)linkr_debugger_logic_analyzer_stop_stream();
	linkr_debugger_ws_sigrok_burst_pool_abort(client->session_id,
		client->sigrok_stream_generation);
	(void)linkr_debugger_capture_arbiter_release(
		LINKR_DEBUGGER_CAPTURE_OWNER_SIGROK_LINKR);
	client->sigrok_session.capture_owner_held = false;
	if (client->sigrok_session.telemetry_pause_held) {
		linkr_debugger_ws_sigrok_telemetry_pause_release();
		client->sigrok_session.telemetry_pause_held = false;
	}
}

#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */
#endif /* LINKR_DEBUGGER_WS_POOL_HOST_TEST */

#ifndef LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST

struct sigrok_ws_stream_queue_item {
	struct sigrok_linkr_stream_queue_item frame;
	uint8_t state;
	uint8_t kind;
	bool burst_slot;
	bool burst_inflight;
	uint32_t owner_session_id;
	uint32_t owner_generation;
	uint8_t *data;
	size_t capacity;
};

struct sigrok_ws_stream_data_slot {
	struct sigrok_ws_stream_queue_item item;
	struct sigrok_ws_stream_data_slot *next;
};

struct sigrok_ws_stream_terminal_slot {
	struct sigrok_ws_stream_queue_item item;
};

struct sigrok_ws_stream_payload_storage {
	uint8_t data[LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_COUNT *
		((LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES + 3U) & ~3U)] __aligned(4);
	uint8_t terminal[LINKR_DEBUGGER_WS_SIGROK_TERMINAL_SLOT_BYTES] __aligned(4);
};

struct sigrok_ws_stream_slot_pool {
	struct k_spinlock lock;
	struct sigrok_ws_stream_data_slot data[LINKR_DEBUGGER_SIGROK_LINKR_STREAM_QDEPTH_LIMIT - 1U];
	struct sigrok_ws_stream_data_slot *head;
	struct sigrok_ws_stream_terminal_slot terminal;
	bool initialized;
	bool gate_closed;
};

struct sigrok_ws_burst_slot_pool {
	struct k_spinlock lock;
	struct k_sem free_sem;
	struct k_sem terminal_sem;
	struct sigrok_ws_stream_queue_item data[LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT];
	struct sigrok_ws_stream_queue_item terminal;
	uint32_t owner_session_id;
	uint32_t owner_generation;
	uint32_t source_generation;
	uint8_t open_leases;
	uint8_t inflight_frames;
	bool active;
	bool terminal_committed;
	bool source_decode_complete;
};

static struct sigrok_ws_burst_slot_pool sigrok_ws_burst_pool;
/* Never overlay the lock or a queue/lease node with DMA payload. */
#ifdef LINKR_DEBUGGER_WS_POOL_HOST_TEST
static struct sigrok_ws_stream_slot_pool sigrok_ws_stream_pool;
#else
/* Use alignment slack before the DMA arena. NOLOAD requires explicit init. */
static struct sigrok_ws_stream_slot_pool sigrok_ws_stream_pool
	Z_GENERIC_SECTION(.bss.pre_capture.sigrok_pool);
BUILD_ASSERT(sizeof(struct sigrok_ws_stream_slot_pool) == 1028U,
	"shared Sigrok pool metadata budget");
#endif

#define sigrok_ws_stream_storage \
	(*((struct sigrok_ws_stream_payload_storage *)linkr_debugger_capture_arena_sigrok_ws_pool()))

BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_SIGROK_WS_POOL_BYTES ==
	sizeof(struct sigrok_ws_stream_payload_storage),
	"Sigrok WS payload storage arena slice size mismatch");
BUILD_ASSERT(LINKR_DEBUGGER_CAPTURE_ARENA_SIGROK_WS_POOL_OFFSET %
	_Alignof(struct sigrok_ws_stream_payload_storage) == 0U,
	"Sigrok WS payload storage must retain its alignment");

BUILD_ASSERT((sizeof(struct sigrok_ws_stream_queue_item) +
	LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
	LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES) < LINKR_DEBUGGER_WS_SIGROK_QBYTES_LIMIT,
	"Sigrok WS terminal events must always be small enough for the byte cap");

static size_t sigrok_ws_stream_item_alloc_bytes(
	const struct sigrok_ws_stream_queue_item *item)
{
	return item == NULL ? 0U : item->frame.len;
}

static size_t sigrok_ws_stream_event_item_bytes(void)
{
	return LINKR_DEBUGGER_WS_SIGROK_TERMINAL_SLOT_BYTES;
}

static uint8_t *sigrok_ws_stream_payload(struct sigrok_ws_stream_queue_item *item)
{
	if (item == NULL || item->capacity <= SIGROK_WS_STREAM_PAYLOAD_OFFSET) {
		return NULL;
	}
	return item->data + SIGROK_WS_STREAM_PAYLOAD_OFFSET;
}

static size_t sigrok_ws_stream_payload_capacity(
	const struct sigrok_ws_stream_queue_item *item)
{
	return item == NULL || item->capacity <= SIGROK_WS_STREAM_PAYLOAD_OFFSET ?
		0U : item->capacity - SIGROK_WS_STREAM_PAYLOAD_OFFSET;
}

static size_t sigrok_ws_stream_encode_item(
	const struct sigrok_ws_stream_queue_item *item,
	uint8_t *out,
	size_t out_len)
{
	if (item == NULL || out == NULL || item->kind != SIGROK_WS_STREAM_ITEM_PREFRAMED ||
	    item->frame.len == 0U || item->frame.len > out_len) {
		return 0U;
	}
	memcpy(out, item->data, item->frame.len);
	return item->frame.len;
}

static void sigrok_ws_stream_pool_init_locked(void)
{
	if (sigrok_ws_stream_pool.initialized) {
		return;
	}

	memset(sigrok_ws_stream_pool.data, 0, sizeof(sigrok_ws_stream_pool.data));
	sigrok_ws_stream_pool.head = NULL;
	memset(&sigrok_ws_stream_pool.terminal.item, 0,
		sizeof(sigrok_ws_stream_pool.terminal.item));
	sigrok_ws_stream_pool.terminal.item.state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
	sigrok_ws_stream_pool.terminal.item.kind = SIGROK_WS_STREAM_ITEM_FREE;
	sigrok_ws_stream_pool.terminal.item.burst_slot = false;
	sigrok_ws_stream_pool.terminal.item.data = sigrok_ws_stream_storage.terminal;
	sigrok_ws_stream_pool.terminal.item.capacity = sizeof(sigrok_ws_stream_storage.terminal);
	sigrok_ws_stream_pool.initialized = true;
}

static bool sigrok_ws_stream_pool_all_free_locked(void)
{
	sigrok_ws_stream_pool_init_locked();
	return sigrok_ws_stream_pool.head == NULL &&
		sigrok_ws_stream_pool.terminal.item.state ==
		LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
}

static bool sigrok_ws_stream_pool_try_quiesce(void)
{
	bool all_free;
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_stream_pool.lock);

	all_free = sigrok_ws_stream_pool_all_free_locked();
	if (all_free) {
		/* Allocation and the final all-free check share this same lock. */
		sigrok_ws_stream_pool.gate_closed = true;
	}
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
	return all_free;
}

static void sigrok_ws_stream_pool_reinitialize_after_arena_resume(void)
{
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_stream_pool.lock);

	if (sigrok_ws_stream_pool.gate_closed) {
		/* No lease can survive a successful quiesce. Never clear the lock. */
		sigrok_ws_stream_pool.initialized = false;
		sigrok_ws_stream_pool_init_locked();
		sigrok_ws_stream_pool.gate_closed = false;
	}
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
}

static void sigrok_ws_stream_slot_release_locked(struct sigrok_ws_stream_queue_item *item)
{
	if (item == NULL || item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
		return;
	}

	if (item != &sigrok_ws_stream_pool.terminal.item) {
		struct sigrok_ws_stream_data_slot **link = &sigrok_ws_stream_pool.head;

		while (*link != NULL && &(*link)->item != item) {
			link = &(*link)->next;
		}
		if (*link != NULL) {
			*link = (*link)->next;
		}
	}
	item->frame.fifo_reserved = NULL;
	item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
	item->kind = SIGROK_WS_STREAM_ITEM_FREE;
	item->burst_slot = false;
	item->owner_session_id = 0U;
	item->owner_generation = 0U;
	item->frame.len = 0U;
}

static void sigrok_ws_burst_slot_release(struct sigrok_ws_stream_queue_item *item);

static void sigrok_ws_stream_pool_reset_client_queue(struct linkr_debugger_ws_client *client)
{
	struct sigrok_ws_stream_queue_item *item;
	k_spinlock_key_t key;

	if (client == NULL) {
		return;
	}

	key = k_spin_lock(&sigrok_ws_stream_pool.lock);
	sigrok_ws_stream_pool_init_locked();
	/* Invalidate before draining, atomically against acquire/commit. Producer
	 * and sender POPPED items remain held until their sole owner returns them.
	 */
	client->sigrok_stream_generation++;
	if (client->sigrok_stream_generation == 0U) {
		client->sigrok_stream_generation++;
	}
	while ((item = k_fifo_get(&client->sigrok_stream_fifo, K_NO_WAIT)) != NULL) {
		/* Capture stop may already have aborted the independent burst pool. */
		if (item->burst_slot) {
			sigrok_ws_burst_slot_release(item);
		} else {
			sigrok_ws_stream_slot_release_locked(item);
		}
	}
	atomic_set(&client->sigrok_stream_qdepth, 0);
	atomic_set(&client->sigrok_stream_qbytes, 0);
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
}

static bool sigrok_ws_burst_item_matches_locked(
	const struct sigrok_ws_stream_queue_item *item,
	uint32_t session_id,
	uint32_t generation)
{
	return item != NULL && item->burst_slot &&
		item->owner_session_id == session_id &&
		item->owner_generation == generation;
}

static void sigrok_ws_burst_pool_reset_items_locked(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(sigrok_ws_burst_pool.data); i++) {
		struct sigrok_ws_stream_queue_item *item = &sigrok_ws_burst_pool.data[i];

		memset(item, 0, sizeof(*item));
		item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
		item->kind = SIGROK_WS_STREAM_ITEM_FREE;
		item->burst_slot = true;
		item->data = linkr_debugger_capture_arena_burst_tx_slot((uint8_t)i);
		item->capacity = LINKR_DEBUGGER_CAPTURE_ARENA_BURST_TX_SLOT_BYTES;
	}
	memset(&sigrok_ws_burst_pool.terminal, 0, sizeof(sigrok_ws_burst_pool.terminal));
	sigrok_ws_burst_pool.terminal.state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
	sigrok_ws_burst_pool.terminal.kind = SIGROK_WS_STREAM_ITEM_FREE;
	sigrok_ws_burst_pool.terminal.burst_slot = true;
	sigrok_ws_burst_pool.terminal.data = linkr_debugger_capture_arena_burst_terminal();
	sigrok_ws_burst_pool.terminal.capacity = LINKR_DEBUGGER_CAPTURE_ARENA_BURST_TERMINAL_BYTES;
}

static void sigrok_ws_burst_pool_init(void)
{
	k_spinlock_key_t key;

	k_sem_init(&sigrok_ws_burst_pool.free_sem,
		LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT,
		LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT);
	k_sem_init(&sigrok_ws_burst_pool.terminal_sem, 0, 1);
	key = k_spin_lock(&sigrok_ws_burst_pool.lock);
	sigrok_ws_burst_pool_reset_items_locked();
	sigrok_ws_burst_pool.active = false;
	sigrok_ws_burst_pool.owner_session_id = 0U;
	sigrok_ws_burst_pool.owner_generation = 0U;
	sigrok_ws_burst_pool.source_generation = 0U;
	sigrok_ws_burst_pool.open_leases = 0U;
	sigrok_ws_burst_pool.inflight_frames = 0U;
	sigrok_ws_burst_pool.terminal_committed = false;
	sigrok_ws_burst_pool.source_decode_complete = false;
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
}

int linkr_debugger_ws_sigrok_burst_pool_begin(
	uint32_t session_id, uint32_t generation, uint32_t source_generation)
{
	k_spinlock_key_t key;

	if (session_id == 0U || generation == 0U || source_generation == 0U) {
		return -EINVAL;
	}
	key = k_spin_lock(&sigrok_ws_burst_pool.lock);
	if (sigrok_ws_burst_pool.active) {
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
		return -EBUSY;
	}
	sigrok_ws_burst_pool_reset_items_locked();
	sigrok_ws_burst_pool.active = true;
	sigrok_ws_burst_pool.owner_session_id = session_id;
	sigrok_ws_burst_pool.owner_generation = generation;
	sigrok_ws_burst_pool.source_generation = source_generation;
	sigrok_ws_burst_pool.open_leases = 0U;
	sigrok_ws_burst_pool.inflight_frames = 0U;
	sigrok_ws_burst_pool.terminal_committed = false;
	sigrok_ws_burst_pool.source_decode_complete = false;
	k_sem_reset(&sigrok_ws_burst_pool.free_sem);
	k_sem_reset(&sigrok_ws_burst_pool.terminal_sem);
	for (uint8_t i = 0U; i < LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT; i++) {
		k_sem_give(&sigrok_ws_burst_pool.free_sem);
	}
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
	return 0;
}

static bool sigrok_ws_burst_pool_active_for_client(
	const struct linkr_debugger_ws_client *client)
{
	bool active;
	k_spinlock_key_t key;

	if (client == NULL) {
		return false;
	}
	key = k_spin_lock(&sigrok_ws_burst_pool.lock);
	active = sigrok_ws_burst_pool.active &&
		sigrok_ws_burst_pool.owner_session_id == client->session_id &&
		sigrok_ws_burst_pool.owner_generation == client->sigrok_stream_generation;
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
	return active;
}

static struct sigrok_ws_stream_queue_item *sigrok_ws_burst_slot_acquire(
	struct linkr_debugger_ws_client *client, bool terminal)
{
	struct sigrok_ws_stream_queue_item *acquired = NULL;
	k_spinlock_key_t key;
	int64_t deadline;

	if (client == NULL || !sigrok_ws_burst_pool_active_for_client(client)) {
		return NULL;
	}
	deadline = k_uptime_get() + LINKR_DEBUGGER_WS_SIGROK_BURST_SLOT_WAIT_MS;

	if (!terminal) {
		if (k_sem_take(&sigrok_ws_burst_pool.free_sem,
		    K_MSEC(LINKR_DEBUGGER_WS_SIGROK_BURST_SLOT_WAIT_MS)) < 0) {
			return NULL;
		}
	} else {
		while (true) {
			bool ready;

			key = k_spin_lock(&sigrok_ws_burst_pool.lock);
			ready = sigrok_ws_burst_pool.active && client->connected &&
				sigrok_ws_burst_pool.owner_session_id == client->session_id &&
				sigrok_ws_burst_pool.owner_generation == client->sigrok_stream_generation &&
				!sigrok_ws_burst_pool.terminal_committed &&
				sigrok_ws_burst_pool.open_leases == 0U &&
				sigrok_ws_burst_pool.terminal.state ==
				LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
			k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
			if (ready) {
				break;
			}
			if (!client->connected || !sigrok_ws_burst_pool_active_for_client(client) ||
			    k_uptime_get() >= deadline) {
				return NULL;
			}
			(void)k_sem_take(&sigrok_ws_burst_pool.terminal_sem, K_MSEC(1));
		}
	}

	key = k_spin_lock(&sigrok_ws_burst_pool.lock);
	if (!sigrok_ws_burst_pool.active ||
	    !client->connected || sigrok_ws_burst_pool.owner_session_id != client->session_id ||
	    sigrok_ws_burst_pool.owner_generation != client->sigrok_stream_generation) {
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
		if (!terminal) {
			k_sem_give(&sigrok_ws_burst_pool.free_sem);
		}
		return NULL;
	}
	if (terminal) {
		if (!sigrok_ws_burst_pool.terminal_committed &&
		    sigrok_ws_burst_pool.open_leases == 0U &&
		    sigrok_ws_burst_pool.terminal.state ==
		    LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
			acquired = &sigrok_ws_burst_pool.terminal;
		}
	} else {
		for (size_t i = 0U; i < ARRAY_SIZE(sigrok_ws_burst_pool.data); i++) {
			struct sigrok_ws_stream_queue_item *item = &sigrok_ws_burst_pool.data[i];

			if (item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
				acquired = item;
				break;
			}
		}
	}
	if (acquired != NULL) {
		acquired->frame.fifo_reserved = NULL;
		acquired->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED;
		acquired->owner_session_id = client->session_id;
		acquired->owner_generation = client->sigrok_stream_generation;
		acquired->kind = SIGROK_WS_STREAM_ITEM_FREE;
		acquired->burst_slot = true;
		acquired->burst_inflight = false;
		acquired->frame.len = 0U;
		sigrok_ws_burst_pool.open_leases++;
	} else if (!terminal) {
		k_sem_give(&sigrok_ws_burst_pool.free_sem);
	}
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
	return acquired;
}

static void sigrok_ws_burst_slot_release_locked(struct sigrok_ws_stream_queue_item *item)
{
	bool was_data;

	if (item == NULL || item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
		return;
	}
	was_data = item != &sigrok_ws_burst_pool.terminal;
	item->frame.fifo_reserved = NULL;
	item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE;
	item->kind = SIGROK_WS_STREAM_ITEM_FREE;
	item->owner_session_id = 0U;
	item->owner_generation = 0U;
	item->frame.len = 0U;
	if (item->burst_inflight) {
		if (sigrok_ws_burst_pool.inflight_frames > 0U) {
			sigrok_ws_burst_pool.inflight_frames--;
		}
		item->burst_inflight = false;
	} else if (sigrok_ws_burst_pool.open_leases > 0U) {
		sigrok_ws_burst_pool.open_leases--;
	}
	if (was_data) {
		k_sem_give(&sigrok_ws_burst_pool.free_sem);
	}
	k_sem_give(&sigrok_ws_burst_pool.terminal_sem);
}

static void sigrok_ws_burst_slot_release(struct sigrok_ws_stream_queue_item *item)
{
	k_spinlock_key_t key;

	if (item == NULL) {
		return;
	}
	key = k_spin_lock(&sigrok_ws_burst_pool.lock);
	sigrok_ws_burst_slot_release_locked(item);
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
}

static bool sigrok_ws_burst_commit_allowed_locked(
	const struct linkr_debugger_ws_client *client,
	const struct sigrok_ws_stream_queue_item *item)
{
	return client != NULL && item != NULL &&
		sigrok_ws_burst_pool.active &&
		sigrok_ws_burst_pool.owner_session_id == client->session_id &&
		sigrok_ws_burst_pool.owner_generation == client->sigrok_stream_generation &&
		sigrok_ws_burst_item_matches_locked(item, client->session_id,
			client->sigrok_stream_generation) &&
		item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED;
}

bool linkr_debugger_ws_sigrok_burst_pool_source_done_and_drained(void)
{
	bool drained;
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_burst_pool.lock);

	drained = sigrok_ws_burst_pool.active &&
		sigrok_ws_burst_pool.source_decode_complete &&
		sigrok_ws_burst_pool.terminal_committed &&
		sigrok_ws_burst_pool.terminal.state ==
		LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE &&
		sigrok_ws_burst_pool.open_leases == 0U &&
		sigrok_ws_burst_pool.inflight_frames == 0U;
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
	return drained;
}

void linkr_debugger_ws_sigrok_burst_pool_mark_source_decode_complete(
	uint32_t source_generation)
{
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_burst_pool.lock);

	if (sigrok_ws_burst_pool.active &&
	    sigrok_ws_burst_pool.source_generation == source_generation) {
		sigrok_ws_burst_pool.source_decode_complete = true;
	}
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
}

void linkr_debugger_ws_sigrok_burst_pool_abort(uint32_t session_id, uint32_t generation)
{
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_burst_pool.lock);

	if (!sigrok_ws_burst_pool.active ||
	    sigrok_ws_burst_pool.owner_session_id != session_id ||
	    sigrok_ws_burst_pool.owner_generation != generation) {
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
		return;
	}
	sigrok_ws_burst_pool_reset_items_locked();
	sigrok_ws_burst_pool.active = false;
	sigrok_ws_burst_pool.owner_session_id = 0U;
	sigrok_ws_burst_pool.owner_generation = 0U;
	sigrok_ws_burst_pool.source_generation = 0U;
	sigrok_ws_burst_pool.open_leases = 0U;
	sigrok_ws_burst_pool.inflight_frames = 0U;
	sigrok_ws_burst_pool.terminal_committed = false;
	sigrok_ws_burst_pool.source_decode_complete = false;
	k_sem_reset(&sigrok_ws_burst_pool.free_sem);
	k_sem_reset(&sigrok_ws_burst_pool.terminal_sem);
	for (uint8_t i = 0U; i < LINKR_DEBUGGER_WS_SIGROK_BURST_DATA_SLOT_COUNT; i++) {
		k_sem_give(&sigrok_ws_burst_pool.free_sem);
	}
	k_sem_give(&sigrok_ws_burst_pool.terminal_sem);
	k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
}

/* Both transports pin a normal slot until send completion or abort. TCP
 * uses a separate FIFO and keeps its lease POPPED throughout, with no WS
 * owner. The same lock closes allocation before burst DMA can reuse bytes.
 */
static struct sigrok_ws_stream_queue_item *sigrok_stream_acquire(
	struct linkr_debugger_ws_client *client, bool terminal)
{
	struct sigrok_ws_stream_queue_item *item = NULL;
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_stream_pool.lock);

	sigrok_ws_stream_pool_init_locked();
	if (sigrok_ws_stream_pool.gate_closed || (client != NULL && !client->connected)) {
		goto out;
	}
	if (terminal) {
		item = &sigrok_ws_stream_pool.terminal.item;
		if (item->state != LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
			item = NULL;
		}
	} else {
		/* Address-ordered first fit. A producer always owns a full frame until
		 * commit; never move queued bytes or read a producer's pending len.
		 */
		struct sigrok_ws_stream_data_slot **link = &sigrok_ws_stream_pool.head;
		uint8_t *pos = sigrok_ws_stream_storage.data;
		uint8_t *end = pos + sizeof(sigrok_ws_stream_storage.data);

		while (*link != NULL) {
			struct sigrok_ws_stream_queue_item *used = &(*link)->item;

			if ((size_t)(used->data - pos) >= LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES) {
				break;
			}
			pos = used->data + ((used->capacity + 3U) & ~3U);
			link = &(*link)->next;
		}
		if ((size_t)(end - pos) < LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES) {
			goto out;
		}
		for (size_t i = 0; i < ARRAY_SIZE(sigrok_ws_stream_pool.data); i++) {
			if (sigrok_ws_stream_pool.data[i].item.state ==
			    LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_FREE) {
				sigrok_ws_stream_pool.data[i].next = *link;
				*link = &sigrok_ws_stream_pool.data[i];
				item = &(*link)->item;
				item->data = pos;
				item->capacity = LINKR_DEBUGGER_WS_SIGROK_DATA_SLOT_BYTES;
				break;
			}
		}
	}
	if (item != NULL) {
		item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED;
		if (client != NULL) {
			item->owner_session_id = client->session_id;
			item->owner_generation = client->sigrok_stream_generation;
		}
	}
out:
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
	return item;
}

static struct sigrok_ws_stream_queue_item *sigrok_ws_stream_slot_acquire(
	struct linkr_debugger_ws_client *client, bool terminal)
{
	if (client == NULL || client->session_id == 0U) {
		return NULL;
	}
	if (sigrok_ws_burst_pool_active_for_client(client)) {
		return sigrok_ws_burst_slot_acquire(client, terminal);
	}
	return sigrok_stream_acquire(client, terminal);
}

struct sigrok_linkr_stream_queue_item *linkr_sigrok_tcp_slot_acquire(bool terminal)
{
	struct sigrok_ws_stream_queue_item *item = sigrok_stream_acquire(NULL, terminal);

	return item != NULL ? &item->frame : NULL;
}

uint8_t *linkr_sigrok_tcp_slot_data(struct sigrok_linkr_stream_queue_item *frame)
{
	return ((struct sigrok_ws_stream_queue_item *)frame)->data;
}

static void sigrok_stream_trim_locked(struct sigrok_ws_stream_queue_item *item)
{
	if (item->frame.len != 0U && item->frame.len < item->capacity) {
		item->capacity = item->frame.len;
	}
}

void linkr_sigrok_tcp_slot_commit(struct sigrok_linkr_stream_queue_item *frame)
{
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_stream_pool.lock);

	sigrok_stream_trim_locked((struct sigrok_ws_stream_queue_item *)frame);
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
}

void linkr_sigrok_tcp_slot_release(struct sigrok_linkr_stream_queue_item *frame)
{
	k_spinlock_key_t key = k_spin_lock(&sigrok_ws_stream_pool.lock);

	sigrok_ws_stream_slot_release_locked((struct sigrok_ws_stream_queue_item *)frame);
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
}

static void sigrok_ws_stream_slot_release(struct sigrok_ws_stream_queue_item *item)
{
	k_spinlock_key_t key;

	if (item == NULL) {
		return;
	}
	if (item->burst_slot) {
		sigrok_ws_burst_slot_release(item);
		return;
	}

	key = k_spin_lock(&sigrok_ws_stream_pool.lock);
	sigrok_ws_stream_slot_release_locked(item);
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
}

#ifndef LINKR_DEBUGGER_WS_POOL_HOST_TEST
static void sigrok_ws_stream_wake_work_handler(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct linkr_debugger_ws_client *client = CONTAINER_OF(delayable,
		struct linkr_debugger_ws_client, sigrok_stream_wake_work);

	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	if (client->active && client->connected &&
	    atomic_get(&client->sigrok_stream_qdepth) > 0) {
		k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_STREAM_DATA);
	}
}

static void sigrok_ws_stream_cancel_deferred_wake(struct linkr_debugger_ws_client *client)
{
	if (client == NULL) {
		return;
	}
	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	(void)k_work_cancel_delayable(&client->sigrok_stream_wake_work);
}

static void sigrok_ws_stream_cancel_deferred_wake_sync(struct linkr_debugger_ws_client *client)
{
	struct k_work_sync sync;

	if (client == NULL) {
		return;
	}
	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	(void)k_work_cancel_delayable_sync(&client->sigrok_stream_wake_work, &sync);
}

static void sigrok_ws_stream_apply_wake_policy(struct linkr_debugger_ws_client *client,
	bool urgent)
{
	uint32_t qdepth;
	enum linkr_debugger_sigrok_linkr_stream_wake_action action;

	if (client == NULL) {
		return;
	}
	qdepth = (uint32_t)atomic_get(&client->sigrok_stream_qdepth);
	action = linkr_debugger_sigrok_linkr_stream_wake_policy(qdepth, urgent,
		atomic_get(&client->sigrok_stream_deferred_wake_pending) != 0,
		LINKR_DEBUGGER_SIGROK_LINKR_STREAM_WAKE_QDEPTH);
	switch (action) {
	case LINKR_DEBUGGER_SIGROK_LINKR_STREAM_WAKE_NOW:
		sigrok_ws_stream_cancel_deferred_wake(client);
		k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_STREAM_DATA);
		break;
	case LINKR_DEBUGGER_SIGROK_LINKR_STREAM_WAKE_DELAY:
		if (atomic_cas(&client->sigrok_stream_deferred_wake_pending, 0, 1)) {
			(void)k_work_reschedule(&client->sigrok_stream_wake_work,
				K_MSEC(LINKR_DEBUGGER_SIGROK_LINKR_STREAM_WAKE_TIMEOUT_MS));
		}
		break;
	case LINKR_DEBUGGER_SIGROK_LINKR_STREAM_WAKE_DEFER:
	default:
		break;
	}
}

static size_t sigrok_ws_stream_qbytes(const struct linkr_debugger_ws_client *client)
{
	atomic_val_t value = atomic_get(&client->sigrok_stream_qbytes);

	return value < 0 ? 0U : (size_t)value;
}

static void sigrok_ws_stream_metrics_reset(struct linkr_debugger_ws_client *client)
{
	k_spinlock_key_t key;

	if (client == NULL) {
		return;
	}
	key = k_spin_lock(&client->sigrok_stream_metrics_lock);
	linkr_debugger_sigrok_linkr_ws_transport_metrics_reset(&client->sigrok_stream_metrics);
	k_spin_unlock(&client->sigrok_stream_metrics_lock, key);
}

static void sigrok_ws_stream_metrics_snapshot(struct linkr_debugger_ws_client *client,
	struct linkr_debugger_sigrok_linkr_ws_transport_metrics *out)
{
	k_spinlock_key_t key;

	if (client == NULL || out == NULL) {
		return;
	}
	key = k_spin_lock(&client->sigrok_stream_metrics_lock);
	*out = client->sigrok_stream_metrics;
	k_spin_unlock(&client->sigrok_stream_metrics_lock, key);
}

static void sigrok_ws_stream_metrics_update_enqueue(struct linkr_debugger_ws_client *client,
	uint32_t qdepth, size_t qbytes)
{
	k_spinlock_key_t key;

	if (client == NULL) {
		return;
	}
	key = k_spin_lock(&client->sigrok_stream_metrics_lock);
	linkr_debugger_sigrok_linkr_ws_transport_metrics_update_enqueue(
		&client->sigrok_stream_metrics, qdepth, qbytes);
	k_spin_unlock(&client->sigrok_stream_metrics_lock, key);
}

static void sigrok_ws_stream_metrics_update_drain(struct linkr_debugger_ws_client *client,
	uint64_t duration_us, uint32_t items, size_t bytes)
{
	k_spinlock_key_t key;

	if (client == NULL) {
		return;
	}
	key = k_spin_lock(&client->sigrok_stream_metrics_lock);
	linkr_debugger_sigrok_linkr_ws_transport_metrics_update_drain(
		&client->sigrok_stream_metrics, duration_us, items, bytes);
	k_spin_unlock(&client->sigrok_stream_metrics_lock, key);
}

static void sigrok_ws_stream_metrics_update_send(struct linkr_debugger_ws_client *client,
	uint64_t duration_us, uint8_t frames, size_t bytes)
{
	k_spinlock_key_t key;

	if (client == NULL) {
		return;
	}
	key = k_spin_lock(&client->sigrok_stream_metrics_lock);
	linkr_debugger_sigrok_linkr_ws_transport_metrics_update_send(
		&client->sigrok_stream_metrics, duration_us, frames, bytes);
	k_spin_unlock(&client->sigrok_stream_metrics_lock, key);
}

static void sigrok_ws_stream_log_transport_metrics(struct linkr_debugger_ws_client *client,
	const char *reason, int status, uint32_t sequence)
{
	struct linkr_debugger_sigrok_linkr_ws_transport_metrics metrics;

	if (client == NULL) {
		return;
	}
	memset(&metrics, 0, sizeof(metrics));
	sigrok_ws_stream_metrics_snapshot(client, &metrics);
	LOG_WRN("sigrok ws transport metrics: reason=%s status=%d seq=%u qdepth=%ld "
		"qbytes=%u max_qdepth=%u max_qbytes=%u max_drain_us=%llu "
		"max_drain_items=%u max_drain_bytes=%u max_send_us=%llu "
		"max_send_frames=%u max_send_bytes=%u state=%d sample_index=%u emitted=%u",
		reason == NULL ? "unknown" : reason, status, sequence,
		(long)atomic_get(&client->sigrok_stream_qdepth),
		(unsigned int)sigrok_ws_stream_qbytes(client), metrics.max_qdepth,
		(unsigned int)metrics.max_qbytes,
		(unsigned long long)metrics.max_drain_us, metrics.max_drain_items,
		(unsigned int)metrics.max_drain_bytes,
		(unsigned long long)metrics.max_send_us, metrics.max_send_frames,
		(unsigned int)metrics.max_send_bytes, client->sigrok_session.state,
		client->sigrok_session.sample_index, client->sigrok_session.emitted_samples);
}

#endif /* LINKR_DEBUGGER_WS_POOL_HOST_TEST */

static void sigrok_ws_stream_qbytes_add(struct linkr_debugger_ws_client *client,
	size_t bytes)
{
	if (bytes > 0U) {
		(void)atomic_add(&client->sigrok_stream_qbytes, (atomic_val_t)bytes);
	}
}

static void sigrok_ws_stream_qbytes_sub(struct linkr_debugger_ws_client *client,
	size_t bytes)
{
	if (bytes == 0U) {
		return;
	}

	while (true) {
		atomic_val_t current = atomic_get(&client->sigrok_stream_qbytes);
		atomic_val_t next = current > (atomic_val_t)bytes ?
			current - (atomic_val_t)bytes : 0;

		if (atomic_cas(&client->sigrok_stream_qbytes, current, next)) {
			return;
		}
	}
}

/* A normal producer token is exclusive until commit succeeds or abort returns it.
 * Reset never reclaims POPPED nodes, and a rejected commit never releases one:
 * the producer's subsequent abort must not race a new lease of the same node.
 */
static bool sigrok_ws_stream_slot_commit_allowed_locked(
	const struct linkr_debugger_ws_client *client,
	const struct sigrok_ws_stream_queue_item *item)
{
	return !sigrok_ws_stream_pool.gate_closed && client->connected &&
		linkr_debugger_sigrok_linkr_ws_slot_commit_allowed(item->state,
			item->owner_session_id, item->owner_generation, client->session_id,
			client->sigrok_stream_generation);
}

static bool sigrok_ws_stream_slot_has_lease(struct linkr_debugger_ws_client *client,
	struct sigrok_ws_stream_queue_item *item)
{
	bool allowed;
	k_spinlock_key_t key;

	if (client == NULL || item == NULL) {
		return false;
	}
	if (item->burst_slot) {
		key = k_spin_lock(&sigrok_ws_burst_pool.lock);
		allowed = sigrok_ws_burst_commit_allowed_locked(client, item);
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
	} else {
		key = k_spin_lock(&sigrok_ws_stream_pool.lock);
		allowed = sigrok_ws_stream_slot_commit_allowed_locked(client, item);
		k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
	}
	return allowed;
}

static void sigrok_ws_stream_free_accounted_item(struct linkr_debugger_ws_client *client,
	struct sigrok_ws_stream_queue_item *item)
{
	ARG_UNUSED(client);

	if (item == NULL) {
		return;
	}
	sigrok_ws_stream_slot_release(item);
}

static bool sigrok_ws_stream_put_accounted_item(struct linkr_debugger_ws_client *client,
	struct sigrok_ws_stream_queue_item *item)
{
	k_spinlock_key_t key;
	bool allowed;

	if (client == NULL || item == NULL) {
		return false;
	}

	if (item->burst_slot) {
		key = k_spin_lock(&sigrok_ws_burst_pool.lock);
		allowed = sigrok_ws_burst_commit_allowed_locked(client, item);
		if (!allowed) {
			if (item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED) {
				sigrok_ws_burst_slot_release_locked(item);
			}
			k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
			return false;
		}
		if (sigrok_ws_burst_pool.open_leases > 0U) {
			sigrok_ws_burst_pool.open_leases--;
		}
		item->burst_inflight = true;
		sigrok_ws_burst_pool.inflight_frames++;
		if (item == &sigrok_ws_burst_pool.terminal) {
			sigrok_ws_burst_pool.terminal_committed = true;
		}
		if (sigrok_ws_burst_pool.open_leases == 0U) {
			k_sem_give(&sigrok_ws_burst_pool.terminal_sem);
		}
		item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_QUEUED;
		sigrok_ws_stream_qbytes_add(client, sigrok_ws_stream_item_alloc_bytes(item));
		atomic_inc(&client->sigrok_stream_qdepth);
		k_fifo_put(&client->sigrok_stream_fifo, item);
		sigrok_ws_stream_metrics_update_enqueue(client,
			(uint32_t)atomic_get(&client->sigrok_stream_qdepth),
			sigrok_ws_stream_qbytes(client));
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
		return true;
	}

	key = k_spin_lock(&sigrok_ws_stream_pool.lock);
	allowed = sigrok_ws_stream_slot_commit_allowed_locked(client, item);
	if (!allowed) {
		k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
		return false;
	}
	sigrok_stream_trim_locked(item);
	item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_QUEUED;
	sigrok_ws_stream_qbytes_add(client, sigrok_ws_stream_item_alloc_bytes(item));
	atomic_inc(&client->sigrok_stream_qdepth);
	k_fifo_put(&client->sigrok_stream_fifo, item);
	sigrok_ws_stream_metrics_update_enqueue(client,
		(uint32_t)atomic_get(&client->sigrok_stream_qdepth),
		sigrok_ws_stream_qbytes(client));
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
	return true;
}

static struct sigrok_ws_stream_queue_item *sigrok_ws_stream_pop_accounted_item(
	struct linkr_debugger_ws_client *client)
{
	struct sigrok_ws_stream_queue_item *item;
	k_spinlock_key_t key;

	if (sigrok_ws_burst_pool_active_for_client(client)) {
		key = k_spin_lock(&sigrok_ws_burst_pool.lock);
		item = k_fifo_get(&client->sigrok_stream_fifo, K_NO_WAIT);
		if (item != NULL) {
			atomic_val_t qdepth = atomic_get(&client->sigrok_stream_qdepth);

			if (item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_QUEUED) {
				item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED;
			}
			sigrok_ws_stream_qbytes_sub(client, sigrok_ws_stream_item_alloc_bytes(item));
			if (qdepth > 0) {
				atomic_dec(&client->sigrok_stream_qdepth);
			} else {
				atomic_set(&client->sigrok_stream_qdepth, 0);
			}
		}
		k_spin_unlock(&sigrok_ws_burst_pool.lock, key);
		return item;
	}

	key = k_spin_lock(&sigrok_ws_stream_pool.lock);
	item = k_fifo_get(&client->sigrok_stream_fifo, K_NO_WAIT);
	if (item != NULL) {
		atomic_val_t qdepth = atomic_get(&client->sigrok_stream_qdepth);

		if (item->state == LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_QUEUED) {
			item->state = LINKR_DEBUGGER_SIGROK_LINKR_WS_SLOT_POPPED;
		}
		sigrok_ws_stream_qbytes_sub(client, sigrok_ws_stream_item_alloc_bytes(item));
		if (qdepth > 0) {
			atomic_dec(&client->sigrok_stream_qdepth);
		} else {
			atomic_set(&client->sigrok_stream_qdepth, 0);
		}
	}
	k_spin_unlock(&sigrok_ws_stream_pool.lock, key);
	return item;
}

static void sigrok_ws_stream_drain_and_invalidate_queue(struct linkr_debugger_ws_client *client)
{
	struct sigrok_ws_stream_queue_item *item;
	uint32_t old_generation = client->sigrok_stream_generation;

	if (sigrok_ws_burst_pool_active_for_client(client)) {
		while ((item = sigrok_ws_stream_pop_accounted_item(client)) != NULL) {
			sigrok_ws_stream_free_accounted_item(client, item);
		}
		client->sigrok_stream_generation++;
		if (client->sigrok_stream_generation == 0U) {
			client->sigrok_stream_generation++;
		}
		atomic_set(&client->sigrok_stream_qdepth, 0);
		atomic_set(&client->sigrok_stream_qbytes, 0);
	} else {
		sigrok_ws_stream_pool_reset_client_queue(client);
	}
	linkr_debugger_ws_sigrok_burst_pool_abort(client->session_id, old_generation);
}

static void sigrok_ws_stream_reset_queue(struct linkr_debugger_ws_client *client)
{
	if (client == NULL) {
		return;
	}
	sigrok_ws_stream_cancel_deferred_wake_sync(client);
	sigrok_ws_stream_drain_and_invalidate_queue(client);
	atomic_set(&client->sigrok_stream_dropped, 0);
	atomic_set(&client->sigrok_stream_stop_pending, 0);
	atomic_set(&client->sigrok_stream_abort_pending, 0);
	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	client->sigrok_rate_window_ms = k_uptime_get();
	client->sigrok_rate_used = 0;
	client->sigrok_stream_slow_send_logs = 0U;
	sigrok_ws_stream_metrics_reset(client);
}

static int sigrok_ws_disconnect_after_send_failure(struct linkr_debugger_ws_client *client,
	int send_error)
{
	if (client != NULL) {
		client->connected = false;
		sigrok_ws_release_capture_if_held(client);
		sigrok_ws_stream_reset_queue(client);
	}

	return send_error;
}

static void sigrok_ws_stream_clear_stale_queue(struct linkr_debugger_ws_client *client)
{
	sigrok_ws_stream_cancel_deferred_wake_sync(client);
	sigrok_ws_stream_drain_and_invalidate_queue(client);
	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	atomic_set(&client->sigrok_stream_abort_pending, 0);
}

#ifndef LINKR_DEBUGGER_WS_POOL_HOST_TEST
static void sigrok_ws_mark_stop_pending(struct linkr_debugger_ws_client *client)
{
	atomic_set(&client->sigrok_stream_stop_pending, 1);
}

static void sigrok_ws_mark_abort_pending(struct linkr_debugger_ws_client *client)
{
	atomic_set(&client->sigrok_stream_abort_pending, 1);
	atomic_set(&client->sigrok_stream_stop_pending, 1);
}

static void sigrok_ws_stop_capture_if_pending(struct linkr_debugger_ws_client *client)
{
	if (client == NULL) {
		return;
	}
	if (atomic_cas(&client->sigrok_stream_abort_pending, 1, 0)) {
		atomic_set(&client->sigrok_stream_stop_pending, 0);
		sigrok_ws_release_capture_if_held(client);
		return;
	}
	if (!atomic_cas(&client->sigrok_stream_stop_pending, 1, 0)) {
		return;
	}
	if (sigrok_ws_burst_pool_active_for_client(client) &&
	    !linkr_debugger_ws_sigrok_burst_pool_source_done_and_drained()) {
		atomic_set(&client->sigrok_stream_stop_pending, 1);
		if (linkr_debugger_ws_sigrok_burst_pool_source_done_and_drained() ||
		    atomic_get(&client->sigrok_stream_qdepth) > 0 ||
		    !k_fifo_is_empty(&client->sigrok_stream_fifo)) {
			k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_STREAM_DATA);
		}
		return;
	}
	sigrok_ws_release_capture_if_held(client);
}

static int sigrok_ws_send_terminal_overrun_event(struct linkr_debugger_ws_client *client)
{
	uint8_t ev_buf[LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
		LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES];
	struct linkr_debugger_sigrok_linkr_header ev_hdr;
	struct linkr_debugger_sigrok_linkr_event ev = {
		.session_id = client->sigrok_session.active_session_id,
		.type_detail = (uint8_t)LINKR_DEBUGGER_SIGROK_LINKR_EVENT_OVERRUN,
		.sample_index = client->sigrok_session.sample_index,
	};
	size_t ev_len;

	ev_len = linkr_debugger_sigrok_linkr_encode_event(&ev,
		ev_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES,
		sizeof(ev_buf) - LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES);
	linkr_debugger_sigrok_linkr_init_response_header(&ev_hdr,
		LINKR_DEBUGGER_SIGROK_LINKR_FRAME_EVENT, 0U, (uint16_t)ev_len);
	(void)linkr_debugger_sigrok_linkr_encode_header(&ev_hdr, ev_buf, sizeof(ev_buf));
	ev_len += LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;

	return websocket_send_msg(client->ws_sock, ev_buf, ev_len,
		WEBSOCKET_OPCODE_DATA_BINARY, false, true,
		LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
}

static int sigrok_ws_send_terminal_error_event(struct linkr_debugger_ws_client *client)
{
	uint8_t ev_buf[LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
		LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES];
	struct linkr_debugger_sigrok_linkr_header ev_hdr;
	struct linkr_debugger_sigrok_linkr_event ev = {
		.session_id = client->sigrok_session.active_session_id,
		.type_detail = (uint8_t)LINKR_DEBUGGER_SIGROK_LINKR_EVENT_ERROR,
		.sample_index = client->sigrok_session.sample_index,
	};
	size_t ev_len;

	ev_len = linkr_debugger_sigrok_linkr_encode_event(&ev,
		ev_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES,
		sizeof(ev_buf) - LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES);
	linkr_debugger_sigrok_linkr_init_response_header(&ev_hdr,
		LINKR_DEBUGGER_SIGROK_LINKR_FRAME_EVENT, 0U, (uint16_t)ev_len);
	(void)linkr_debugger_sigrok_linkr_encode_header(&ev_hdr, ev_buf, sizeof(ev_buf));
	ev_len += LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;

	return websocket_send_msg(client->ws_sock, ev_buf, ev_len,
		WEBSOCKET_OPCODE_DATA_BINARY, false, true,
		LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
}

static void sigrok_ws_terminalize_failed_stream(struct linkr_debugger_ws_client *client,
	int send_error)
{
	sigrok_ws_stream_log_transport_metrics(client, "failed_stream", send_error, 0U);
	if (linkr_debugger_sigrok_linkr_should_emit_local_terminal_event(
	    client->connected, send_error)) {
		int64_t started_ticks = k_uptime_ticks();
		int ret = sigrok_ws_send_terminal_overrun_event(client);
		uint64_t duration_us = k_ticks_to_us_floor64(k_uptime_ticks() - started_ticks);
		sigrok_ws_stream_metrics_update_send(client, duration_us, 1U,
			LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
			LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES);

		if (ret < 0) {
			client->connected = false;
		}
		LOG_WRN("sigrok ws terminal overrun send: batch_frames=1 len=%u qdepth=%ld "
			"qbytes=%u "
			"duration_us=%llu ret=%d rate_used=%d",
			(unsigned int)(LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
				LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES),
			(long)atomic_get(&client->sigrok_stream_qdepth),
			(unsigned int)sigrok_ws_stream_qbytes(client),
			(unsigned long long)duration_us, ret,
			client->sigrok_rate_used);
	}
	sigrok_ws_mark_abort_pending(client);
	if (client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING ||
	    client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_ARMED) {
		client->sigrok_session.state = LINKR_DEBUGGER_SIGROK_LINKR_SESSION_CONFIGURED;
	}
	sigrok_ws_stream_clear_stale_queue(client);
	sigrok_ws_stop_capture_if_pending(client);
}

static int linkr_debugger_ws_handle_sigrok_binary(struct linkr_debugger_ws_client *client,
						  const uint8_t *data, size_t len)
{
	uint8_t *sigrok_resp_buf = client->tx_buffer;
	uint8_t *tx_payload = sigrok_resp_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;
	size_t tx_payload_capacity = sizeof(client->tx_buffer) -
		LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;
	size_t offset = 0U;

	if (len < LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES) {
		return -EINVAL;
	}

	while (offset < len) {
		struct linkr_debugger_sigrok_linkr_request request;
		struct linkr_debugger_sigrok_linkr_header response_header;
		struct linkr_debugger_sigrok_linkr_action_result action;
		struct linkr_debugger_sigrok_linkr_start_prepare prepare;
		bool disconnect_required = false;
		size_t tx_payload_len = 0U;
		size_t next_offset = offset;
		int ret;

		ret = linkr_debugger_sigrok_linkr_decode_next_request_frame(data, len,
			offset, &request, &next_offset, &disconnect_required, NULL);
		if (ret < 0) {
			return ret;
		}

		if (linkr_debugger_sigrok_linkr_tcp_active()) {
			struct linkr_debugger_sigrok_linkr_error error_resp;
			uint8_t error_buf[LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
				LINKR_DEBUGGER_SIGROK_LINKR_ERROR_BYTES];
			size_t error_len;
			struct linkr_debugger_sigrok_linkr_header error_header;

			error_resp.error_code = LINKR_DEBUGGER_SIGROK_LINKR_ERROR_BUSY;
			error_resp.detail = 0;
			error_len = linkr_debugger_sigrok_linkr_encode_error(&error_resp,
				error_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES,
				sizeof(error_buf) - LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES);

			linkr_debugger_sigrok_linkr_init_response_header(&error_header,
				LINKR_DEBUGGER_SIGROK_LINKR_FRAME_ERROR, request.header.id,
				(uint16_t)error_len);
			(void)linkr_debugger_sigrok_linkr_encode_header(&error_header,
				error_buf, sizeof(error_buf));
			error_len += LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;

			ret = websocket_send_msg(client->ws_sock, error_buf, error_len,
				WEBSOCKET_OPCODE_DATA_BINARY, false, true,
				LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
			if (ret < 0) {
				return sigrok_ws_disconnect_after_send_failure(client, ret);
			}
			offset = next_offset;
			continue;
		}

		if (request.header.type == LINKR_DEBUGGER_SIGROK_LINKR_FRAME_HELLO_REQ) {
			sigrok_ws_release_capture_if_held(client);
			sigrok_ws_stream_reset_queue(client);
		}

		linkr_debugger_sigrok_linkr_start_prepare_reset(&prepare);
		ret = linkr_debugger_sigrok_linkr_handle_request(
			&client->sigrok_session,
			linkr_debugger_capture_arbiter_owner(),
			&request,
			&response_header,
			tx_payload, tx_payload_capacity,
			&tx_payload_len,
			&action,
			&disconnect_required);
		if (ret < 0) {
			return ret;
		}

		if (action.capture_action == LINKR_DEBUGGER_SIGROK_LINKR_CAPTURE_ACTION_STOP) {
			sigrok_ws_release_capture_if_held(client);
			sigrok_ws_stream_reset_queue(client);
		}
		if (action.capture_action == LINKR_DEBUGGER_SIGROK_LINKR_CAPTURE_ACTION_PREPARE_IMMEDIATE ||
		    action.capture_action == LINKR_DEBUGGER_SIGROK_LINKR_CAPTURE_ACTION_PREPARE_ARMED) {
			struct linkr_debugger_la_packed_burst_plan burst_plan;
			bool packed_burst = linkr_debugger_sigrok_linkr_packed_burst_plan(
				&client->sigrok_session.config, &burst_plan) == 0;
			uint8_t bytes_per_sample = packed_burst ? burst_plan.bytes_per_sample :
				linkr_debugger_sigrok_linkr_bytes_per_sample(
					client->sigrok_session.config.channel_mask);
			enum linkr_debugger_la_stream_payload_format format = packed_burst ?
				LINKR_DEBUGGER_LA_STREAM_PAYLOAD_PACKED_LE_BYTES :
				linkr_debugger_sigrok_linkr_stream_payload_format(
					client->sigrok_session.config.channel_mask);
			struct linkr_debugger_la_stream_sink sink = {
				.format = format,
				.bytes_per_sample = bytes_per_sample,
				.max_chunk_samples = packed_burst ?
					linkr_debugger_sigrok_linkr_packed_burst_max_chunk_samples(
						bytes_per_sample) :
					(format == LINKR_DEBUGGER_LA_STREAM_PAYLOAD_SINGLE_BITS ?
					 LINKR_DEBUGGER_LA_STREAM_MAX_SINGLE_BITS_CHUNK_SAMPLES :
					 LINKR_DEBUGGER_SIGROK_LINKR_MAX_DATA_BYTES /
					 bytes_per_sample),
				.lease = sigrok_ws_stream_sink_lease,
				.commit = sigrok_ws_stream_sink_commit,
				.abort = sigrok_ws_stream_sink_abort,
				.terminal = sigrok_ws_stream_sink_terminal,
				.user_data = client,
			};

			sigrok_ws_stream_reset_queue(client);
			client->sigrok_session.sample_index = 0U;
			client->sigrok_session.emitted_samples = 0U;
			ret = linkr_debugger_sigrok_linkr_start_prepare_capture(&prepare,
				&client->sigrok_session, true, client->session_id,
				client->sigrok_stream_generation,
				client->sigrok_stream_generation, &sink);
			if (ret < 0) {
				enum linkr_debugger_sigrok_linkr_error_code error_code =
					linkr_debugger_sigrok_linkr_start_error_code(ret, false);

				linkr_debugger_sigrok_linkr_rollback_start_failure(
					&client->sigrok_session, &action);
				linkr_debugger_sigrok_linkr_build_error_response(&request,
					&response_header, tx_payload, tx_payload_capacity,
					error_code, (uint16_t)(-ret), &tx_payload_len);
			}
		}

		size_t resp_len;

		resp_len = linkr_debugger_sigrok_linkr_encode_header(&response_header,
			sigrok_resp_buf, sizeof(client->tx_buffer));
		if (tx_payload_len > 0) {
			resp_len += tx_payload_len;
		}

		ret = websocket_send_msg(client->ws_sock, sigrok_resp_buf, resp_len,
				 WEBSOCKET_OPCODE_DATA_BINARY, false, true,
				 LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
		if (ret < 0) {
			linkr_debugger_sigrok_linkr_start_prepare_cancel(&prepare,
				&client->sigrok_session);
			return sigrok_ws_disconnect_after_send_failure(client, ret);
		}
		if (prepare.state == LINKR_DEBUGGER_SIGROK_LINKR_START_PREPARE_PREPARED) {
			ret = linkr_debugger_sigrok_linkr_start_prepare_mark_response_sent(
				&prepare);
			if (ret < 0) {
				linkr_debugger_sigrok_linkr_start_prepare_cancel(&prepare,
					&client->sigrok_session);
				ret = sigrok_ws_send_terminal_error_event(client);
				if (ret < 0) {
					return sigrok_ws_disconnect_after_send_failure(client, ret);
				}
				offset = next_offset;
				continue;
			}
		}

		if (action.has_event) {
			uint8_t event_buf[LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES +
				LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES];
			size_t event_len;
			struct linkr_debugger_sigrok_linkr_header event_header;

			event_len = linkr_debugger_sigrok_linkr_encode_event(&action.event,
				event_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES,
				sizeof(event_buf) - LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES);
			linkr_debugger_sigrok_linkr_init_response_header(&event_header,
				LINKR_DEBUGGER_SIGROK_LINKR_FRAME_EVENT, 0U, (uint16_t)event_len);
			(void)linkr_debugger_sigrok_linkr_encode_header(&event_header,
				event_buf, sizeof(event_buf));
			event_len += LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;

			ret = websocket_send_msg(client->ws_sock, event_buf, event_len,
					 WEBSOCKET_OPCODE_DATA_BINARY, false, true,
					 LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
			if (ret < 0) {
				linkr_debugger_sigrok_linkr_start_prepare_cancel(&prepare,
					&client->sigrok_session);
				return sigrok_ws_disconnect_after_send_failure(client, ret);
			}
			if (prepare.state == LINKR_DEBUGGER_SIGROK_LINKR_START_PREPARE_PREPARED &&
			    action.event.type_detail ==
			    (uint8_t)LINKR_DEBUGGER_SIGROK_LINKR_EVENT_ARMED) {
				ret = linkr_debugger_sigrok_linkr_start_prepare_mark_armed_event_sent(
					&prepare);
				if (ret < 0) {
					linkr_debugger_sigrok_linkr_start_prepare_cancel(&prepare,
						&client->sigrok_session);
					ret = sigrok_ws_send_terminal_error_event(client);
					if (ret < 0) {
						return sigrok_ws_disconnect_after_send_failure(client, ret);
					}
					offset = next_offset;
					continue;
				}
			}
		}

		if (prepare.state == LINKR_DEBUGGER_SIGROK_LINKR_START_PREPARE_PREPARED) {
			ret = linkr_debugger_sigrok_linkr_start_prepare_go(&prepare,
				&client->sigrok_session);
			if (ret < 0) {
				ret = sigrok_ws_send_terminal_error_event(client);
				if (ret < 0) {
					return sigrok_ws_disconnect_after_send_failure(client, ret);
				}
			}
		}

		if (disconnect_required) {
			return -ECONNRESET;
		}

		offset = next_offset;
	}

	return 0;
}

static bool sigrok_ws_queue_event_at(struct linkr_debugger_ws_client *client,
					    enum linkr_debugger_sigrok_linkr_event_type event_type,
					    uint32_t sample_index)
{
	uint8_t ev_buf[LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES + LINKR_DEBUGGER_SIGROK_LINKR_EVENT_BYTES];
	size_t ev_len;
	struct linkr_debugger_sigrok_linkr_header ev_hdr;
	struct linkr_debugger_sigrok_linkr_event ev = {
		.session_id = client->sigrok_session.active_session_id,
		.type_detail = (uint8_t)event_type,
		.sample_index = sample_index,
	};
	struct sigrok_ws_stream_queue_item *ev_item;
	bool terminal = event_type == LINKR_DEBUGGER_SIGROK_LINKR_EVENT_STOPPED ||
		event_type == LINKR_DEBUGGER_SIGROK_LINKR_EVENT_OVERRUN ||
		event_type == LINKR_DEBUGGER_SIGROK_LINKR_EVENT_ERROR;

	ev_len = linkr_debugger_sigrok_linkr_encode_event(&ev,
		ev_buf + LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES,
		sizeof(ev_buf) - LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES);
	linkr_debugger_sigrok_linkr_init_response_header(&ev_hdr,
		LINKR_DEBUGGER_SIGROK_LINKR_FRAME_EVENT, 0U, (uint16_t)ev_len);
	(void)linkr_debugger_sigrok_linkr_encode_header(&ev_hdr, ev_buf, sizeof(ev_buf));
	ev_len += LINKR_DEBUGGER_SIGROK_LINKR_HEADER_BYTES;

	ev_item = sigrok_ws_stream_slot_acquire(client, terminal);
	if (ev_item == NULL) {
		atomic_inc(&client->sigrok_stream_dropped);
		return false;
	}
	if (ev_len > ev_item->capacity ||
	    !linkr_debugger_sigrok_linkr_stream_queue_bytes_has_capacity(
	    sigrok_ws_stream_qbytes(client), ev_len, LINKR_DEBUGGER_WS_SIGROK_QBYTES_LIMIT,
	    false, 0U)) {
		atomic_inc(&client->sigrok_stream_dropped);
		sigrok_ws_stream_slot_release(ev_item);
		return false;
	}
	ev_item->frame.len = ev_len;
	ev_item->kind = SIGROK_WS_STREAM_ITEM_PREFRAMED;
	memcpy(ev_item->data, ev_buf, ev_len);
	if (!sigrok_ws_stream_put_accounted_item(client, ev_item)) {
		/* Normal commit rejection retains the caller's lease. The independent
		 * burst path retains its existing rejection/release behavior.
		 */
		if (!ev_item->burst_slot) {
			sigrok_ws_stream_slot_release(ev_item);
		}
		return false;
	}
	return true;
}

static bool sigrok_ws_queue_event(struct linkr_debugger_ws_client *client,
					 enum linkr_debugger_sigrok_linkr_event_type event_type)
{
	return client != NULL && sigrok_ws_queue_event_at(client, event_type,
		client->sigrok_session.sample_index);
}

static enum linkr_debugger_la_stream_payload_format
sigrok_ws_stream_sink_payload_format(
	const struct linkr_debugger_sigrok_linkr_session *session)
{
	struct linkr_debugger_la_packed_burst_plan burst_plan;

	if (session != NULL &&
	    linkr_debugger_sigrok_linkr_packed_burst_plan(&session->config, &burst_plan) == 0) {
		return LINKR_DEBUGGER_LA_STREAM_PAYLOAD_PACKED_LE_BYTES;
	}
	return session == NULL ? LINKR_DEBUGGER_LA_STREAM_PAYLOAD_PACKED_LE_BYTES :
		linkr_debugger_sigrok_linkr_stream_payload_format(session->config.channel_mask);
}

static bool sigrok_ws_stream_sink_final_chunk(
	const struct linkr_debugger_sigrok_linkr_session *session,
	uint32_t sample_count)
{
	uint32_t target_samples = linkr_debugger_sigrok_linkr_bounded_sample_target(session);

	return target_samples > 0U && session->emitted_samples < target_samples &&
		sample_count >= target_samples - session->emitted_samples;
}

static int sigrok_ws_stream_sink_lease(uint32_t sample_count,
	uint8_t bytes_per_sample, void *user_data,
	struct linkr_debugger_la_stream_sink_lease *lease)
{
	struct linkr_debugger_ws_client *client = (struct linkr_debugger_ws_client *)user_data;
	struct linkr_debugger_sigrok_linkr_session *session;
	struct sigrok_ws_stream_queue_item *item;
	uint8_t *payload;
	uint16_t send_count;

	if (client == NULL || lease == NULL || sample_count == 0U || bytes_per_sample == 0U) {
		return -EINVAL;
	}
	memset(lease, 0, sizeof(*lease));
	if (!client->connected) {
		return -ENOTCONN;
	}

	session = &client->sigrok_session;
	if (linkr_debugger_sigrok_linkr_bytes_per_sample(session->config.channel_mask) !=
	    bytes_per_sample) {
		return -EINVAL;
	}
	if (session->state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_ARMED) {
		session->state = LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING;
		if (!sigrok_ws_queue_event_at(client, LINKR_DEBUGGER_SIGROK_LINKR_EVENT_TRIGGERED,
		    linkr_debugger_sigrok_linkr_trigger_sample_index(session))) {
			return -ENOSPC;
		}
		sigrok_ws_stream_apply_wake_policy(client, true);
	}
	if (session->state != LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING) {
		return -ECANCELED;
	}

	send_count = linkr_debugger_sigrok_linkr_bounded_chunk_count(session, sample_count);
	if (send_count == 0U || send_count != sample_count) {
		return -EINVAL;
	}

	item = sigrok_ws_stream_slot_acquire(client, false);
	if (item == NULL) {
		atomic_inc(&client->sigrok_stream_dropped);
		return -ENOSPC;
	}
	payload = sigrok_ws_stream_payload(item);
	if (payload == NULL || sigrok_ws_stream_payload_capacity(item) == 0U) {
		sigrok_ws_stream_slot_release(item);
		return -ENOSPC;
	}

	lease->payload = payload;
	lease->capacity = sigrok_ws_stream_payload_capacity(item);
	lease->token = item;
	return 0;
}

#endif /* LINKR_DEBUGGER_WS_POOL_HOST_TEST */

static int sigrok_ws_stream_sink_commit(
	const struct linkr_debugger_la_stream_sink_commit *commit, void *user_data)
{
	struct linkr_debugger_ws_client *client = (struct linkr_debugger_ws_client *)user_data;
	struct linkr_debugger_sigrok_linkr_session *session;
	struct sigrok_ws_stream_queue_item *item;
	enum linkr_debugger_la_stream_payload_format format;
	uint16_t channel_mask;
	bool final_chunk;
	uint32_t qdepth;
	size_t total_len;

	if (client == NULL || commit == NULL || commit->token == NULL ||
	    commit->sample_count == 0U || commit->sample_count > UINT16_MAX ||
	    commit->bytes_per_sample == 0U || commit->payload_len == 0U) {
		return -EINVAL;
	}
	if (!client->connected) {
		return -ENOTCONN;
	}

	session = &client->sigrok_session;
	channel_mask = session->config.channel_mask;
	format = sigrok_ws_stream_sink_payload_format(session);
	item = (struct sigrok_ws_stream_queue_item *)commit->token;
	/* Validate under the resident pool lock before reading or framing payload.
	 * A valid POPPED lease pins storage even if reset invalidates its generation.
	 */
	if (!sigrok_ws_stream_slot_has_lease(client, item)) {
		return -ESTALE;
	}
	if (session->state != LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING ||
	    linkr_debugger_sigrok_linkr_bytes_per_sample(channel_mask) !=
	    commit->bytes_per_sample ||
	    commit->payload_len != linkr_debugger_logic_analyzer_stream_payload_len(
		format, commit->sample_count, commit->bytes_per_sample) ||
	    commit->payload_len > sigrok_ws_stream_payload_capacity(item)) {
		return -EINVAL;
	}

	total_len = linkr_debugger_sigrok_linkr_encode_stream_data_frame(format,
		session->sample_index, (uint16_t)commit->sample_count, channel_mask,
		sigrok_ws_stream_payload(item), commit->payload_len, true,
		item->data, item->capacity);
	if (total_len == 0U) {
		return -EMSGSIZE;
	}

	final_chunk = sigrok_ws_stream_sink_final_chunk(session, commit->sample_count);
	item->kind = SIGROK_WS_STREAM_ITEM_PREFRAMED;
	item->frame.len = total_len;
	if (!linkr_debugger_sigrok_linkr_stream_queue_bytes_has_capacity(
	    sigrok_ws_stream_qbytes(client), item->frame.len,
	    LINKR_DEBUGGER_WS_SIGROK_QBYTES_LIMIT, final_chunk,
	    sigrok_ws_stream_event_item_bytes())) {
		atomic_inc(&client->sigrok_stream_dropped);
		return -ENOSPC;
	}
	if (!sigrok_ws_stream_put_accounted_item(client, item)) {
		atomic_inc(&client->sigrok_stream_dropped);
		return -ESTALE;
	}

	session->emitted_samples += commit->sample_count;
	session->sample_index = linkr_debugger_sigrok_linkr_advance_sample_index(
		session->sample_index, commit->sample_count);
	qdepth = (uint32_t)atomic_get(&client->sigrok_stream_qdepth);
	if (linkr_debugger_sigrok_linkr_stream_sink_handoff_requested(qdepth)) {
		sigrok_ws_stream_apply_wake_policy(client, true);
		return 1;
	}
	sigrok_ws_stream_apply_wake_policy(client, false);
	return 0;
}

#ifndef LINKR_DEBUGGER_WS_POOL_HOST_TEST
static void sigrok_ws_stream_sink_abort(void *token, void *user_data)
{
	ARG_UNUSED(user_data);

	sigrok_ws_stream_slot_release((struct sigrok_ws_stream_queue_item *)token);
}

static void sigrok_ws_stream_sink_terminal(
	enum linkr_debugger_la_ring_poll_result status, uint32_t sequence,
	void *user_data)
{
	struct linkr_debugger_ws_client *client = (struct linkr_debugger_ws_client *)user_data;
	enum linkr_debugger_sigrok_linkr_event_type event_type;

	if (client == NULL) {
		return;
	}

	event_type = status == LINKR_DEBUGGER_LA_RING_POLL_OK ?
		LINKR_DEBUGGER_SIGROK_LINKR_EVENT_STOPPED :
		LINKR_DEBUGGER_SIGROK_LINKR_EVENT_OVERRUN;
	linkr_debugger_ws_sigrok_burst_pool_mark_source_decode_complete(
		client->sigrok_stream_generation);
	if (!sigrok_ws_queue_event(client, event_type)) {
		LOG_WRN("sigrok ws sink terminal event dropped: status=%d seq=%u qdepth=%ld "
			"qbytes=%u state=%d sample_index=%u emitted=%u",
			status, sequence, (long)atomic_get(&client->sigrok_stream_qdepth),
			(unsigned int)sigrok_ws_stream_qbytes(client),
			client->sigrok_session.state, client->sigrok_session.sample_index,
			client->sigrok_session.emitted_samples);
	}
	sigrok_ws_stream_log_transport_metrics(client, "sink_terminal", status, sequence);
	client->sigrok_session.state = LINKR_DEBUGGER_SIGROK_LINKR_SESSION_CONFIGURED;
	sigrok_ws_mark_stop_pending(client);
	sigrok_ws_stream_apply_wake_policy(client, true);
}

static void sigrok_ws_stream_drain(struct linkr_debugger_ws_client *client)
{
	struct sigrok_ws_stream_queue_item *pending_item = NULL;
	struct sigrok_ws_stream_queue_item *sent_items[LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_FRAMES];
	bool terminal_error = false;
	int64_t drain_started_ticks = k_uptime_ticks();
	uint32_t drain_items = 0U;
	size_t drain_bytes = 0U;

	int drained = 0;
	while (drained < LINKR_DEBUGGER_WS_SIGROK_DRAIN_BATCH) {
		uint8_t coalesced_count = 0U;
		size_t coalesced_len = 0U;

		while (drained < LINKR_DEBUGGER_WS_SIGROK_DRAIN_BATCH &&
		       coalesced_count < LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_FRAMES) {
			struct sigrok_ws_stream_queue_item *item = pending_item;

			if (item == NULL) {
				item = sigrok_ws_stream_pop_accounted_item(client);
				if (item == NULL) {
					break;
				}
			} else {
				pending_item = NULL;
			}

			if (!linkr_debugger_sigrok_linkr_coalesce_can_append(coalesced_len,
			    item->frame.len, LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES, coalesced_count,
			    LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_FRAMES)) {
				if (coalesced_count == 0U) {
					size_t failed_len = item->frame.len;

					atomic_inc(&client->sigrok_stream_dropped);
					sigrok_ws_stream_free_accounted_item(client, item);
					terminal_error = true;
					LOG_WRN("sigrok ws drain terminal failure: batch_frames=0 len=%u "
						"qdepth=%ld qbytes=%u duration_us=0 ret=0 rate_used=%d",
						(unsigned int)failed_len,
						(long)atomic_get(&client->sigrok_stream_qdepth),
						(unsigned int)sigrok_ws_stream_qbytes(client),
						client->sigrok_rate_used);
				}
				pending_item = coalesced_count == 0U ? NULL : item;
				break;
			}

			size_t encoded_len = sigrok_ws_stream_encode_item(item,
				client->tx_buffer + coalesced_len,
				LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES - coalesced_len);
			if (encoded_len == 0U || encoded_len > item->frame.len ||
			    encoded_len > LINKR_DEBUGGER_WS_SIGROK_COALESCE_MAX_BYTES - coalesced_len) {
				size_t max_len = item->frame.len;
				uint8_t kind = item->kind;

				atomic_inc(&client->sigrok_stream_dropped);
				sigrok_ws_stream_free_accounted_item(client, item);
				terminal_error = true;
				LOG_WRN("sigrok ws drain terminal failure: encode len=%u max_len=%u "
					"kind=%u batch_frames=%u qdepth=%ld qbytes=%u rate_used=%d",
					(unsigned int)encoded_len, (unsigned int)max_len,
					kind, coalesced_count,
					(long)atomic_get(&client->sigrok_stream_qdepth),
					(unsigned int)sigrok_ws_stream_qbytes(client),
					client->sigrok_rate_used);
				break;
			}
			coalesced_len += encoded_len;
			sent_items[coalesced_count] = item;
			coalesced_count++;
			drained++;
		}

		if (terminal_error) {
			for (uint8_t i = 0U; i < coalesced_count; i++) {
				sigrok_ws_stream_free_accounted_item(client, sent_items[i]);
			}
			break;
		}

		if (coalesced_count == 0U) {
			break;
		}
		drain_items += coalesced_count;
		drain_bytes += coalesced_len;

		if (client->connected) {
			/* Cap the sustained WS send rate to avoid the repository-local
			 * CDC-NCM backpressure wedge observed under sustained ~1k frames/sec.
			 * Short bursts stay under the cap; long streams stop with OVERRUN.
			 */
			int64_t now = k_uptime_get();
			if (now - client->sigrok_rate_window_ms >= 1000) {
				client->sigrok_rate_window_ms = now;
				client->sigrok_rate_used = 0;
			}
			if (client->sigrok_rate_used >= LINKR_DEBUGGER_WS_SIGROK_SEND_RATE_CAP) {
				atomic_inc(&client->sigrok_stream_dropped);
				for (uint8_t i = 0U; i < coalesced_count; i++) {
					sigrok_ws_stream_free_accounted_item(client, sent_items[i]);
				}
				terminal_error = true;
				LOG_WRN("sigrok ws drain terminal failure: batch_frames=%u len=%u "
					"qdepth=%ld qbytes=%u duration_us=0 ret=0 rate_used=%d",
					coalesced_count, (unsigned int)coalesced_len,
					(long)atomic_get(&client->sigrok_stream_qdepth),
					(unsigned int)sigrok_ws_stream_qbytes(client),
					client->sigrok_rate_used);
				break;
			}
			int64_t started_ticks = k_uptime_ticks();
			int sret = websocket_send_msg(client->ws_sock, client->tx_buffer, coalesced_len,
						 WEBSOCKET_OPCODE_DATA_BINARY, false, true,
						 LINKR_DEBUGGER_WS_SIGROK_SEND_TIMEOUT_MS);
			uint64_t duration_us = k_ticks_to_us_floor64(k_uptime_ticks() - started_ticks);
			sigrok_ws_stream_metrics_update_send(client, duration_us, coalesced_count,
				coalesced_len);

			if (sret < 0) {
				LOG_WRN("sigrok ws send failed: batch_frames=%u len=%u qdepth=%ld "
					"qbytes=%u duration_us=%llu ret=%d rate_used=%d",
					coalesced_count, (unsigned int)coalesced_len,
					(long)atomic_get(&client->sigrok_stream_qdepth),
					(unsigned int)sigrok_ws_stream_qbytes(client),
					(unsigned long long)duration_us, sret,
					client->sigrok_rate_used);
			} else if (duration_us > LINKR_DEBUGGER_WS_SIGROK_SEND_SLOW_US &&
			    client->sigrok_stream_slow_send_logs <
			    LINKR_DEBUGGER_WS_SIGROK_SLOW_SEND_LOG_LIMIT) {
				client->sigrok_stream_slow_send_logs++;
				LOG_WRN("sigrok ws send: batch_frames=%u len=%u qdepth=%ld "
					"qbytes=%u duration_us=%llu ret=%d rate_used=%d slow_log=%u",
					coalesced_count, (unsigned int)coalesced_len,
					(long)atomic_get(&client->sigrok_stream_qdepth),
					(unsigned int)sigrok_ws_stream_qbytes(client),
					(unsigned long long)duration_us, sret,
					client->sigrok_rate_used,
					client->sigrok_stream_slow_send_logs);
			}
			if (sret < 0) {
				client->connected = false;
				for (uint8_t i = 0U; i < coalesced_count; i++) {
					sigrok_ws_stream_free_accounted_item(client, sent_items[i]);
				}
				terminal_error = true;
				break;
			}
			client->sigrok_rate_used++;
		}
		for (uint8_t i = 0U; i < coalesced_count; i++) {
			sigrok_ws_stream_free_accounted_item(client, sent_items[i]);
		}
		if (pending_item != NULL) {
			continue;
		}
		if (k_fifo_is_empty(&client->sigrok_stream_fifo)) {
			break;
		}
	}
	sigrok_ws_stream_metrics_update_drain(client,
		k_ticks_to_us_floor64(k_uptime_ticks() - drain_started_ticks),
		drain_items, drain_bytes);
	if (terminal_error) {
		if (pending_item != NULL) {
			sigrok_ws_stream_free_accounted_item(client, pending_item);
		}
		sigrok_ws_terminalize_failed_stream(client, client->connected ? 0 : -EIO);
	}
	/* If backlog remains after this batch, re-arm the event so the loop
	 * drains again immediately instead of waiting for the next chunk post.
	 */
	if (!terminal_error && client->connected && !k_fifo_is_empty(&client->sigrok_stream_fifo)) {
		k_event_post(&client->events, LINKR_DEBUGGER_WS_EVENT_STREAM_DATA);
	}
	if (!terminal_error && k_fifo_is_empty(&client->sigrok_stream_fifo)) {
		sigrok_ws_stream_cancel_deferred_wake_sync(client);
		sigrok_ws_stop_capture_if_pending(client);
	}
}

static void linkr_debugger_ws_thread_main(void *arg1, void *arg2, void *arg3)
{
	struct linkr_debugger_ws_client_thread_arg *thread_arg = arg1;
	struct linkr_debugger_ws_client *client = thread_arg->client;
	struct linkr_debugger_ws_client_sidecar *sidecar =
		linkr_debugger_ws_sidecar(client);
	int ws_sock = thread_arg->ws_sock;
	uint32_t session_id = thread_arg->session_id;
	int ret;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		bool capture_pending;
		uint32_t events;
		uint32_t wait_ms;

		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		if (!client->active || client->session_id != session_id || !client->connected) {
			k_mutex_unlock(&linkr_debugger_ws_clients_lock);
			break;
		}
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);

		capture_pending = linkr_debugger_ws_client_has_capture_pending(client);
		bool sigrok_busy = !k_fifo_is_empty(&client->sigrok_stream_fifo) ||
			client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING ||
			client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_ARMED;
		/* When sigrok is streaming, recv must not block (that stalls the
		 * drain); the k_event wait above provides the blocking so the thread
		 * sleeps instead of spinning.
		 */
		wait_ms = capture_pending ? 1U :
			sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4 ?
			LINKR_DEBUGGER_WS_SERIAL_SEND_TIMEOUT_MS :
			client->telemetry_enabled ?
			MAX(1U, DIV_ROUND_UP(1000U * client->telemetry_batch_size,
					       (uint32_t)client->telemetry_rate_hz)) :
			LINKR_DEBUGGER_WS_IDLE_WAIT_MS;

		/* wait_safe consumes only the reported bits: a plain k_event_wait
		 * with reset=true wipes pending bits unreported at entry and on
		 * timeout, which could permanently lose one-shot event posts.
		 */
		events = k_event_wait_safe(&client->events,
			LINKR_DEBUGGER_WS_EVENT_STATE | LINKR_DEBUGGER_WS_EVENT_SAMPLE |
			LINKR_DEBUGGER_WS_EVENT_STREAM_DATA | LINKR_DEBUGGER_WS_EVENT_SERIAL,
			false, K_MSEC(wait_ms));

		if (events & LINKR_DEBUGGER_WS_EVENT_STATE) {
			ret = linkr_debugger_ws_emit_status_snapshot(client);
			if (ret < 0) {
				LOG_ERR("failed to emit status snapshot: %d", ret);
				break;
			}
		}

		if (client->telemetry_enabled) {
			if (client->telemetry_batch_size > 1U) {
				ret = linkr_debugger_ws_emit_adc_batch(client);
			} else {
				ret = linkr_debugger_ws_emit_adc_sample(client);
			}
			if (ret < 0) {
				LOG_ERR("failed to emit adc sample: %d", ret);
				break;
			}
		}

		if (sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
			ret = linkr_debugger_ws_serial_drain(client);
			if (ret < 0) {
				LOG_ERR("failed to drain J4 serial websocket: %d", ret);
				break;
			}
		}

		ret = linkr_debugger_ws_emit_capture_pending(client);
		if (ret < 0) {
			LOG_ERR("failed to emit capture data: %d", ret);
			break;
		}

		sigrok_ws_stream_drain(client);

		uint32_t message_type = 0U;
		uint64_t remaining = UINT64_MAX;
		const uint8_t *message;
		size_t message_length;
		size_t scratch_offset = LINKR_DEBUGGER_WS_UNREPORTED_COUNT(
			sidecar->rx_assembly.unreported_length);
		int rx_result;

		if (scratch_offset >= sizeof(client->recv_buffer)) {
			sidecar->rx_assembly.unreported_length =
				LINKR_DEBUGGER_WS_UNREPORTED_OVERFLOW;
			scratch_offset = 0U;
		}
		ret = websocket_recv_msg(ws_sock,
				 client->recv_buffer + scratch_offset,
				 sizeof(client->recv_buffer) - scratch_offset,
				 &message_type,
				 &remaining,
			 (client->telemetry_enabled || capture_pending || sigrok_busy ||
			  sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) ?
			 0 : LINKR_DEBUGGER_WS_IDLE_WAIT_MS);
		if (ret == -EAGAIN) {
			continue;
		}
		if (ret < 0) {
			break;
		}
		rx_result = linkr_debugger_ws_rx_client_step(
			&sidecar->rx_assembly, client->recv_buffer,
			sizeof(client->recv_buffer),
			client->recv_buffer + scratch_offset, (size_t)ret,
			remaining != UINT64_MAX, message_type, remaining,
			linkr_debugger_ws_send_pong, client, &message,
			&message_length);
		if (rx_result == LINKR_DEBUGGER_WS_RX_MORE) {
			continue;
		}
		if (rx_result == LINKR_DEBUGGER_WS_RX_CLOSE) {
			break;
		}
		if (rx_result == -EMSGSIZE) {
			ret = linkr_debugger_ws_emit_error(
				client,
				sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4 ?
					"serial" : "ws",
				"message_too_large",
				"websocket messages must be at most 480 bytes");
			if (ret < 0) {
				break;
			}
			continue;
		}
		if (rx_result == -EPROTO) {
			(void)linkr_debugger_ws_emit_error(
				client, "ws", "invalid_fragment_sequence",
				"invalid or unsupported websocket fragment sequence");
			break;
		}
		if (rx_result < 0) {
			break;
		}
		if (rx_result == LINKR_DEBUGGER_WS_RX_BINARY) {
			enum linkr_debugger_ws_stream_mode next_mode;

			if (linkr_debugger_ws_binary_mode(
				    sidecar->stream_mode, &next_mode) < 0) {
				ret = linkr_debugger_ws_emit_error(
					client, "ws", "mode_conflict",
					"unsubscribe live ADC before sending binary frames");
				if (ret < 0) {
					break;
				}
				continue;
			}
			sidecar->stream_mode = next_mode;
			if (sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
				ret = linkr_debugger_ws_handle_serial_binary(
					client, message, message_length);
			} else {
				client->sigrok_active = true;
				ret = linkr_debugger_ws_handle_sigrok_binary(
					client, message, message_length);
			}
			if (ret < 0) {
				LOG_ERR("binary websocket handler error: %d", ret);
				break;
			}
			continue;
		}
		ret = linkr_debugger_ws_handle_message(client, message,
						      message_length);
		if (ret < 0) {
			break;
		}
	}

	/* The close handshake is answered by websocket_unregister: closing the
	 * websocket fd emits exactly one CLOSE frame through its vtable. Sending
	 * an explicit close here too would put a second frame on the wire and
	 * trip Chromium's "Close received after close" warning.
	 */
	(void)websocket_unregister(ws_sock);

	/* If this client had an armed/running sigrok stream, tear it down so a
	 * disconnect without STOP cannot leak the capture and wedge the arbiter
	 * for subsequent sessions.
	 */
	if (client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_ARMED ||
	    client->sigrok_session.state == LINKR_DEBUGGER_SIGROK_LINKR_SESSION_RUNNING) {
		LOG_WRN("stopping leaked sigrok stream on disconnect (state=%d)",
			(int)client->sigrok_session.state);
		sigrok_ws_release_capture_if_held(client);
		client->sigrok_session.state = LINKR_DEBUGGER_SIGROK_LINKR_SESSION_CONFIGURED;
	}

	sigrok_ws_stream_reset_queue(client);

	linkr_debugger_ws_client_release(client, session_id);
}

int linkr_debugger_ws_setup(int ws_socket, struct http_request_ctx *request_ctx, void *user_data)
{
	uint8_t slot;
	struct linkr_debugger_ws_client *client = NULL;

	ARG_UNUSED(request_ctx);

	if (user_data == NULL) {
		slot = 0U;
		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		client = &linkr_debugger_ws_clients[slot];
		if (client->active || client->thread != NULL) {
			k_mutex_unlock(&linkr_debugger_ws_clients_lock);
			return -EBUSY;
		}
		client->active = true;
		client->connected = true;
		client->session_id = 1U;
		client->session_created_ms = k_uptime_get();
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
	} else {
		slot = *(uint8_t *)user_data;

		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		client = linkr_debugger_ws_client_find_by_slot(slot);
		if (client == NULL || client->connected || client->thread != NULL) {
			k_mutex_unlock(&linkr_debugger_ws_clients_lock);
			return -ENOENT;
		}
		client->connected = true;
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
	}

	if (client == NULL) {
		return -EBUSY;
	}
	(void)linkr_debugger_ws_sidecar_reset_slot(client->slot);

	client->ws_sock = ws_socket;
	client->telemetry_enabled = false;
	client->sigrok_active = false;
	linkr_debugger_sigrok_linkr_session_reset(&client->sigrok_session);
	k_fifo_init(&client->sigrok_stream_fifo);
	atomic_set(&client->sigrok_stream_qdepth, 0);
	atomic_set(&client->sigrok_stream_qbytes, 0);
	atomic_set(&client->sigrok_stream_dropped, 0);
	atomic_set(&client->sigrok_stream_stop_pending, 0);
	atomic_set(&client->sigrok_stream_abort_pending, 0);
	atomic_set(&client->sigrok_stream_deferred_wake_pending, 0);
	client->sigrok_rate_window_ms = k_uptime_get();
	client->sigrok_rate_used = 0;
	client->telemetry_rate_hz = 10;
	client->telemetry_batch_size = 1U;
	client->next_sample_sequence = 0U;
	client->next_sample_due_us = 0;
	client->sequence = 1U;
	k_event_clear(&client->events, UINT32_MAX);
	linkr_debugger_ws_thread_args[client->slot].client = client;
	linkr_debugger_ws_thread_args[client->slot].ws_sock = ws_socket;
	linkr_debugger_ws_thread_args[client->slot].session_id = client->session_id;

	client->thread = k_thread_create(&client->thread_data,
				      linkr_debugger_ws_stacks[client->slot],
				      K_THREAD_STACK_SIZEOF(linkr_debugger_ws_stacks[client->slot]),
				      linkr_debugger_ws_thread_main,
				      &linkr_debugger_ws_thread_args[client->slot], NULL, NULL,
				      LINKR_DEBUGGER_WS_PRIORITY,
				      0, K_NO_WAIT);
	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		char thread_name[21];
		snprintk(thread_name, sizeof(thread_name), "linkr_debugger_ws%u", client->slot);
		k_thread_name_set(&client->thread_data, thread_name);
	}
	return 0;
}

static int linkr_debugger_ws_capture_arena_quiesce(int32_t timeout_ms, void *user_data)
{
	bool power_capture_active;
	bool sigrok_pool_free;
	int ret;

	ARG_UNUSED(user_data);

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	power_capture_active = linkr_debugger_capture_owner_session_id != 0U;
	k_mutex_unlock(&linkr_debugger_capture_lock);
	if (power_capture_active) {
		return -EBUSY;
	}

	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	linkr_debugger_ws_sampler_pause_requested = true;
	(void)linkr_debugger_ws_sampler_sync_request_pause(
		&linkr_debugger_ws_sampler_sync);
	linkr_debugger_ws_arena_quiesced = false;
	k_sem_reset(&linkr_debugger_ws_sampler_pause_ack);
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);

	ret = k_sem_take(&linkr_debugger_ws_sampler_pause_ack,
		timeout_ms < 0 ? K_FOREVER : K_MSEC(timeout_ms));
	if (ret < 0) {
		return ret == -EAGAIN ? -ETIMEDOUT : ret;
	}

	/* Synchronize against sample-ring readers and writers after sampler ack. */
	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);

	k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
	power_capture_active = linkr_debugger_capture_owner_session_id != 0U;
	k_mutex_unlock(&linkr_debugger_capture_lock);
	if (power_capture_active) {
		return -EBUSY;
	}

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	for (size_t i = 0U; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		k_event_clear(&linkr_debugger_ws_clients[i].events,
			LINKR_DEBUGGER_WS_EVENT_SAMPLE);
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	sigrok_pool_free = sigrok_ws_stream_pool_try_quiesce();
	if (!linkr_debugger_capture_arena_ws_quiesce_allows_overwrite(
	    power_capture_active, true, false, sigrok_pool_free)) {
		return -EBUSY;
	}

	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	linkr_debugger_ws_arena_quiesced = true;
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);
	return 0;
}

static void linkr_debugger_ws_capture_arena_resume(void *user_data)
{
	bool reinitialize;

	ARG_UNUSED(user_data);

	k_mutex_lock(&linkr_debugger_ws_sample_ring_lock, K_FOREVER);
	reinitialize = linkr_debugger_ws_arena_quiesced;
	linkr_debugger_ws_sampler_sync_resume_current(
		&linkr_debugger_ws_sampler_sync);
	linkr_debugger_ws_arena_quiesced = false;
	linkr_debugger_ws_sampler_pause_requested = false;
	if (reinitialize) {
		memset(linkr_debugger_ws_sample_ring, 0,
			LINKR_DEBUGGER_CAPTURE_ARENA_WS_SAMPLE_RING_BYTES);
		memset(&linkr_debugger_ws_sampler_workspace, 0,
			sizeof(linkr_debugger_ws_sampler_workspace));
		linkr_debugger_ws_latest_sample_sequence = 0U;
	}
	k_mutex_unlock(&linkr_debugger_ws_sample_ring_lock);

	if (reinitialize) {
		k_mutex_lock(&linkr_debugger_capture_lock, K_FOREVER);
		memset(&LINKR_DEBUGGER_POWER_CAPTURE, 0,
			sizeof(struct linkr_debugger_capture));
		linkr_debugger_capture_owner_session_id = 0U;
		k_mutex_unlock(&linkr_debugger_capture_lock);

		k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
		for (size_t i = 0U; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
			linkr_debugger_ws_clients[i].next_sample_sequence = 1U;
			linkr_debugger_ws_clients[i].next_sample_due_us = 0;
			k_event_clear(&linkr_debugger_ws_clients[i].events,
				LINKR_DEBUGGER_WS_EVENT_SAMPLE);
		}
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
	}
	/* Also reopens a closed gate on an acquisition rollback, without clearing
	 * resident synchronization state or reclaiming any outstanding lease.
	 */
	sigrok_ws_stream_pool_reinitialize_after_arena_resume();

	k_event_post(&linkr_debugger_ws_sampler_events,
		LINKR_DEBUGGER_WS_SAMPLER_EVENT_RESUME |
		LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
}

int linkr_debugger_ws_init(void)
{
	memset(&sigrok_ws_stream_pool, 0, sizeof(sigrok_ws_stream_pool));
	memset(linkr_debugger_ws_clients, 0, sizeof(linkr_debugger_ws_clients));
	memset(linkr_debugger_ws_client_sidecars, 0,
	       sizeof(linkr_debugger_ws_client_sidecars));
	k_mutex_init(&linkr_debugger_ws_clients_lock);
	k_mutex_init(&linkr_debugger_capture_lock);
	for (size_t i = 0; i < ARRAY_SIZE(linkr_debugger_ws_clients); i++) {
		linkr_debugger_ws_clients[i].slot = (uint8_t)i;
		k_mutex_init(&linkr_debugger_ws_clients[i].lock);
		k_event_init(&linkr_debugger_ws_clients[i].events);
		k_fifo_init(&linkr_debugger_ws_clients[i].sigrok_stream_fifo);
		k_work_init_delayable(&linkr_debugger_ws_clients[i].sigrok_stream_wake_work,
			sigrok_ws_stream_wake_work_handler);
		linkr_debugger_ws_clients[i].active = false;
		linkr_debugger_ws_client_reset(&linkr_debugger_ws_clients[i]);
	}

	k_mutex_init(&linkr_debugger_ws_sample_ring_lock);
	k_event_init(&linkr_debugger_ws_sampler_events);
	sigrok_ws_burst_pool_init();
	k_sem_init(&linkr_debugger_ws_sampler_pause_ack, 0, 1);
	linkr_debugger_ws_sampler_pause_requested = false;
	linkr_debugger_ws_sigrok_telemetry_pause_requested = false;
	linkr_debugger_ws_arena_quiesced = false;
	memset(&linkr_debugger_ws_sampler_sync, 0,
		sizeof(linkr_debugger_ws_sampler_sync));
	linkr_debugger_ws_latest_sample_sequence = 0U;
	linkr_debugger_capture_arena_register_quiesce_ops(
		&(const struct linkr_debugger_capture_arena_quiesce_ops){
			.quiesce = linkr_debugger_ws_capture_arena_quiesce,
			.resume = linkr_debugger_ws_capture_arena_resume,
		});
	k_thread_create(&linkr_debugger_adc_sampler_thread_data,
			linkr_debugger_adc_sampler_stack,
			K_THREAD_STACK_SIZEOF(linkr_debugger_adc_sampler_stack),
			linkr_debugger_adc_sampler_thread,
			NULL, NULL, NULL, LINKR_DEBUGGER_ADC_SAMPLER_PRIORITY, 0, K_NO_WAIT);
	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		k_thread_name_set(&linkr_debugger_adc_sampler_thread_data,
				  "linkr_adc_sampler");
	}

	return 0;
}

int linkr_debugger_ws_session_create(struct linkr_debugger_ws_session_info *info)
{
	struct linkr_debugger_ws_client *client;

	linkr_debugger_ws_session_reap_expired();
	client = linkr_debugger_ws_client_allocate();
	if (client == NULL) {
		return -EBUSY;
	}

	if (info != NULL) {
		info->slot = client->slot;
		info->active = true;
		info->connected = false;
		info->session_id = client->session_id;
		snprintk(info->ws_path, sizeof(info->ws_path), "/api/v1/ws/%u", client->slot);
	}

	return 0;
}

int linkr_debugger_ws_session_delete(uint32_t session_id)
{
	struct linkr_debugger_ws_client *client;

	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	client = linkr_debugger_ws_client_find_by_session_id(session_id);
	if (client == NULL) {
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		return -ENOENT;
	}
	if (client->connected && client->ws_sock >= 0) {
		client->active = false;
		client->connected = false;
		client->telemetry_enabled = false;
		sigrok_ws_stream_cancel_deferred_wake_sync(client);
		k_event_post(&client->events,
			     LINKR_DEBUGGER_WS_EVENT_STATE |
			     LINKR_DEBUGGER_WS_EVENT_SAMPLE |
			     LINKR_DEBUGGER_WS_EVENT_SERIAL);
		(void)zsock_shutdown(client->ws_sock, ZSOCK_SHUT_RDWR);
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		k_event_post(&linkr_debugger_ws_sampler_events,
			     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);
		return 0;
	}
	client->active = false;
	sigrok_ws_stream_cancel_deferred_wake_sync(client);
	linkr_debugger_ws_client_reset(client);
	k_event_clear(&client->events, UINT32_MAX);
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
	k_event_post(&linkr_debugger_ws_sampler_events,
		     LINKR_DEBUGGER_WS_SAMPLER_EVENT_CONFIG);

	return 0;
}

int linkr_debugger_ws_session_lookup(uint32_t session_id, struct linkr_debugger_ws_session_info *info)
{
	struct linkr_debugger_ws_client *client;

	linkr_debugger_ws_session_reap_expired();
	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	client = linkr_debugger_ws_client_find_by_session_id(session_id);
	if (client == NULL) {
		k_mutex_unlock(&linkr_debugger_ws_clients_lock);
		return -ENOENT;
	}
	if (info != NULL) {
		info->slot = client->slot;
		info->active = client->active;
		info->connected = client->connected;
		info->session_id = client->session_id;
		snprintk(info->ws_path, sizeof(info->ws_path), "/api/v1/ws/%u", client->slot);
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);

	return 0;
}

void linkr_debugger_ws_publish_state_change(void)
{
	linkr_debugger_ws_publish(LINKR_DEBUGGER_WS_EVENT_STATE);
}

void linkr_debugger_ws_publish_sample(void)
{
	linkr_debugger_ws_publish_unbatched_sample();
}

void linkr_debugger_ws_publish_serial(uint8_t slot)
{
	k_mutex_lock(&linkr_debugger_ws_clients_lock, K_FOREVER);
	if (slot < ARRAY_SIZE(linkr_debugger_ws_clients)) {
		struct linkr_debugger_ws_client *client =
			&linkr_debugger_ws_clients[slot];
		struct linkr_debugger_ws_client_sidecar *sidecar =
			linkr_debugger_ws_sidecar(client);

		if (client->active &&
		    sidecar->stream_mode == LINKR_DEBUGGER_WS_MODE_SERIAL_J4) {
			k_event_post(&client->events,
			     LINKR_DEBUGGER_WS_EVENT_SERIAL);
		}
	}
	k_mutex_unlock(&linkr_debugger_ws_clients_lock);
}

#endif /* LINKR_DEBUGGER_WS_POOL_HOST_TEST */
#endif /* LINKR_DEBUGGER_WS_SAMPLER_POLICY_HOST_TEST */
