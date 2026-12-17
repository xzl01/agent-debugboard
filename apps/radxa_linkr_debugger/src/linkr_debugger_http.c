/*
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Copyright (c) Radxa Computer (Shenzhen) Co., Ltd.
 * Copyright (c) Jiali Chen <chenjiali@radxa.com>
 */

#include "linkr_debugger_reboot.h"

#if !defined(LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST)
#include "linkr_debugger_http.h"

#include "linkr_debugger_build_info.h"
#include "linkr_debugger_captive_portal.h"
#include "linkr_debugger_capture_arbiter.h"
#include "linkr_debugger_control.h"
#include "linkr_debugger_gpio_error.h"
#include "linkr_debugger_config_http.h"
#include "linkr_debugger_flash_arbiter.h"
#include "linkr_debugger_config_summary.h"
#include "linkr_debugger_http_body.h"
#include "linkr_debugger_http_task_response.h"
#include "linkr_debugger_json_cursor.h"
#include "linkr_debugger_task_http.h"
#include "linkr_debugger_task_catalog.h"
#include "linkr_debugger_monitoring.h"
#include "linkr_debugger_model.h"
#include "linkr_debugger_net_settings.h"
#include "linkr_debugger_network.h"
#include "linkr_debugger_ota.h"
#include "linkr_debugger_pd.h"
#include "linkr_debugger_shell.h"
#include "linkr_debugger_serial_http.h"
#include "linkr_debugger_ws.h"

#include <errno.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/data/json.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/http/parser.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/status.h>
#include <zephyr/sys/printk.h>

LOG_MODULE_REGISTER(linkr_debugger_http, CONFIG_LINKR_DEBUGGER_LOG_LEVEL);

#define LINKR_DEBUGGER_HTTP_PORT 80U
#define LINKR_DEBUGGER_HTTP_HOST "0.0.0.0"
#define LINKR_DEBUGGER_HTTP_BODY_BUFSZ 160U
#define LINKR_DEBUGGER_HTTP_JSON_BUFSZ 4096U
#define LINKR_DEBUGGER_HTTP_JSON_MAX_DEPTH     16U
/* {"captive":true,"user-portal-url":"http://255.255.255.255/","venue-info-url":"http://255.255.255.255/"} */
#define LINKR_DEBUGGER_HTTP_CAPPORT_BODY_BUFSZ 128U
#define LINKR_DEBUGGER_HTTP_STATUS_JSON_BUFSZ 6656U
#define LINKR_DEBUGGER_HTTP_GPIO_NAME_BUFSZ LINKR_DEBUGGER_GPIO_NAME_BUFSZ
#define LINKR_DEBUGGER_HTTP_GPIO_IDENT_BUFSZ 64U

enum linkr_debugger_http_route_id {
	LINKR_DEBUGGER_HTTP_ROUTE_LOGIC_ANALYZER = 1,
	LINKR_DEBUGGER_HTTP_ROUTE_LOGIC_ANALYZER_STREAM,
	LINKR_DEBUGGER_HTTP_ROUTE_NET,
	LINKR_DEBUGGER_HTTP_ROUTE_PD,
	LINKR_DEBUGGER_HTTP_ROUTE_POWER,
	LINKR_DEBUGGER_HTTP_ROUTE_SWITCH,
	LINKR_DEBUGGER_HTTP_ROUTE_GPIO,
};

struct linkr_debugger_http_power_set_request {
	char state[8];
};

struct linkr_debugger_http_switch_route_request {
	char route[16];
};

struct linkr_debugger_http_gpio_write_request {
	char direction[8];
	int value;
};

struct linkr_debugger_http_net_set_request {
	char mac[LINKR_DEBUGGER_NET_MAC_STR_LEN];
	char network[LINKR_DEBUGGER_NET_NETWORK_STR_LEN];
};

struct linkr_debugger_http_pd_set_request {
	int mode;
	int voltage_mv;
};

static uint16_t linkr_debugger_http_port = LINKR_DEBUGGER_HTTP_PORT;
static struct k_mutex linkr_debugger_http_lock;
static struct k_work_delayable linkr_debugger_bootloader_work;

/* Owned exclusively by Zephyr's http_server_tid, including the send after a
 * resource callback returns. HTTP/1 and HTTP/2 consume response_ctx->body via
 * http_server_sendall() before dispatching another callback; no asynchronous
 * sender retains it. Handlers must not re-enter one another or publish this
 * workspace to workers. The control mutex does not protect its send lifetime.
 * Keep each handler's original encoding limit, not the workspace's full size.
 */
static uint8_t linkr_debugger_http_json_workspace[LINKR_DEBUGGER_HTTP_STATUS_JSON_BUFSZ];

uint8_t *linkr_debugger_http_response_buffer(void)
{
	return linkr_debugger_http_json_workspace;
}

BUILD_ASSERT(LINKR_DEBUGGER_HTTP_JSON_BUFSZ == 4096U,
	     "HTTP JSON response limit must remain 4096 bytes");
BUILD_ASSERT(LINKR_DEBUGGER_HTTP_STATUS_JSON_BUFSZ == 6656U,
	     "HTTP status response limit must remain 6656 bytes");
BUILD_ASSERT(sizeof(linkr_debugger_http_json_workspace) == 6656U,
	     "HTTP handlers must share exactly one 6656-byte JSON workspace");

static int linkr_debugger_http_route_request(struct http_client_ctx *client,
				 enum http_transaction_status status,
				 const struct http_request_ctx *request_ctx,
				 struct http_response_ctx *response_ctx,
				 void *user_data);

static enum linkr_debugger_http_body_event linkr_debugger_http_body_event_from_status(
	enum http_transaction_status status)
{
	switch (status) {
	case HTTP_SERVER_REQUEST_DATA_MORE:
		return LINKR_DEBUGGER_HTTP_BODY_MORE;
	case HTTP_SERVER_REQUEST_DATA_FINAL:
		return LINKR_DEBUGGER_HTTP_BODY_FINAL;
	case HTTP_SERVER_TRANSACTION_ABORTED:
		return LINKR_DEBUGGER_HTTP_BODY_ABORTED;
	case HTTP_SERVER_TRANSACTION_COMPLETE:
		return LINKR_DEBUGGER_HTTP_BODY_COMPLETE;
	default:
		return LINKR_DEBUGGER_HTTP_BODY_ABORTED;
	}
}

#endif /* !LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST */

struct linkr_debugger_http_env {
	char *buf;
	size_t cap;
	size_t len;
	bool truncated;
};

static bool linkr_debugger_http_hex_digit(char ch, uint8_t *value)
{
	if (ch >= '0' && ch <= '9') {
		*value = (uint8_t)(ch - '0');
		return true;
	}
	if (ch >= 'a' && ch <= 'f') {
		*value = (uint8_t)(10 + ch - 'a');
		return true;
	}
	if (ch >= 'A' && ch <= 'F') {
		*value = (uint8_t)(10 + ch - 'A');
		return true;
	}
	return false;
}

static bool linkr_debugger_http_percent_decode(const char *src, char *dst, size_t dst_len)
{
	size_t out = 0U;

	if (src == NULL || dst == NULL || dst_len == 0U) {
		return false;
	}

	while (*src != '\0') {
		char ch = *src++;
		if (ch == '%') {
			uint8_t hi;
			uint8_t lo;
			if (src[0] == '\0' || src[1] == '\0' ||
			    !linkr_debugger_http_hex_digit(src[0], &hi) ||
			    !linkr_debugger_http_hex_digit(src[1], &lo)) {
				return false;
			}
			ch = (char)((hi << 4) | lo);
			src += 2;
		}
		if (ch == '\0' || out + 1U >= dst_len) {
			return false;
		}
		dst[out++] = ch;
	}

	dst[out] = '\0';
	return true;
}

#if !defined(LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST)
static const struct json_obj_descr power_set_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_power_set_request, state, JSON_TOK_STRING_BUF),
};

static const struct json_obj_descr switch_route_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_switch_route_request, route, JSON_TOK_STRING_BUF),
};

static const struct json_obj_descr gpio_write_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_gpio_write_request, direction, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_gpio_write_request, value, JSON_TOK_NUMBER),
};

static const struct json_obj_descr net_set_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_net_set_request, mac, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_net_set_request, network, JSON_TOK_STRING_BUF),
};

static const struct json_obj_descr pd_set_request_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_pd_set_request, mode, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct linkr_debugger_http_pd_set_request, voltage_mv, JSON_TOK_NUMBER),
};

static bool linkr_debugger_http_json_space(char ch)
{
	return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

/* Zephyr's json_obj_parse stops at the first object's closing brace. Check the
 * length-delimited envelope BEFORE it can modify strings in the payload. Its
 * unknown-field skipper does not distinguish object/array closing delimiters,
 * so validate container types here as well as the single-object boundary.
 */
static int64_t linkr_debugger_http_parse_object(const char *body, size_t len,
						const struct json_obj_descr *descr,
						size_t descr_len, void *value)
{
	char containers[LINKR_DEBUGGER_HTTP_JSON_MAX_DEPTH];
	size_t i = 0U;
	size_t depth = 0U;
	bool string = false;
	bool escape = false;
	bool closed = false;

	if (body == NULL) {
		return -EINVAL;
	}
	while (i < len && linkr_debugger_http_json_space(body[i])) {
		i++;
	}
	if (i == len || body[i] != '{') {
		return -EINVAL;
	}
	for (; i < len; i++) {
		char ch = body[i];

		if (ch == '\0') {
			return -EINVAL;
		}
		if (string) {
			if (escape) {
				escape = false;
			} else if (ch == '\\') {
				escape = true;
			} else if (ch == '"') {
				string = false;
			}
		} else if (ch == '"') {
			string = true;
		} else if (ch == '{' || ch == '[') {
			if (depth == sizeof(containers)) {
				return -EINVAL;
			}
			containers[depth++] = ch == '{' ? '}' : ']';
		} else if (ch == '}' || ch == ']') {
			if (depth == 0U || containers[depth - 1U] != ch) {
				return -EINVAL;
			}
			if (--depth == 0U) {
				closed = true;
				i++;
				break;
			}
		}
	}
	if (!closed) {
		return -EINVAL;
	}
	for (; i < len; i++) {
		if (!linkr_debugger_http_json_space(body[i])) {
			return -EINVAL;
		}
	}
	return json_obj_parse((char *)body, len, descr, descr_len, value);
}

static int linkr_debugger_http_control_power(const char *name, const char *body,
					      size_t body_len)
{
	struct linkr_debugger_http_power_set_request req = { 0 };
	const struct linkr_debugger_rail_desc *rail = linkr_debugger_find_rail(name);
	bool enabled;
	int ret;

	if (rail == NULL || body == NULL || body_len == 0U) {
		return -EINVAL;
	}
	ret = linkr_debugger_http_parse_object(body, body_len, power_set_request_descr,
					       ARRAY_SIZE(power_set_request_descr), &req);
	if (ret < 0 || !linkr_debugger_parse_bool_arg(req.state, &enabled)) {
		return -EINVAL;
	}
	return linkr_debugger_power_output_set(rail, enabled);
}

static int linkr_debugger_http_control_switch(const char *name, const char *body,
					       size_t body_len)
{
	struct linkr_debugger_http_switch_route_request req = { 0 };
	int ret;

	if (name == NULL || body == NULL || body_len == 0U) {
		return -EINVAL;
	}
	ret = linkr_debugger_http_parse_object(body, body_len, switch_route_request_descr,
					       ARRAY_SIZE(switch_route_request_descr), &req);
	if (ret < 0) {
		return -EINVAL;
	}
	if (strcmp(name, "sd") == 0) {
		if (strcmp(req.route, "target") == 0) {
			return linkr_debugger_sd_route_set(LINKR_DEBUGGER_SD_ROUTE_TARGET);
		}
		if (strcmp(req.route, "usb-reader") == 0 || strcmp(req.route, "reader") == 0) {
			return linkr_debugger_sd_route_set(LINKR_DEBUGGER_SD_ROUTE_USB_READER);
		}
		return -EINVAL;
	}
	if (strcmp(name, "tf_wp") == 0) {
		enum linkr_debugger_tf_wp_route route;

		return linkr_debugger_parse_tf_wp_route(req.route, &route) ?
			linkr_debugger_tf_wp_route_set(route) : -EINVAL;
	}
	return -ENOENT;
}

static int linkr_debugger_http_control_gpio(const char *identifier, const char *body,
					     size_t body_len,
					     struct linkr_debugger_http_gpio_write_request *parsed)
{
	struct linkr_debugger_http_gpio_write_request req = { 0 };
	const struct linkr_debugger_safe_gpio_desc *desc;
	int ret;

	desc = linkr_debugger_find_safe_gpio_by_identifier(identifier);
	if (desc == NULL || body == NULL || body_len == 0U) {
		return -EINVAL;
	}
	ret = linkr_debugger_http_parse_object(body, body_len, gpio_write_request_descr,
					       ARRAY_SIZE(gpio_write_request_descr), &req);
	if (ret < 0 || (strcmp(req.direction, "output") == 0 &&
			((ret & BIT(1)) == 0 || (req.value != 0 && req.value != 1)))) {
		return -EINVAL;
	}
	if (parsed != NULL) {
		*parsed = req;
	}
	if (strcmp(req.direction, "input") == 0) {
		return linkr_debugger_gpio_set_input(desc);
	}
	if (strcmp(req.direction, "output") == 0) {
		return linkr_debugger_gpio_set_output(desc, req.value != 0);
	}
	return -EINVAL;
}


#endif /* !LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST */

static int linkr_debugger_http_append(struct linkr_debugger_http_env *env, const char *fmt, ...)
{
	va_list args;
	int written;

	if (env->len >= env->cap) {
		env->truncated = true;
		return -ENOMEM;
	}

	va_start(args, fmt);
	written = vsnprintk(env->buf + env->len, env->cap - env->len, fmt, args);
	va_end(args);

	if (written < 0) {
		return written;
	}

	if ((size_t)written >= env->cap - env->len) {
		env->len = env->cap - 1U;
		env->truncated = true;
		return -ENOMEM;
	}

	env->len += (size_t)written;
	return 0;
}

static int linkr_debugger_http_write(void *context, const char *text, size_t len)
{
	return linkr_debugger_http_append((struct linkr_debugger_http_env *)context,
					  "%.*s", (int)len, text);
}

static int linkr_debugger_http_json_string(struct linkr_debugger_http_env *env, const char *value)
{
	return linkr_debugger_json_append_string(env, linkr_debugger_http_write,
						 value, strlen(value));
}

static int linkr_debugger_http_json_begin(struct linkr_debugger_http_env *env, const char *command,
					 bool ok)
{
	int ret;

	ret = linkr_debugger_http_append(env, "{\"schema\":");
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_http_json_string(env, linkr_debugger_json_schema());
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_http_append(env, ",\"ok\":%s,\"command\":", ok ? "true" : "false");
	if (ret < 0) {
		return ret;
	}

	return linkr_debugger_http_json_string(env, command);
}

static int linkr_debugger_http_json_error_payload(char *buf, size_t len, const char *command,
					      const char *code, const char *message)
{
	struct linkr_debugger_http_env env = {
		.buf = buf,
		.cap = len,
		.len = 0U,
	};

	if (linkr_debugger_http_json_begin(&env, command, false) < 0) {
		goto done;
	}

	if (linkr_debugger_http_append(&env, ",\"error\":{\"code\":") < 0) {
		goto done;
	}

	if (linkr_debugger_http_json_string(&env, code) < 0) {
		goto done;
	}

	if (linkr_debugger_http_append(&env, ",\"message\":") < 0) {
		goto done;
	}

	if (linkr_debugger_http_json_string(&env, message) < 0) {
		goto done;
	}

	(void)linkr_debugger_http_append(&env, "}}\n");

done:
	buf[len - 1U] = '\0';
	return 0;
}

static void linkr_debugger_http_set_json_response(struct http_response_ctx *response_ctx,
					      uint8_t *buf, size_t len,
					      enum http_status status)
{
	static const struct http_header headers[] = {
		{ .name = "Cache-Control", .value = "no-store" },
	};

	response_ctx->status = status;
	response_ctx->headers = headers;
	response_ctx->header_count = ARRAY_SIZE(headers);
	response_ctx->body = buf;
	response_ctx->body_len = strnlen((char *)buf, len);
	response_ctx->final_chunk = true;
}

static void linkr_debugger_http_error(struct http_response_ctx *response_ctx, uint8_t *buf, size_t len,
				     enum http_status status, const char *command,
				     const char *code, const char *message)
{
	(void)linkr_debugger_http_json_error_payload((char *)buf, len, command, code, message);
	linkr_debugger_http_set_json_response(response_ctx, buf, len, status);
}

static int linkr_debugger_http_handle_reboot(struct http_client_ctx *client,
					   enum http_transaction_status status,
					   const struct http_request_ctx *request_ctx,
					   struct http_response_ctx *response_ctx,
					   void *user_data)
{
	static uint8_t json_buf[256];
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = sizeof(json_buf),
	};
	int ret;

	(void)request_ctx;
	(void)user_data;
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}
	if (client->method != HTTP_POST) {
		linkr_debugger_http_error(response_ctx, json_buf, sizeof(json_buf),
					 HTTP_405_METHOD_NOT_ALLOWED, "reboot",
					 "method_not_allowed", "method not allowed");
		return 0;
	}

	if (linkr_debugger_http_json_begin(&env, "reboot", true) < 0 ||
	    linkr_debugger_http_append(&env,
				      ",\"reboot_delay_ms\":%u,\"message\":\"normal cold reboot (not BOOTSEL)\"}\n",
				      LINKR_DEBUGGER_REBOOT_DELAY_MS) < 0) {
		linkr_debugger_http_error(response_ctx, json_buf, sizeof(json_buf),
					 HTTP_500_INTERNAL_SERVER_ERROR, "reboot",
					 "response_too_large", "failed to encode reboot response");
		return 0;
	}

	ret = linkr_debugger_reboot_schedule();
	if (ret < 0) {
		linkr_debugger_http_error(response_ctx, json_buf, sizeof(json_buf),
					 ret == -EALREADY ? HTTP_409_CONFLICT :
					 HTTP_500_INTERNAL_SERVER_ERROR, "reboot",
					 ret == -EALREADY ? "reboot_pending" : "reboot_failed",
					 ret == -EALREADY ? "normal cold reboot already pending" :
					 "failed to schedule normal cold reboot");
		return 0;
	}

	linkr_debugger_http_set_json_response(response_ctx, json_buf, sizeof(json_buf),
					    HTTP_202_ACCEPTED);
	return 0;
}

#if !defined(LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST)
static int linkr_debugger_http_portal_url(char *buf, size_t cap)
{
	struct linkr_debugger_net_identity identity;

	if (linkr_debugger_network_identity(&identity) < 0) {
		return -ENODEV;
	}

	return linkr_debugger_net_format_url(identity.network, buf, cap);
}

static void linkr_debugger_http_set_capport_response(struct http_response_ctx *response_ctx,
						     enum linkr_debugger_captive_method method)
{
	static char portal_url[LINKR_DEBUGGER_NET_URL_STR_LEN];
	static char body[LINKR_DEBUGGER_HTTP_CAPPORT_BODY_BUFSZ];
	static struct http_header headers[] = {
		{ .name = "Content-Type", .value = "application/captive+json" },
		{ .name = "Cache-Control", .value = "no-store" },
	};
	size_t body_len = 0U;

	if (linkr_debugger_http_portal_url(portal_url, sizeof(portal_url)) == 0 &&
	    linkr_debugger_captive_capport_body(portal_url, body, sizeof(body)) == 0) {
		body_len = strlen(body);
	}

	response_ctx->status = HTTP_200_OK;
	response_ctx->headers = headers;
	response_ctx->header_count = ARRAY_SIZE(headers);
	if (linkr_debugger_captive_method_has_body(method) && body_len > 0U) {
		response_ctx->body = (const uint8_t *)body;
		response_ctx->body_len = body_len;
	}
	response_ctx->final_chunk = true;
}

static void linkr_debugger_http_set_redirect_response(struct http_response_ctx *response_ctx)
{
	static char portal_url[LINKR_DEBUGGER_NET_URL_STR_LEN];
	static struct http_header headers[] = {
		{ .name = "Location", .value = portal_url },
		{ .name = "Cache-Control", .value = "no-store" },
	};

	if (linkr_debugger_http_portal_url(portal_url, sizeof(portal_url)) < 0) {
		response_ctx->status = HTTP_500_INTERNAL_SERVER_ERROR;
		response_ctx->final_chunk = true;
		return;
	}

	response_ctx->status = HTTP_302_FOUND;
	response_ctx->headers = headers;
	response_ctx->header_count = ARRAY_SIZE(headers);
	response_ctx->final_chunk = true;
}

static void linkr_debugger_http_set_method_not_allowed_response(
	struct http_response_ctx *response_ctx)
{
	static const struct http_header headers[] = {
		{ .name = "Cache-Control", .value = "no-store" },
	};

	response_ctx->status = HTTP_405_METHOD_NOT_ALLOWED;
	response_ctx->headers = headers;
	response_ctx->header_count = ARRAY_SIZE(headers);
	response_ctx->final_chunk = true;
}

static int linkr_debugger_http_json_power_output(struct linkr_debugger_http_env *env,
					 const struct linkr_debugger_rail_desc *rail)
{
	bool enabled = linkr_debugger_power_output_enabled(rail);

	if (linkr_debugger_http_append(env, "{\"name\":") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_json_string(env, rail->name) < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, ",\"signal\":") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_json_string(env, rail->signal) < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env,
				 ",\"gp\":%u,\"controllable\":%s,\"state\":",
				 (unsigned int)rail->pin,
				 rail->controllable ? "true" : "false") < 0) {
		return -ENOMEM;
	}

	if (!rail->controllable) {
		if (linkr_debugger_http_json_string(env, "locked") < 0) {
			return -ENOMEM;
		}

		return linkr_debugger_http_append(env, ",\"value\":null}");
	}

	if (linkr_debugger_http_json_string(env, enabled ? "on" : "off") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_http_append(env, ",\"value\":%d}", enabled ? 1 : 0);
}

static int linkr_debugger_http_json_power_outputs(struct linkr_debugger_http_env *env)
{
	if (linkr_debugger_http_append(env, "[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < linkr_debugger_rail_count; i++) {
		if (i > 0U && linkr_debugger_http_append(env, ",") < 0) {
			return -ENOMEM;
		}

		if (linkr_debugger_http_json_power_output(env, &linkr_debugger_rails[i]) < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_http_append(env, "]");
}

static int linkr_debugger_http_json_adc_note(
	struct linkr_debugger_http_env *env,
	const struct linkr_debugger_current_desc *adc)
{
	if (adc->note == NULL || adc->note[0] == '\0') {
		return 0;
	}

	if (linkr_debugger_http_append(env, ",\"note\":") < 0 ||
	    linkr_debugger_http_json_string(env, adc->note) < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_adc_role(
	struct linkr_debugger_http_env *env,
	const struct linkr_debugger_current_desc *adc)
{
	if (linkr_debugger_http_append(env, ",\"role\":") < 0 ||
	    linkr_debugger_http_json_string(env,
		linkr_debugger_adc_role_name(adc->role)) < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_adc_channels(struct linkr_debugger_http_env *env)
{
	if (linkr_debugger_http_append(env, "[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < linkr_debugger_adc_count; i++) {
		const struct linkr_debugger_current_desc *current = &linkr_debugger_currents[i];
		const char *sensor_channel;
		const char *unit;

		switch (current->kind) {
		case LINKR_DEBUGGER_ADC_KIND_CURRENT:
			sensor_channel = "current";
			unit = "A";
			break;
		case LINKR_DEBUGGER_ADC_KIND_VOLTAGE:
			sensor_channel = "voltage";
			unit = "V";
			break;
		default:
			return -EINVAL;
		}

		if (i > 0U && linkr_debugger_http_append(env, ",") < 0) {
			return -ENOMEM;
		}

		if (linkr_debugger_http_append(env,
					 "{\"name\":") < 0 ||
		    linkr_debugger_http_json_string(env, current->name) < 0 ||
		    linkr_debugger_http_append(env, ",\"signal\":") < 0 ||
		    linkr_debugger_http_json_string(env, current->signal) < 0 ||
		    linkr_debugger_http_append(env,
					 ",\"adc_index\":%u,\"sensor\":",
					 (unsigned int)current->adc_index) < 0 ||
		    linkr_debugger_http_json_string(env, current->sensor) < 0 ||
		    linkr_debugger_http_append(env,
					 ",\"sensor_channel\":\"%s\",\"unit\":\"%s\"",
					 sensor_channel, unit) < 0 ||
		    (current->role == LINKR_DEBUGGER_ADC_ROLE_PD_INPUT &&
		     linkr_debugger_http_json_adc_role(env, current) < 0) ||
		    linkr_debugger_http_json_adc_note(env, current) < 0 ||
		    linkr_debugger_http_append(env, "}") < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_http_append(env, "]");
}

static int linkr_debugger_http_json_gpio_layout(
	struct linkr_debugger_http_env *env,
	const struct linkr_debugger_safe_gpio_desc *desc);

static int linkr_debugger_http_json_safe_gpios(struct linkr_debugger_http_env *env)
{
	char name[LINKR_DEBUGGER_HTTP_GPIO_NAME_BUFSZ];
	int value;
	int ret;

	if (linkr_debugger_http_append(env, "[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < linkr_debugger_safe_gpio_count; i++) {
		const struct linkr_debugger_safe_gpio_desc *desc = &linkr_debugger_safe_gpios[i];

		if (i > 0U && linkr_debugger_http_append(env, ",") < 0) {
			return -ENOMEM;
		}

		if (!linkr_debugger_format_gpio_name(desc->pin, name, sizeof(name))) {
			strcpy(name, "GP?");
		}

		ret = linkr_debugger_gpio_get(desc, &value);
		if (ret < 0) {
			value = 0;
		}

		if (linkr_debugger_http_append(env, "{\"name\":") < 0 ||
		    linkr_debugger_http_json_string(env, name) < 0 ||
		    linkr_debugger_http_append(env, ",\"pin\":%u,\"note\":",
					     (unsigned int)desc->pin) < 0 ||
		    linkr_debugger_http_json_string(env, desc->note) < 0 ||
		    linkr_debugger_http_json_gpio_layout(env, desc) < 0 ||
		    linkr_debugger_http_append(env, ",\"value\":%d,\"direction\":",
					     value > 0 ? 1 : 0) < 0 ||
		    linkr_debugger_http_json_string(env, linkr_debugger_safe_gpio_direction_name(i)) < 0 ||
		    linkr_debugger_http_append(env, "}") < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_http_append(env, "]");
}

static int linkr_debugger_http_json_gpio_layout_groups_from(
	struct linkr_debugger_http_env *env,
	const struct linkr_debugger_gpio_layout_group_desc *groups,
	size_t group_count)
{
	if (env == NULL || (group_count > 0U && groups == NULL)) {
		return -EINVAL;
	}
	for (size_t i = 0; i < group_count; i++) {
		if (groups[i].name == NULL || groups[i].edge == NULL ||
		    !linkr_debugger_json_utf8_valid(groups[i].name, strlen(groups[i].name)) ||
		    !linkr_debugger_json_utf8_valid(groups[i].edge, strlen(groups[i].edge))) {
			return -EINVAL;
		}
	}
	if (linkr_debugger_http_append(env, "[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < group_count; i++) {
		const struct linkr_debugger_gpio_layout_group_desc *group = &groups[i];

		if (i > 0U && linkr_debugger_http_append(env, ",") < 0) {
			return -ENOMEM;
		}
		if (linkr_debugger_http_append(env, "{\"name\":") < 0 ||
		    linkr_debugger_http_json_string(env, group->name) < 0 ||
		    linkr_debugger_http_append(env, ",\"edge\":") < 0 ||
		    linkr_debugger_http_json_string(env, group->edge) < 0 ||
		    linkr_debugger_http_append(env, ",\"order\":%u}",
					     (unsigned int)group->order) < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_http_append(env, "]");
}

static int linkr_debugger_http_json_gpio_layout_groups(struct linkr_debugger_http_env *env)
{
	return linkr_debugger_http_json_gpio_layout_groups_from(
		env, linkr_debugger_gpio_layout_groups,
		linkr_debugger_gpio_layout_group_count);
}

static bool linkr_debugger_http_gpio_role_valid(const char *role)
{
	static const char *const roles[] = {
		"gpio", "adc", "i2c", "usb", "ground", "power", "dedicated",
	};

	if (role == NULL) {
		return false;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(roles); i++) {
		if (strcmp(role, roles[i]) == 0) {
			return true;
		}
	}
	return false;
}

static int linkr_debugger_http_validate_gpio_layout_catalog(
	const char *view,
	const struct linkr_debugger_gpio_layout_group_desc *groups,
	size_t group_count,
	const struct linkr_debugger_gpio_layout_cell_desc *cells,
	size_t cell_count)
{
	size_t matched_cells = 0U;

	if (view == NULL || groups == NULL || group_count == 0U ||
	    cells == NULL || cell_count == 0U ||
	    !linkr_debugger_json_utf8_valid(view, strlen(view))) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < group_count; i++) {
		size_t group_cells = 0U;

		if (groups[i].name == NULL || groups[i].edge == NULL ||
		    groups[i].rows == 0U || groups[i].columns == 0U ||
		    !linkr_debugger_json_utf8_valid(groups[i].name,
						 strlen(groups[i].name)) ||
		    !linkr_debugger_json_utf8_valid(groups[i].edge,
						 strlen(groups[i].edge))) {
			return -EINVAL;
		}
		for (size_t other = 0U; other < i; other++) {
			if (groups[other].order == groups[i].order) {
				return -EINVAL;
			}
		}

		for (size_t cell_index = 0U; cell_index < cell_count; cell_index++) {
			const struct linkr_debugger_gpio_layout_cell_desc *cell =
				&cells[cell_index];

			if (cell->group_order != groups[i].order) {
				continue;
			}
			group_cells++;
			if (cell->pin_number == 0U || cell->row >= groups[i].rows ||
			    cell->column >= groups[i].columns || cell->label == NULL ||
			    cell->signal == NULL || !linkr_debugger_http_gpio_role_valid(cell->role) ||
			    !linkr_debugger_json_utf8_valid(cell->label, strlen(cell->label)) ||
			    !linkr_debugger_json_utf8_valid(cell->signal, strlen(cell->signal)) ||
			    !linkr_debugger_json_utf8_valid(cell->role, strlen(cell->role)) ||
			    (cell->controllable && cell->gpio_pin > 29U) ||
			    (cell->output_capable && !cell->controllable)) {
				return -EINVAL;
			}
		}
		if (group_cells != (size_t)groups[i].rows * groups[i].columns) {
			return -EINVAL;
		}
		matched_cells += group_cells;
	}

	return matched_cells == cell_count ? 0 : -EINVAL;
}

static int linkr_debugger_http_json_gpio_layout_catalog_from(
	struct linkr_debugger_http_env *env,
	const char *view,
	const struct linkr_debugger_gpio_layout_group_desc *groups,
	size_t group_count,
	const struct linkr_debugger_gpio_layout_cell_desc *cells,
	size_t cell_count)
{
	if (env == NULL || linkr_debugger_http_validate_gpio_layout_catalog(
				   view, groups, group_count, cells, cell_count) < 0) {
		return -EINVAL;
	}

	if (linkr_debugger_http_append(env, "{\"view\":") < 0 ||
	    linkr_debugger_http_json_string(env, view) < 0 ||
	    linkr_debugger_http_append(env, ",\"groups\":[") < 0) {
		return -ENOMEM;
	}

	for (size_t i = 0U; i < group_count; i++) {
		const struct linkr_debugger_gpio_layout_group_desc *group = &groups[i];
		bool first_cell = true;

		if ((i > 0U && linkr_debugger_http_append(env, ",") < 0) ||
		    linkr_debugger_http_append(env, "{\"name\":") < 0 ||
		    linkr_debugger_http_json_string(env, group->name) < 0 ||
		    linkr_debugger_http_append(env, ",\"edge\":") < 0 ||
		    linkr_debugger_http_json_string(env, group->edge) < 0 ||
		    linkr_debugger_http_append(env,
				     ",\"order\":%u,\"rows\":%u,\"columns\":%u,\"cells\":[",
				     (unsigned int)group->order,
				     (unsigned int)group->rows,
				     (unsigned int)group->columns) < 0) {
			return -ENOMEM;
		}

		for (size_t cell_index = 0U; cell_index < cell_count; cell_index++) {
			const struct linkr_debugger_gpio_layout_cell_desc *cell =
				&cells[cell_index];
			char gpio_name[LINKR_DEBUGGER_HTTP_GPIO_NAME_BUFSZ];

			if (cell->group_order != group->order) {
				continue;
			}
			if ((!first_cell && linkr_debugger_http_append(env, ",") < 0) ||
			    linkr_debugger_http_append(env,
					     "{\"pinNumber\":%u,\"row\":%u,\"column\":%u,\"label\":",
					     (unsigned int)cell->pin_number,
					     (unsigned int)cell->row,
					     (unsigned int)cell->column) < 0 ||
			    linkr_debugger_http_json_string(env, cell->label) < 0 ||
			    linkr_debugger_http_append(env, ",\"signal\":") < 0 ||
			    linkr_debugger_http_json_string(env, cell->signal) < 0 ||
			    linkr_debugger_http_append(env, ",\"role\":") < 0 ||
			    linkr_debugger_http_json_string(env, cell->role) < 0 ||
			    linkr_debugger_http_append(
				    env, ",\"controllable\":%s,\"outputCapable\":%s",
				    cell->controllable ? "true" : "false",
				    cell->output_capable ? "true" : "false") < 0) {
				return -ENOMEM;
			}
			if (cell->controllable) {
				if (!linkr_debugger_format_gpio_name(
					    cell->gpio_pin, gpio_name, sizeof(gpio_name)) ||
				    linkr_debugger_http_append(env, ",\"gpioName\":") < 0 ||
				    linkr_debugger_http_json_string(env, gpio_name) < 0) {
					return -ENOMEM;
				}
			}
			if (linkr_debugger_http_append(env, "}") < 0) {
				return -ENOMEM;
			}
			first_cell = false;
		}
		if (linkr_debugger_http_append(env, "]}") < 0) {
			return -ENOMEM;
		}
	}

	return linkr_debugger_http_append(env, "]}");
}

static int linkr_debugger_http_json_gpio_layout_catalog(
	struct linkr_debugger_http_env *env)
{
	return linkr_debugger_http_json_gpio_layout_catalog_from(
		env, linkr_debugger_gpio_layout_view,
		linkr_debugger_gpio_layout_groups,
		linkr_debugger_gpio_layout_group_count,
		linkr_debugger_gpio_layout_cells,
		linkr_debugger_gpio_layout_cell_count);
}

static int linkr_debugger_http_json_gpio_layout(struct linkr_debugger_http_env *env,
					       const struct linkr_debugger_safe_gpio_desc *desc)
{
	if (desc->layout_group == NULL || desc->layout_group[0] == '\0') {
		return 0;
	}
	if (desc->layout_label == NULL) {
		return -EINVAL;
	}
	if (linkr_debugger_http_append(env, ",\"layoutGroup\":") < 0 ||
	    linkr_debugger_http_json_string(env, desc->layout_group) < 0 ||
	    linkr_debugger_http_append(env, ",\"layoutLabel\":") < 0 ||
	    linkr_debugger_http_json_string(env, desc->layout_label) < 0 ||
	    linkr_debugger_http_append(env, ",\"layoutRow\":%u,\"layoutColumn\":%u",
				     (unsigned int)desc->layout_row,
				     (unsigned int)desc->layout_column) < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_current_reading(struct linkr_debugger_http_env *env,
					       const struct linkr_debugger_current_desc *current,
					       const struct linkr_debugger_current_sample *sample)
{
	if (linkr_debugger_http_append(env, "{\"name\":") < 0 ||
	    linkr_debugger_http_json_string(env, current->name) < 0 ||
	    linkr_debugger_http_append(env, ",\"signal\":") < 0 ||
	    linkr_debugger_http_json_string(env, current->signal) < 0 ||
	    linkr_debugger_http_json_adc_note(env, current) < 0 ||
	    linkr_debugger_http_json_adc_role(env, current) < 0 ||
	    linkr_debugger_http_append(env, ",\"power_enabled\":%s,",
				     sample->rail_enabled ? "true" : "false") < 0) {
		return -ENOMEM;
	}

	if (sample->raw_available) {
		if (linkr_debugger_http_append(env, "\"raw\":%d,", sample->raw) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "\"raw\":null,") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, "\"mv\":%d,\"voltage_valid\":%s,\"voltage_uv\":",
				 sample->mv, sample->voltage_valid ? "true" : "false") < 0) {
		return -ENOMEM;
	}
	if (sample->voltage_valid) {
		if (linkr_debugger_http_append(env, "%d", sample->voltage_uv) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "null") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env,
				 ",\"sensor_channel\":\"current\",\"unit\":\"A\""
				 ",\"sensor_value\":{\"val1\":%d,\"val2\":%d},\"current_ua\":%d}",
				 sample->value.val1,
				 sample->value.val2,
				 sample->current_ua) < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_voltage_reading(struct linkr_debugger_http_env *env,
					       const struct linkr_debugger_current_desc *adc,
					       const struct linkr_debugger_current_sample *sample)
{
	if (linkr_debugger_http_append(env, "{\"name\":") < 0 ||
	    linkr_debugger_http_json_string(env, adc->name) < 0 ||
	    linkr_debugger_http_append(env, ",\"signal\":") < 0 ||
	    linkr_debugger_http_json_string(env, adc->signal) < 0 ||
	    linkr_debugger_http_json_adc_note(env, adc) < 0 ||
	    linkr_debugger_http_json_adc_role(env, adc) < 0) {
		return -ENOMEM;
	}

	if (sample->raw_available) {
		if (linkr_debugger_http_append(env, ",\"raw\":%d", sample->raw) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, ",\"raw\":null") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env,
					 ",\"mv\":%d,\"sensor_channel\":\"voltage\",\"unit\":\"V\""
					 ",\"sensor_value\":{\"val1\":%d,\"val2\":%d}}",
					 sample->mv,
					 sample->value.val1,
					 sample->value.val2) < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_adc_reading(struct linkr_debugger_http_env *env,
					 const struct linkr_debugger_current_desc *adc,
					 const struct linkr_debugger_current_sample *sample)
{
	switch (adc->kind) {
	case LINKR_DEBUGGER_ADC_KIND_CURRENT:
		return linkr_debugger_http_json_current_reading(env, adc, sample);
	case LINKR_DEBUGGER_ADC_KIND_VOLTAGE:
		return linkr_debugger_http_json_voltage_reading(env, adc, sample);
	default:
		return -EINVAL;
	}
}

static int linkr_debugger_http_json_watchdog_status(struct linkr_debugger_http_env *env)
{
	struct linkr_debugger_watchdog_status status;

	linkr_debugger_watchdog_status_get(&status);

	return linkr_debugger_http_append(env,
				     "{\"supported\":%s,\"automatic\":%s,\"healthy\":%s,"
				     "\"armed\":%s,\"timeout_ms\":%u,"
				     "\"bootloader_on_timeout\":%s,"
				     "\"fault_injection_available\":%s,"
				     "\"fault_injection_armed\":%s,\"failing_service\":",
				     status.supported ? "true" : "false",
				     status.automatic ? "true" : "false",
				     status.healthy ? "true" : "false",
				     status.armed ? "true" : "false",
				     (unsigned int)status.timeout_ms,
				     status.bootloader_on_timeout ? "true" : "false",
				     status.fault_injection_available ? "true" : "false",
				     status.fault_injection_armed ? "true" : "false") < 0 ||
	       linkr_debugger_http_json_string(env,
				       status.failing_service != NULL ? status.failing_service : "") < 0 ||
	       linkr_debugger_http_append(env, "}") < 0 ? -ENOMEM : 0;
}

static int linkr_debugger_http_json_pd_fields(struct linkr_debugger_http_env *env,
					      const struct linkr_debugger_pd_status *status)
{
	static const char *const protocol_names[] = {
		"none", "bc", "qc2", "qc3", "pd", "epr",
	};
	const char *protocol = status->protocol < ARRAY_SIZE(protocol_names) ?
		protocol_names[status->protocol] : "unknown";

	if (linkr_debugger_http_append(env,
		"\"available\":%s,\"mode\":%u,\"voltage_mv\":%u,"
		"\"gear\":%u,\"pps_mv\":%u,\"pd\":%s,\"qc2\":%s,\"qc3\":%s,"
		"\"bc\":%s,\"epr\":%s,\"avs\":%s,\"max_current_ma\":%u,"
		"\"last_error\":%d,\"protocol\":\"%s\",\"board_max_voltage_mv\":20000,"
		"\"capabilities_valid\":%s,\"fixed_profiles\":[",
		status->available ? "true" : "false",
		(unsigned int)status->mode,
		(unsigned int)status->voltage_mv,
		(unsigned int)status->gear,
		(unsigned int)status->pps_mv,
		status->pd_active ? "true" : "false",
		status->qc2 ? "true" : "false",
		status->qc3 ? "true" : "false",
		status->bc ? "true" : "false",
		status->epr ? "true" : "false",
		status->avs ? "true" : "false",
		(unsigned int)status->max_current_ma,
		status->last_error,
		protocol,
		status->capabilities_valid ? "true" : "false") < 0) return -ENOMEM;

	for (size_t i = 0; i < status->fixed_count; i++) {
		if ((i > 0U && linkr_debugger_http_append(env, ",") < 0) ||
		    linkr_debugger_http_append(env,
			"{\"voltage_mv\":%u,\"max_current_ma\":%u}",
			(unsigned int)status->fixed[i].voltage_mv,
			(unsigned int)status->fixed[i].max_current_ma) < 0) return -ENOMEM;
	}
	if (linkr_debugger_http_append(env, "],\"pps_ranges\":[") < 0) return -ENOMEM;
	for (size_t i = 0; i < status->pps_count; i++) {
		if ((i > 0U && linkr_debugger_http_append(env, ",") < 0) ||
		    linkr_debugger_http_append(env,
			"{\"min_voltage_mv\":%u,\"max_voltage_mv\":%u,\"step_mv\":%u,"
			"\"max_current_ma\":%u}",
			(unsigned int)status->pps[i].min_voltage_mv,
			(unsigned int)status->pps[i].max_voltage_mv,
			(unsigned int)status->pps[i].step_mv,
			(unsigned int)status->pps[i].max_current_ma) < 0) return -ENOMEM;
	}
	if (linkr_debugger_http_append(env, "],\"avs_ranges\":[") < 0) return -ENOMEM;
	for (size_t i = 0; i < status->avs_count; i++) {
		if ((i > 0U && linkr_debugger_http_append(env, ",") < 0) ||
		    linkr_debugger_http_append(env,
			"{\"min_voltage_mv\":%u,\"max_voltage_mv\":%u,\"step_mv\":%u,"
			"\"max_power_w\":%u}",
			(unsigned int)status->avs_ranges[i].min_voltage_mv,
			(unsigned int)status->avs_ranges[i].max_voltage_mv,
			(unsigned int)status->avs_ranges[i].step_mv,
			(unsigned int)status->avs_ranges[i].max_power_w) < 0) return -ENOMEM;
	}
	return linkr_debugger_http_append(env, "]") < 0 ? -ENOMEM : 0;
}

static int linkr_debugger_http_json_pd_status(struct linkr_debugger_http_env *env,
					      const struct linkr_debugger_pd_status *status)
{
	return linkr_debugger_http_append(env, "{") < 0 ||
	       linkr_debugger_http_json_pd_fields(env, status) < 0 ||
	       linkr_debugger_http_append(env, "}") < 0 ? -ENOMEM : 0;
}

static int linkr_debugger_http_json_switches(struct linkr_debugger_http_env *env)
{
	if (linkr_debugger_http_append(env, "{\"sd\":{\"route\":") < 0 ||
	    linkr_debugger_http_json_string(env, linkr_debugger_sd_route_name()) < 0 ||
	    linkr_debugger_http_append(env,
					",\"routes\":[\"target\",\"usb-reader\"],"
					"\"requires_confirm\":false},\"tf_wp\":{\"route\":") < 0 ||
	    linkr_debugger_http_json_string(env, linkr_debugger_tf_wp_route_name()) < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env,
				",\"routes\":[\"writable\",\"protected\"],"
				"\"requires_confirm\":false}") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_http_append(env, "}") < 0 ? -ENOMEM : 0;
}

static int linkr_debugger_http_json_availability(struct linkr_debugger_http_env *env,
						    bool available, const char *reason)
{
	if (linkr_debugger_http_append(env, "{\"available\":%s,\"reason\":",
				       available ? "true" : "false") < 0 ||
	    linkr_debugger_http_json_string(env, reason != NULL ? reason : "") < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_json_board_monitoring(struct linkr_debugger_http_env *env)
{
	struct linkr_debugger_monitoring_snapshot snapshot;

	linkr_debugger_monitoring_snapshot_get(&snapshot);

	if (linkr_debugger_http_json_availability(env, snapshot.temperature.available,
					      snapshot.temperature.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.temperature.available) {
		if (linkr_debugger_http_append(env, ",\"source\":") < 0 ||
		    linkr_debugger_http_json_string(env, snapshot.temperature.source) < 0 ||
		    linkr_debugger_http_append(env,
					     ",\"celsius\":{\"val1\":%d,\"val2\":%d}}",
					     snapshot.temperature.celsius_val1,
					     snapshot.temperature.celsius_val2) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.temperature.error != 0) {
		if (linkr_debugger_http_append(env, ",\"error\":%d}", snapshot.temperature.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, ",\"heap\":") < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.heap.available,
					      snapshot.heap.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.heap.available) {
		if (linkr_debugger_http_append(env,
					     ",\"source\":") < 0 ||
		    linkr_debugger_http_json_string(env, snapshot.heap.source) < 0 ||
		    linkr_debugger_http_append(env,
					     ",\"free_bytes\":%u,\"allocated_bytes\":%u,"
					     "\"max_allocated_bytes\":%u,\"total_bytes\":%u}",
					     (unsigned int)snapshot.heap.free_bytes,
					     (unsigned int)snapshot.heap.allocated_bytes,
					     (unsigned int)snapshot.heap.max_allocated_bytes,
					     (unsigned int)snapshot.heap.total_bytes) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.heap.error != 0) {
		if (linkr_debugger_http_append(env, ",\"error\":%d}", snapshot.heap.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, ",\"memory\":") < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.memory.available,
					      snapshot.memory.reason) < 0 ||
	    linkr_debugger_http_append(env, ",\"source\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.source) < 0 ||
	    linkr_debugger_http_append(env, ",\"coverage\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.coverage) < 0 ||
	    linkr_debugger_http_append(env,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.pressure_pct_x100) < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.limiting_component) < 0 ||
	    linkr_debugger_http_append(env, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.limiting_name) < 0 ||
	    linkr_debugger_http_append(env,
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
	    linkr_debugger_http_json_string(env, snapshot.memory.stacks.max_pressure_thread) < 0 ||
	    linkr_debugger_http_append(env, "},\"current_pressure\":") < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.memory.current_pressure.available,
						  snapshot.memory.current_pressure.reason) < 0 ||
	    linkr_debugger_http_append(env, ",\"coverage\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.current_pressure.coverage) < 0 ||
	    linkr_debugger_http_append(env,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.current_pressure.pressure_pct_x100) < 0 ||
	    linkr_debugger_http_json_string(env,
					 snapshot.memory.current_pressure.limiting_component) < 0 ||
	    linkr_debugger_http_append(env, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.current_pressure.limiting_name) < 0 ||
	    linkr_debugger_http_append(env, ",\"tie_count\":%u},\"peak_pressure\":",
				     (unsigned int)snapshot.memory.current_pressure.tie_count) < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.memory.peak_pressure.available,
						  snapshot.memory.peak_pressure.reason) < 0 ||
	    linkr_debugger_http_append(env, ",\"coverage\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.peak_pressure.coverage) < 0 ||
	    linkr_debugger_http_append(env,
				     ",\"pressure_pct_x100\":%u,\"limiting_component\":",
				     (unsigned int)snapshot.memory.peak_pressure.pressure_pct_x100) < 0 ||
	    linkr_debugger_http_json_string(env,
					 snapshot.memory.peak_pressure.limiting_component) < 0 ||
	    linkr_debugger_http_append(env, ",\"limiting_name\":") < 0 ||
	    linkr_debugger_http_json_string(env, snapshot.memory.peak_pressure.limiting_name) < 0 ||
	    linkr_debugger_http_append(env, ",\"tie_count\":%u,\"since\":",
				     (unsigned int)snapshot.memory.peak_pressure.tie_count) < 0 ||
	    linkr_debugger_http_json_string(env, "boot") < 0 ||
	    linkr_debugger_http_append(env, "}}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, ",\"runtime\":") < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.runtime.available,
					      snapshot.runtime.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.runtime.available) {
		if (linkr_debugger_http_append(env,
					     ",\"uptime_ms\":%lld,\"uptime_seconds\":%llu}",
					     (long long)snapshot.runtime.uptime_ms,
					     (unsigned long long)snapshot.runtime.uptime_seconds) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.runtime.error != 0) {
		if (linkr_debugger_http_append(env, ",\"error\":%d}", snapshot.runtime.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "}") < 0) {
		return -ENOMEM;
	}

	if (linkr_debugger_http_append(env, ",\"cpu\":") < 0 ||
	    linkr_debugger_http_json_availability(env, snapshot.cpu.available,
					      snapshot.cpu.reason) < 0) {
		return -ENOMEM;
	}
	if (snapshot.cpu.available) {
		if (linkr_debugger_http_append(env,
					     ",\"active_pct_x100\":%u,\"window_ms\":%u,"
					     "\"busy_cycles_delta\":%llu,\"total_cycles_delta\":%llu}",
					     (unsigned int)snapshot.cpu.active_pct_x100,
					     (unsigned int)snapshot.cpu.window_ms,
					     snapshot.cpu.busy_cycles_delta,
					     snapshot.cpu.total_cycles_delta) < 0) {
			return -ENOMEM;
		}
	} else if (snapshot.cpu.error != 0) {
		if (linkr_debugger_http_append(env, ",\"error\":%d}", snapshot.cpu.error) < 0) {
			return -ENOMEM;
		}
	} else if (linkr_debugger_http_append(env, "}") < 0) {
		return -ENOMEM;
	}

	return linkr_debugger_http_append(env, "}");
}

static int linkr_debugger_http_handle_status(struct http_client_ctx *client,
					 enum http_transaction_status status,
					 const struct http_request_ctx *request_ctx,
					 struct http_response_ctx *response_ctx,
					 void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_config_service_status config_status;
	struct linkr_debugger_pd_status pd_status;
	const struct linkr_debugger_config_service_status *config_status_ptr = NULL;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_STATUS_JSON_BUFSZ,
	};

	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	if (client->method != HTTP_GET) {
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "status", "method_not_allowed", "method not allowed");
		return 0;
	}

	if (linkr_debugger_config_service_status_get(&config_status) ==
	    LINKR_DEBUGGER_CONFIG_SERVICE_OK) {
		config_status_ptr = &config_status;
	}
	(void)linkr_debugger_pd_get_status_short(&pd_status);

	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	if (linkr_debugger_http_json_begin(&env, "status", true) < 0 ||
	    linkr_debugger_http_append(&env,
				     ",\"project\":\"radxa-linkr-debugger\",\"build\":{\"profile\":") < 0 ||
	    linkr_debugger_http_json_string(&env, linkr_debugger_build_profile()) < 0 ||
	    linkr_debugger_http_append(&env, ",\"image_version\":") < 0 ||
	    linkr_debugger_http_json_string(&env, linkr_debugger_build_image_version()) < 0 ||
	    linkr_debugger_http_append(&env, "},\"mcu\":") < 0 ||
	    linkr_debugger_http_json_string(&env, linkr_debugger_mcu_name()) < 0 ||
	    linkr_debugger_http_append(&env, ",\"usb\":") < 0 ||
	    linkr_debugger_http_json_string(&env, linkr_debugger_usb_mode()) < 0 ||
	    linkr_debugger_http_append(&env, ",\"power_capture_protocol\":") < 0 ||
	    linkr_debugger_http_json_string(&env, linkr_debugger_power_capture_protocol()) < 0 ||
	    linkr_debugger_http_append(&env,
				 ",\"power_inputs\":[{\"name\":\"5v_fin\",\"controllable\":false,\"measured\":false}]"
				 ",\"power_outputs\":") < 0 ||
	    linkr_debugger_http_json_power_outputs(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"switches\":") < 0 ||
	    linkr_debugger_http_json_switches(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"adc_channels\":") < 0 ||
	    linkr_debugger_http_json_adc_channels(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"watchdog\":") < 0 ||
	    linkr_debugger_http_json_watchdog_status(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"pd\":") < 0 ||
	    linkr_debugger_http_json_pd_status(&env, &pd_status) < 0 ||
	    linkr_debugger_http_append(&env, ",\"board_monitoring\":{\"temperature\":") < 0 ||
	    linkr_debugger_http_json_board_monitoring(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"gpio_layout_groups\":") < 0 ||
	    linkr_debugger_http_json_gpio_layout_groups(&env) < 0 ||
	    linkr_debugger_http_append(&env, ",\"gpios\":") < 0 ||
	    linkr_debugger_http_json_safe_gpios(&env) < 0) {
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_500_INTERNAL_SERVER_ERROR, "status",
				     "response_too_large", "failed to encode status response");
		return 0;
	}

	if (config_status_ptr != NULL) {
		struct linkr_debugger_config_summary_buffer config_summary_buffer = {
			.data = env.buf,
			.capacity = env.cap,
			.length = env.len,
			.tail_reserve = 2U,
		};

		(void)linkr_debugger_config_summary_append(&config_summary_buffer,
						   config_status_ptr);
		env.len = config_summary_buffer.length;
	}

	if (linkr_debugger_http_append(&env, "}\n") < 0) {
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_500_INTERNAL_SERVER_ERROR, "status",
				     "response_too_large", "failed to encode status response");
		return 0;
	}
	k_mutex_unlock(&linkr_debugger_http_lock);

	linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
	return 0;
}

static int linkr_debugger_http_handle_power(struct http_client_ctx *client,
					enum http_transaction_status status,
					const struct http_request_ctx *request_ctx,
					struct http_response_ctx *response_ctx,
					void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	char *path;
	const struct linkr_debugger_rail_desc *rail = NULL;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};

	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	path = strchr((char *)client->url_buffer + strlen("/api/v1/power"), '/');
	if (path != NULL) {
		rail = linkr_debugger_find_rail(path + 1);
		if (rail == NULL) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "power", "unknown_power_output",
					     "unknown power output");
			return 0;
		}
	}

	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	switch (client->method) {
	case HTTP_GET:
		if (linkr_debugger_http_json_begin(&env, "power", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":") < 0 ||
		    linkr_debugger_http_json_string(&env, rail == NULL ? "list" : "get") < 0) {
			break;
		}

		if (rail == NULL) {
			if (linkr_debugger_http_append(&env, ",\"power_outputs\":") < 0 ||
			    linkr_debugger_http_json_power_outputs(&env) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"power_inputs\":[{\"name\":\"5v_fin\",\"controllable\":false,\"measured\":false}]}\n") < 0) {
				break;
			}
		} else if (linkr_debugger_http_append(&env, ",\"power_output\":") < 0 ||
			   linkr_debugger_http_json_power_output(&env, rail) < 0 ||
			   linkr_debugger_http_append(&env, "}\n") < 0) {
			break;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	case HTTP_PUT: {
		int ret;

		if (rail == NULL) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "power", "missing_power_output",
					     "missing power output in URL");
			return 0;
		}

		if (request_ctx->data == NULL || request_ctx->data_len == 0U) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "power", "missing_body",
					     "missing JSON request body");
			return 0;
		}

		ret = linkr_debugger_http_control_power(rail->name,
						 request_ctx->data, request_ctx->data_len);
		if (ret == -EINVAL || ret == -ERANGE || ret == -ENOTSUP) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "power", "invalid_state",
					     "state must be on/off or 1/0");
			return 0;
		}
		if (ret == -EPERM) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_403_FORBIDDEN,
					     "power", "power_output_locked",
					     "power output is locked in this build");
			return 0;
		}
		if (ret < 0) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR,
					     "power", "set_failed",
					     "failed to set power output");
			return 0;
		}

		linkr_debugger_ws_publish_state_change();

		if (linkr_debugger_http_json_begin(&env, "power", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"set\",\"power_output\":") < 0 ||
		    linkr_debugger_http_json_power_output(&env, rail) < 0 ||
		    linkr_debugger_http_append(&env, "}\n") < 0) {
			break;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;
	}

	default:
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "power", "method_not_allowed", "method not allowed");
		return 0;
	}

	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
			     "power", "response_too_large", "failed to encode power response");
	return 0;
}

static int linkr_debugger_http_handle_adc(struct http_client_ctx *client,
				      enum http_transaction_status status,
				      const struct http_request_ctx *request_ctx,
				      struct http_response_ctx *response_ctx,
				      void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	const struct linkr_debugger_current_desc *single = NULL;
	char *query;

	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	if (client->method != HTTP_GET) {
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "adc", "method_not_allowed", "method not allowed");
		return 0;
	}

	query = strchr((char *)client->url_buffer, '?');
	while (query != NULL) {
		++query;
		if (strncmp(query, "channel=", 8U) == 0) {
			break;
		}
		query = strchr(query, '&');
	}
	if (query != NULL) {
		char *end = strchr(query, '&');

		if (end != NULL) {
			*end = '\0';
		}
		single = linkr_debugger_find_adc(query + 8U);
		if (single == NULL) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "adc", "unknown_channel", "unknown adc channel");
			return 0;
		}
	}

	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	if (linkr_debugger_http_json_begin(&env, "adc", true) < 0 ||
	    linkr_debugger_http_append(&env, ",\"action\":\"read\",\"readings\":[") < 0) {
		goto too_large;
	}

	for (size_t i = 0; i < linkr_debugger_adc_count; i++) {
		struct linkr_debugger_current_sample sample;
		const struct linkr_debugger_current_desc *current = &linkr_debugger_currents[i];
		int ret;

		if (single != NULL && current != single) {
			continue;
		}

		ret = linkr_debugger_current_read(current, &sample);
		if (ret < 0) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR,
					     "adc", "read_failed", "failed to read adc channel");
			return 0;
		}

		if (env.len > 0U && env.buf[env.len - 1U] != '[' &&
		    linkr_debugger_http_append(&env, ",") < 0) {
			goto too_large;
		}

		if (linkr_debugger_http_json_adc_reading(&env, current, &sample) < 0) {
			goto too_large;
		}
	}

	if (linkr_debugger_http_append(&env, "]}\n") < 0) {
		goto too_large;
	}

	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
	return 0;

too_large:
	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
			     "adc", "response_too_large", "failed to encode adc response");
	return 0;
}

static int linkr_debugger_http_handle_switch(struct http_client_ctx *client,
				 enum http_transaction_status status,
				 const struct http_request_ctx *request_ctx,
				 struct http_response_ctx *response_ctx,
				 void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	char *path;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};

	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	path = strchr((char *)client->url_buffer + strlen("/api/v1/switch"), '/');
	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	switch (client->method) {
	case HTTP_GET:
		if (path == NULL) {
			if (linkr_debugger_http_json_begin(&env, "switch", true) < 0 ||
			    linkr_debugger_http_append(&env, ",\"action\":\"list\",\"switches\":") < 0 ||
			    linkr_debugger_http_json_switches(&env) < 0 ||
			    linkr_debugger_http_append(&env, "}\n") < 0) {
				break;
			}
		} else if (strcmp(path + 1, "sd") == 0) {
			if (linkr_debugger_http_json_begin(&env, "switch", true) < 0 ||
			    linkr_debugger_http_append(&env, ",\"action\":\"get\",\"name\":\"sd\",\"route\":") < 0 ||
			    linkr_debugger_http_json_string(&env, linkr_debugger_sd_route_name()) < 0 ||
			    linkr_debugger_http_append(&env,
					    ",\"routes\":[\"target\",\"usb-reader\"],"
					    "\"requires_confirm\":false}\n") < 0) {
				break;
			}
		} else if (strcmp(path + 1, "tf_wp") == 0) {
			if (linkr_debugger_http_json_begin(&env, "switch", true) < 0 ||
			    linkr_debugger_http_append(&env, ",\"action\":\"get\",\"name\":\"tf_wp\",\"route\":") < 0 ||
			    linkr_debugger_http_json_string(&env, linkr_debugger_tf_wp_route_name()) < 0 ||
			    linkr_debugger_http_append(&env,
					    ",\"routes\":[\"writable\",\"protected\"],"
					    "\"requires_confirm\":false}\n") < 0) {
				break;
			}
		} else {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "switch", "not_found", "unknown switch");
			return 0;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	case HTTP_PUT: {
		int ret;

		if (path == NULL) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "switch", "missing_switch", "missing switch name in URL");
			return 0;
		}

		if (request_ctx->data == NULL || request_ctx->data_len == 0U) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "switch", "missing_body", "missing JSON request body");
			return 0;
		}

		ret = linkr_debugger_http_control_switch(path + 1,
						  request_ctx->data, request_ctx->data_len);
		if (ret == -EINVAL) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "switch", "invalid_route",
					     "route must be valid for the selected switch");
			return 0;
		}
		if (ret == -ENOENT) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "switch", "not_found", "unknown switch");
			return 0;
		}

		if (ret < 0) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "switch", "set_failed", "failed to set switch route");
			return 0;
		}

		linkr_debugger_ws_publish_state_change();

		if (linkr_debugger_http_json_begin(&env, "switch", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"route\",\"name\":") < 0 ||
		    linkr_debugger_http_json_string(&env, path + 1) < 0 ||
		    linkr_debugger_http_append(&env, ",\"route\":") < 0 ||
		    linkr_debugger_http_json_string(&env,
			    strcmp(path + 1, "sd") == 0 ? linkr_debugger_sd_route_name() :
			    linkr_debugger_tf_wp_route_name()) < 0 ||
		    linkr_debugger_http_append(&env, "}\n") < 0) {
			break;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;
	}

	default:
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_405_METHOD_NOT_ALLOWED,
				     "switch", "method_not_allowed", "method not allowed");
		return 0;
	}

	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
			     "switch", "response_too_large", "failed to encode switch response");
	return 0;
}

static int linkr_debugger_http_handle_gpio(struct http_client_ctx *client,
				       enum http_transaction_status status,
				       const struct http_request_ctx *request_ctx,
				       struct http_response_ctx *response_ctx,
				       void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	char *path;
	char name[LINKR_DEBUGGER_HTTP_GPIO_NAME_BUFSZ];
	char identifier[LINKR_DEBUGGER_HTTP_GPIO_IDENT_BUFSZ];
	const struct linkr_debugger_safe_gpio_desc *desc = NULL;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};

	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}
	if (strcmp((char *)client->url_buffer, "/api/v1/gpio/layout") == 0) {
		k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
		if (client->method != HTTP_GET) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_405_METHOD_NOT_ALLOWED, "gpio",
					     "method_not_allowed", "method not allowed");
			k_mutex_unlock(&linkr_debugger_http_lock);
			return 0;
		}

		if (linkr_debugger_http_json_begin(&env, "gpio", true) < 0 ||
		    linkr_debugger_http_append(&env,
					     ",\"action\":\"layout\",\"layout\":") < 0 ||
		    linkr_debugger_http_json_gpio_layout_catalog(&env) < 0 ||
		    linkr_debugger_http_append(&env, "}\n") < 0) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "gpio",
					     "response_too_large",
					     "failed to encode GPIO layout response");
			return 0;
		}
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf,
						 env.cap, HTTP_200_OK);
		return 0;
	}

	path = strchr((char *)client->url_buffer + strlen("/api/v1/gpio"), '/');
	if (path != NULL) {
		if (!linkr_debugger_http_percent_decode(path + 1, identifier, sizeof(identifier))) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "gpio", "invalid_gpio",
					     "GPIO target must be GP13, 13, or an allowlist note such as CON_MAS");
			return 0;
		}

		desc = linkr_debugger_find_safe_gpio_by_identifier(identifier);
		if (desc == NULL) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_403_FORBIDDEN,
					     "gpio", "not_allowed", "GPIO is not in the allowlist");
			return 0;
		}
	}

	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	switch (client->method) {
	case HTTP_GET:
		if (desc == NULL) {
			if (linkr_debugger_http_json_begin(&env, "gpio", true) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"action\":\"list\",\"gpio_layout_groups\":") < 0 ||
			    linkr_debugger_http_json_gpio_layout_groups(&env) < 0 ||
			    linkr_debugger_http_append(&env, ",\"gpios\":") < 0 ||
			    linkr_debugger_http_json_safe_gpios(&env) < 0 ||
			    linkr_debugger_http_append(&env, ",\"reserved\":") < 0 ||
			    linkr_debugger_http_json_string(&env, linkr_debugger_reserved_gpios()) < 0 ||
			    linkr_debugger_http_append(&env, "}\n") < 0) {
				break;
			}
		} else {
			int value;
			int ret = linkr_debugger_gpio_get(desc, &value);
			if (ret < 0) {
				k_mutex_unlock(&linkr_debugger_http_lock);
				linkr_debugger_http_error(response_ctx, json_buf, env.cap,
						     HTTP_500_INTERNAL_SERVER_ERROR,
						     "gpio", "read_failed", "failed to read GPIO");
				return 0;
			}

			if (!linkr_debugger_format_gpio_name(desc->pin, name, sizeof(name))) {
				strcpy(name, "GP?");
			}

			if (linkr_debugger_http_json_begin(&env, "gpio", true) < 0 ||
			    linkr_debugger_http_append(&env, ",\"action\":\"get\",\"gpio\":{\"name\":") < 0 ||
			    linkr_debugger_http_json_string(&env, name) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"pin\":%u,\"note\":", (unsigned int)desc->pin) < 0 ||
			    linkr_debugger_http_json_string(&env, desc->note) < 0 ||
			    linkr_debugger_http_json_gpio_layout(&env, desc) < 0 ||
			    linkr_debugger_http_append(&env, ",\"direction\":") < 0 ||
			    linkr_debugger_http_json_string(&env,
				    linkr_debugger_safe_gpio_direction(desc)) < 0 ||
			    linkr_debugger_http_append(&env, ",\"value\":%d}}\n",
					     value > 0 ? 1 : 0) < 0) {
				break;
			}
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	case HTTP_PUT: {
		struct linkr_debugger_http_gpio_write_request req = { 0 };
		bool input_requested;
		bool output_requested;
		int ret;

		if (desc == NULL) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "gpio", "missing_gpio", "missing GPIO in URL");
			return 0;
		}

		if (request_ctx->data == NULL || request_ctx->data_len == 0U) {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "gpio", "missing_body", "missing JSON request body");
			return 0;
		}

		ret = linkr_debugger_http_control_gpio(identifier, request_ctx->data,
						request_ctx->data_len, &req);
		input_requested = strcmp(req.direction, "input") == 0;
		output_requested = strcmp(req.direction, "output") == 0;
		if (ret < 0) {
			const struct linkr_debugger_gpio_error *gpio_error;

			k_mutex_unlock(&linkr_debugger_http_lock);
			if (!input_requested && !output_requested) {
				linkr_debugger_http_error(response_ctx, json_buf, env.cap,
						     HTTP_400_BAD_REQUEST, "gpio", "invalid_request",
						     "output requires value 0 or 1");
				return 0;
			}
			gpio_error = linkr_debugger_gpio_configure_error(output_requested, ret);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     gpio_error->forbidden ? HTTP_403_FORBIDDEN :
					     gpio_error->busy ? HTTP_409_CONFLICT :
							      HTTP_500_INTERNAL_SERVER_ERROR,
					     "gpio", gpio_error->code, gpio_error->message);
			return 0;
		}

		if (!linkr_debugger_format_gpio_name(desc->pin, name, sizeof(name))) {
			strcpy(name, "GP?");
		}

		if (input_requested) {
			linkr_debugger_ws_publish_state_change();

			if (linkr_debugger_http_json_begin(&env, "gpio", true) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"action\":\"input\",\"gpio\":{\"name\":") < 0 ||
			    linkr_debugger_http_json_string(&env, name) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"pin\":%u,\"note\":", (unsigned int)desc->pin) < 0 ||
			    linkr_debugger_http_json_string(&env, desc->note) < 0 ||
			    linkr_debugger_http_json_gpio_layout(&env, desc) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"direction\":\"input\",\"value\":null}}\n") < 0) {
				break;
			}
		} else if (output_requested) {
			bool value = req.value != 0;

			linkr_debugger_ws_publish_state_change();

			if (linkr_debugger_http_json_begin(&env, "gpio", true) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"action\":\"set\",\"gpio\":{\"name\":") < 0 ||
			    linkr_debugger_http_json_string(&env, name) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"pin\":%u,\"note\":", (unsigned int)desc->pin) < 0 ||
			    linkr_debugger_http_json_string(&env, desc->note) < 0 ||
			    linkr_debugger_http_json_gpio_layout(&env, desc) < 0 ||
			    linkr_debugger_http_append(&env,
					     ",\"direction\":\"output\",\"value\":%d}}\n",
					     value ? 1 : 0) < 0) {
				break;
			}
		} else {
			k_mutex_unlock(&linkr_debugger_http_lock);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "gpio", "invalid_request",
					     "direction must be input or output");
			return 0;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;
	}

	default:
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "gpio", "method_not_allowed", "method not allowed");
		return 0;
	}

	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
			     "gpio", "response_too_large", "failed to encode gpio response");
	return 0;
}

static int linkr_debugger_http_handle_bootloader(struct http_client_ctx *client,
				     enum http_transaction_status status,
				     const struct http_request_ctx *request_ctx,
				     struct http_response_ctx *response_ctx,
				     void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};

	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}
	if (client->method != HTTP_POST) {
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED, "bootloader",
				     "method_not_allowed", "method not allowed");
		return 0;
	}

	if (linkr_debugger_http_json_begin(&env, "bootloader", true) < 0 ||
	    linkr_debugger_http_append(&env, ",\"message\":\"entering %s BOOTSEL in 250 ms\"}\n",
				     linkr_debugger_mcu_name()) < 0) {
		linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
				     "bootloader", "response_too_large",
				     "failed to encode bootloader response");
		return 0;
	}

	linkr_debugger_ws_publish_state_change();
	(void)k_work_reschedule(&linkr_debugger_bootloader_work, K_MSEC(250));
	linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
	return 0;
}

static int linkr_debugger_http_handle_watchdog(struct http_client_ctx *client,
				     enum http_transaction_status status,
				     const struct http_request_ctx *request_ctx,
				     struct http_response_ctx *response_ctx,
				     void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	enum linkr_debugger_http_body_event body_event =
		linkr_debugger_http_body_event_from_status(status);

	ARG_UNUSED(user_data);

	if (!linkr_debugger_http_body_should_handle(client->method == HTTP_POST, body_event)) {
		return 0;
	}

	k_mutex_lock(&linkr_debugger_http_lock, K_FOREVER);
	switch (client->method) {
	case HTTP_GET:
		if (linkr_debugger_http_json_begin(&env, "watchdog", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"status\",\"watchdog\":") < 0 ||
		    linkr_debugger_http_json_watchdog_status(&env) < 0 ||
		    linkr_debugger_http_append(&env, "}\n") < 0) {
			break;
		}

		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	case HTTP_POST:
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "watchdog", "manual_feed_removed",
				     "watchdog is supervised by firmware and cannot be fed manually");
		return 0;

	default:
		k_mutex_unlock(&linkr_debugger_http_lock);
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED,
				     "watchdog", "method_not_allowed", "method not allowed");
		return 0;
	}

	k_mutex_unlock(&linkr_debugger_http_lock);
	linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
			     "watchdog", "response_too_large", "failed to encode watchdog response");
	return 0;
}

#if defined(CONFIG_LINKR_DEBUGGER_FAULT_INJECTION)
static int linkr_debugger_http_handle_watchdog_fault(
	struct http_client_ctx *client,
	enum http_transaction_status status,
	const struct http_request_ctx *request_ctx,
	struct http_response_ctx *response_ctx,
	void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	int ret;

	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	switch (client->method) {
	case HTTP_GET:
		break;

	case HTTP_POST:
		ret = linkr_debugger_watchdog_fault_injection_arm();
		if (ret == -EALREADY) {
			linkr_debugger_http_error(
				response_ctx, json_buf, env.cap,
				HTTP_409_CONFLICT, "watchdog",
				"already_armed",
				"watchdog fault injection is already armed");
			return 0;
		}
		if (ret == -EBUSY) {
			linkr_debugger_http_error(
				response_ctx, json_buf, env.cap,
				HTTP_409_CONFLICT, "watchdog",
				"confirm_in_progress",
				"watchdog fault injection cannot arm during OTA confirmation");
			return 0;
		}
		if (ret < 0) {
			linkr_debugger_http_error(
				response_ctx, json_buf, env.cap,
				HTTP_409_CONFLICT, "watchdog",
				"fault_injection_rejected",
				"watchdog fault injection requires an active OTA test marker");
			return 0;
		}
		break;

	case HTTP_DELETE:
		if (linkr_debugger_watchdog_fault_injection_disarm() < 0) {
			linkr_debugger_http_error(
				response_ctx, json_buf, env.cap,
				HTTP_404_NOT_FOUND, "watchdog",
				"fault_injection_unavailable",
				"watchdog fault injection is unavailable");
			return 0;
		}
		break;

	default:
		linkr_debugger_http_error(
			response_ctx, json_buf, env.cap,
			HTTP_405_METHOD_NOT_ALLOWED, "watchdog",
			"method_not_allowed", "method not allowed");
		return 0;
	}

	if (linkr_debugger_http_json_begin(&env, "watchdog", true) < 0 ||
	    linkr_debugger_http_append(
		    &env, ",\"action\":\"fault_injection\",\"available\":%s,"
		    "\"armed\":%s}\n",
		    linkr_debugger_watchdog_fault_injection_available() ?
			    "true" : "false",
		    linkr_debugger_watchdog_fault_injection_armed() ?
			    "true" : "false") < 0) {
		linkr_debugger_http_error(
			response_ctx, json_buf, env.cap,
			HTTP_500_INTERNAL_SERVER_ERROR, "watchdog",
			"response_too_large", "failed to encode watchdog fault response");
		return 0;
	}

	linkr_debugger_http_set_json_response(
		response_ctx, json_buf, env.cap, HTTP_200_OK);
	return 0;
}
#endif

static void linkr_debugger_bootloader_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	(void)linkr_debugger_bootloader_now();
}

static const uint8_t linkr_debugger_web_index_html_gz[] = {
#include "linkr_debugger_web_index.html.gz.inc"
};

static const uint8_t linkr_debugger_web_app_css_gz[] = {
#include "linkr_debugger_web_app.css.gz.inc"
};

static const uint8_t linkr_debugger_web_app_js_gz[] = {
#include "linkr_debugger_web_app.js.gz.inc"
};

static const uint8_t linkr_debugger_web_logic_decoder_js_gz[] = {
#include "linkr_debugger_web_logic_decoder.js.gz.inc"
};

static const uint8_t linkr_debugger_web_logic_decoder_wasm_gz[] = {
#include "linkr_debugger_web_logic_decoder_bg.wasm.gz.inc"
};

static const uint8_t linkr_debugger_web_linkr_mark_svg_gz[] = {
#include "linkr_debugger_web_linkr_mark.svg.gz.inc"
};

static const uint8_t linkr_debugger_web_linkr_logo_svg_gz[] = {
#include "linkr_debugger_web_linkr_logo.svg.gz.inc"
};

static const uint8_t linkr_debugger_web_robots_txt_gz[] = {
#include "linkr_debugger_web_robots.txt.gz.inc"
};

#define LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(name_, content_type_, data_)                         \
	static struct http_resource_detail_static name_ = {                                     \
		.common = {                                                                      \
			.type = HTTP_RESOURCE_TYPE_STATIC,                                        \
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),                       \
			.content_encoding = "gzip",                                             \
			.content_type = content_type_,                                           \
		},                                                                               \
		.static_data = data_,                                                              \
		.static_data_len = sizeof(data_),                                                  \
	}

LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_root_detail, "text/html",
				   linkr_debugger_web_index_html_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_index_detail, "text/html",
				   linkr_debugger_web_index_html_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_css_detail, "text/css",
				   linkr_debugger_web_app_css_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_js_detail, "text/javascript",
				   linkr_debugger_web_app_js_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_logic_decoder_js_detail, "text/javascript",
				   linkr_debugger_web_logic_decoder_js_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_logic_decoder_wasm_detail,
				   "application/wasm", linkr_debugger_web_logic_decoder_wasm_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_linkr_mark_detail,
				   "image/svg+xml", linkr_debugger_web_linkr_mark_svg_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_linkr_logo_detail,
				   "image/svg+xml", linkr_debugger_web_linkr_logo_svg_gz);
LINKR_DEBUGGER_WEB_RESOURCE_DETAIL(linkr_debugger_web_robots_detail,
				   "text/plain", linkr_debugger_web_robots_txt_gz);

HTTP_RESOURCE_DEFINE(linkr_debugger_web_root_resource, linkr_debugger_http_service, "/",
		     &linkr_debugger_web_root_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_index_resource, linkr_debugger_http_service,
		     "/index.html", &linkr_debugger_web_index_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_css_resource, linkr_debugger_http_service,
		     "/assets/app.css", &linkr_debugger_web_css_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_js_resource, linkr_debugger_http_service,
		     "/assets/app.js", &linkr_debugger_web_js_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_logic_decoder_js_resource, linkr_debugger_http_service,
		     "/assets/decoder/logic-decoder.js", &linkr_debugger_web_logic_decoder_js_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_logic_decoder_wasm_resource, linkr_debugger_http_service,
		     "/assets/decoder/logic-decoder_bg.wasm",
		     &linkr_debugger_web_logic_decoder_wasm_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_linkr_mark_resource, linkr_debugger_http_service,
		     "/linkr-mark.svg", &linkr_debugger_web_linkr_mark_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_linkr_logo_resource, linkr_debugger_http_service,
		     "/linkr-logo.svg", &linkr_debugger_web_linkr_logo_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_web_robots_resource, linkr_debugger_http_service,
		     "/robots.txt", &linkr_debugger_web_robots_detail);

#if defined(CONFIG_HTTP_SERVER_CAPTURE_HEADERS)
HTTP_SERVER_REGISTER_HEADER_CAPTURE(linkr_host_capture, "Host");
HTTP_SERVER_REGISTER_HEADER_CAPTURE(linkr_origin_capture, "Origin");
#endif

static bool board_headers_allowed(const struct http_request_ctx *request)
{
	char url[LINKR_DEBUGGER_NET_URL_STR_LEN + 3U];
	bool host = false;
	bool origin = false;

	if (request->headers_status != HTTP_HEADER_STATUS_OK ||
	    linkr_debugger_http_portal_url(url, sizeof(url)) < 0) {
		return false;
	}
	url[strlen(url) - 1U] = '\0'; /* portal URL ends in / */
	for (size_t i = 0; i < request->header_count; ++i) {
		const struct http_header *h = &request->headers[i];
		const char *expected;

		if (strcmp(h->name, "Host") == 0 && !host) {
			host = true;
			expected = url + strlen("http://");
		} else if (strcmp(h->name, "Origin") == 0 && !origin) {
			origin = true;
			expected = url;
		} else if (strcmp(h->name, "Host") == 0 || strcmp(h->name, "Origin") == 0) {
			return false;
		} else {
			continue;
		}
		size_t len = strlen(expected);

		if (strncmp(h->value, expected, len) != 0 ||
		    (h->value[len] != '\0' && strcmp(h->value + len, ":80") != 0)) {
			return false;
		}
	}
	return host;
}

/* Zephyr provides headers only on the first callback. Remember a denied
 * request until teardown so no fragment reaches a mutation handler. */
static bool deny_board_request(struct http_client_ctx *client, enum http_transaction_status status,
			       const struct http_request_ctx *request, struct http_response_ctx *response)
{
	static struct http_client_ctx *denied[CONFIG_HTTP_SERVER_MAX_CLIENTS];
	bool terminal = status == HTTP_SERVER_TRANSACTION_COMPLETE ||
			status == HTTP_SERVER_TRANSACTION_ABORTED;
	size_t slot = ARRAY_SIZE(denied);

	for (size_t i = 0; i < ARRAY_SIZE(denied); ++i) {
		if (denied[i] == client) {
			slot = i;
			if (terminal || request->headers != NULL) {
				denied[i] = NULL;
			}
			if (terminal) {
				return true;
			}
			if (request->headers == NULL) {
				goto reject;
			}
			break;
		}
		if (denied[i] == NULL) {
			slot = i;
		}
	}
	if (terminal || request->headers == NULL ||
	    strncmp((char *)client->url_buffer, "/api/", 5U) != 0 ||
	    board_headers_allowed(request)) {
		return false;
	}
	if (slot < ARRAY_SIZE(denied)) {
		denied[slot] = client;
	}
reject:
	if (status == HTTP_SERVER_REQUEST_DATA_FINAL) {
		response->status = HTTP_403_FORBIDDEN;
		response->final_chunk = true;
	}
	return true;
}

#define GUARDED_CALLBACK(handler) \
	static int guarded_##handler(struct http_client_ctx *client, enum http_transaction_status status, \
		const struct http_request_ctx *request, struct http_response_ctx *response, void *data) \
	{ \
		if (deny_board_request(client, status, request, response)) { \
			return 0; \
		} \
		return handler(client, status, request, response, data); \
	}

GUARDED_CALLBACK(linkr_debugger_http_route_request)
GUARDED_CALLBACK(linkr_debugger_http_handle_reboot)
GUARDED_CALLBACK(linkr_debugger_task_http_handle)
GUARDED_CALLBACK(linkr_debugger_config_http_handle)
GUARDED_CALLBACK(linkr_debugger_serial_http_handle)
#if defined(CONFIG_LINKR_DEBUGGER_OTA)
GUARDED_CALLBACK(linkr_debugger_ota_http_handle)
#endif

static int guarded_ws_setup(int socket, struct http_request_ctx *request, void *data)
{
	return board_headers_allowed(request) ? linkr_debugger_ws_setup(socket, request, data) : -EACCES;
}

#define LINKR_DEBUGGER_HTTP_DYNAMIC_RESOURCE(name_, path_, methods_)                      \
	static struct http_resource_detail_dynamic name_##_detail = {                       \
		.common = {                                                                    \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                      \
			.bitmask_of_supported_http_methods = methods_,                            \
			.content_type = "application/json",                                    \
		},                                                                             \
		.cb = guarded_linkr_debugger_http_route_request,                                    \
	};                                                                                  \
	HTTP_RESOURCE_DEFINE(name_, linkr_debugger_http_service, path_, &name_##_detail)

LINKR_DEBUGGER_HTTP_DYNAMIC_RESOURCE(linkr_debugger_status_resource, "/api/v1/status",
				    BIT(HTTP_GET));
LINKR_DEBUGGER_HTTP_DYNAMIC_RESOURCE(linkr_debugger_adc_read_resource, "/api/v1/adc/read",
				    BIT(HTTP_GET));
LINKR_DEBUGGER_HTTP_DYNAMIC_RESOURCE(linkr_debugger_pd_resource, "/api/v1/pd",
				    BIT(HTTP_GET) | BIT(HTTP_PUT));

static struct http_resource_detail_dynamic linkr_debugger_reboot_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_POST) |
			BIT(HTTP_PUT) | BIT(HTTP_DELETE),
		.content_type = "application/json",
	},
	.cb = guarded_linkr_debugger_http_handle_reboot,
};
HTTP_RESOURCE_DEFINE(linkr_debugger_reboot_resource, linkr_debugger_http_service,
		     "/api/v1/reboot", &linkr_debugger_reboot_resource_detail);

static struct http_resource_detail_dynamic fallback_resource_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_HEAD) | BIT(HTTP_PUT) |
			BIT(HTTP_POST) | BIT(HTTP_DELETE),
		.content_type = "application/json",
	},
	.cb = guarded_linkr_debugger_http_route_request,
};

/* Matching is exact (RESOURCE_WILDCARD is disabled): children still select the
 * service fallback. Register the SAME detail, not separate parent details, so
 * client_release_resources() finds its holder even for children/encoded GPIO
 * identifiers/queries. It clears holder before ABORTED, so these aliases notify
 * exactly once, before Zephyr can recycle the client context. No extra buffers
 * or per-resource mutable state are needed.
 */
HTTP_RESOURCE_DEFINE(linkr_debugger_power_resource, linkr_debugger_http_service, "/api/v1/power",
		     &fallback_resource_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_switch_resource, linkr_debugger_http_service, "/api/v1/switch",
		     &fallback_resource_detail);
HTTP_RESOURCE_DEFINE(linkr_debugger_gpio_resource, linkr_debugger_http_service, "/api/v1/gpio",
		     &fallback_resource_detail);

#define LINKR_DEBUGGER_TASK_HTTP_RESOURCE(name_, path_, methods_, content_type_, route_)        \
	static const enum linkr_debugger_task_http_route name_##_route = route_;                \
	static struct http_resource_detail_dynamic name_##_detail = {                           \
		.common = {                                                                     \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                     \
			.bitmask_of_supported_http_methods = methods_,                          \
			.content_type = content_type_,                                          \
		},                                                                              \
		.cb = guarded_linkr_debugger_task_http_handle,                                          \
		.user_data = (void *)&name_##_route,                                            \
	};                                                                                      \
	HTTP_RESOURCE_DEFINE(name_, linkr_debugger_http_service, path_, &name_##_detail)

LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_tasks_resource, LINKR_DEBUGGER_TASK_HTTP_PATH,
			  BIT(HTTP_GET), "application/json",
			  LINKR_DEBUGGER_TASK_HTTP_ROUTE_TASKS);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_catalog_resource,
			  LINKR_DEBUGGER_TASK_CATALOG_HTTP_PATH, BIT(HTTP_GET), "application/json",
			  LINKR_DEBUGGER_TASK_HTTP_ROUTE_CATALOG);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_ir_resource,
			  LINKR_DEBUGGER_TASK_IR_HTTP_PATH, BIT(HTTP_GET),
			  LINKR_DEBUGGER_TASK_IR_CONTENT_TYPE, LINKR_DEBUGGER_TASK_HTTP_ROUTE_IR);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_mutations_resource,
			  LINKR_DEBUGGER_TASK_MUTATIONS_HTTP_PATH, BIT(HTTP_POST), "application/json",
			  LINKR_DEBUGGER_TASK_HTTP_ROUTE_MUTATIONS);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_source_0_resource,
			  LINKR_DEBUGGER_TASK_SOURCE_0_HTTP_PATH, BIT(HTTP_GET),
			  LINKR_DEBUGGER_TASK_SOURCE_CONTENT_TYPE, LINKR_DEBUGGER_TASK_HTTP_ROUTE_SOURCE_0);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_source_1_resource,
			  LINKR_DEBUGGER_TASK_SOURCE_1_HTTP_PATH, BIT(HTTP_GET),
			  LINKR_DEBUGGER_TASK_SOURCE_CONTENT_TYPE, LINKR_DEBUGGER_TASK_HTTP_ROUTE_SOURCE_1);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_source_2_resource,
			  LINKR_DEBUGGER_TASK_SOURCE_2_HTTP_PATH, BIT(HTTP_GET),
			  LINKR_DEBUGGER_TASK_SOURCE_CONTENT_TYPE, LINKR_DEBUGGER_TASK_HTTP_ROUTE_SOURCE_2);
LINKR_DEBUGGER_TASK_HTTP_RESOURCE(linkr_debugger_task_source_3_resource,
			  LINKR_DEBUGGER_TASK_SOURCE_3_HTTP_PATH, BIT(HTTP_GET),
			  LINKR_DEBUGGER_TASK_SOURCE_CONTENT_TYPE, LINKR_DEBUGGER_TASK_HTTP_ROUTE_SOURCE_3);

static const struct {
	const char *path;
	struct http_resource_detail_dynamic *detail;
} linkr_debugger_task_http_resources[] = {
	{ LINKR_DEBUGGER_TASK_HTTP_PATH, &linkr_debugger_tasks_resource_detail },
	{ LINKR_DEBUGGER_TASK_CATALOG_HTTP_PATH, &linkr_debugger_task_catalog_resource_detail },
	{ LINKR_DEBUGGER_TASK_IR_HTTP_PATH, &linkr_debugger_task_ir_resource_detail },
	{ LINKR_DEBUGGER_TASK_MUTATIONS_HTTP_PATH, &linkr_debugger_task_mutations_resource_detail },
	{ LINKR_DEBUGGER_TASK_SOURCE_0_HTTP_PATH, &linkr_debugger_task_source_0_resource_detail },
	{ LINKR_DEBUGGER_TASK_SOURCE_1_HTTP_PATH, &linkr_debugger_task_source_1_resource_detail },
	{ LINKR_DEBUGGER_TASK_SOURCE_2_HTTP_PATH, &linkr_debugger_task_source_2_resource_detail },
	{ LINKR_DEBUGGER_TASK_SOURCE_3_HTTP_PATH, &linkr_debugger_task_source_3_resource_detail },
};

#if defined(CONFIG_LINKR_DEBUGGER_OTA)
#define LINKR_DEBUGGER_OTA_RESOURCE(name_, path_, methods_, route_)                              \
	static const enum linkr_debugger_ota_route name_##_route = route_;                         \
	static struct http_resource_detail_dynamic name_##_detail = {                              \
		.common = {                                                                          \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                            \
			.bitmask_of_supported_http_methods = methods_,                                 \
			.content_type = "application/json",                                          \
		},                                                                                   \
		.cb = guarded_linkr_debugger_ota_http_handle,                                                \
		.user_data = (void *)&name_##_route,                                                  \
	};                                                                                       \
	HTTP_RESOURCE_DEFINE(name_, linkr_debugger_http_service, path_, &name_##_detail)

LINKR_DEBUGGER_OTA_RESOURCE(linkr_debugger_ota_status_resource, "/api/v1/ota", BIT(HTTP_GET),
			   LINKR_DEBUGGER_OTA_ROUTE_STATUS);
LINKR_DEBUGGER_OTA_RESOURCE(linkr_debugger_ota_upload_resource, "/api/v1/ota/upload",
			   BIT(HTTP_POST), LINKR_DEBUGGER_OTA_ROUTE_UPLOAD);
LINKR_DEBUGGER_OTA_RESOURCE(linkr_debugger_ota_test_resource, "/api/v1/ota/test", BIT(HTTP_POST),
			   LINKR_DEBUGGER_OTA_ROUTE_TEST);
LINKR_DEBUGGER_OTA_RESOURCE(linkr_debugger_ota_confirm_resource, "/api/v1/ota/confirm",
			   BIT(HTTP_POST), LINKR_DEBUGGER_OTA_ROUTE_CONFIRM);
#endif

#define LINKR_DEBUGGER_CONFIG_HTTP_RESOURCE(name_, path_, methods_, route_)                       \
	static const enum linkr_debugger_config_http_route name_##_route = route_;                    \
	static struct http_resource_detail_dynamic name_##_detail = {                                 \
		.common = {                                                                             \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                               \
			.bitmask_of_supported_http_methods = methods_,                                    \
			.content_type = "application/json",                                             \
		},                                                                                      \
		.cb = guarded_linkr_debugger_config_http_handle,                                               \
		.user_data = (void *)&name_##_route,                                                  \
	};                                                                                          \
	HTTP_RESOURCE_DEFINE(name_, linkr_debugger_http_service, path_, &name_##_detail)

LINKR_DEBUGGER_CONFIG_HTTP_RESOURCE(linkr_debugger_config_resource, "/api/v1/config",
					    BIT(HTTP_GET) | BIT(HTTP_PUT) | BIT(HTTP_DELETE),
					    LINKR_DEBUGGER_CONFIG_HTTP_ROUTE_CONFIG);

#define LINKR_DEBUGGER_SERIAL_HTTP_RESOURCE(name_, path_, methods_, route_)                    \
	static const enum linkr_debugger_serial_http_route name_##_route = route_;              \
	static struct http_resource_detail_dynamic name_##_detail = {                           \
		.common = {                                                                      \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                      \
			.bitmask_of_supported_http_methods = methods_,                           \
			.content_type = "application/json",                                    \
		},                                                                               \
		.cb = guarded_linkr_debugger_serial_http_handle,                                      \
		.user_data = (void *)&name_##_route,                                          \
	};                                                                                   \
	HTTP_RESOURCE_DEFINE(name_, linkr_debugger_http_service, path_, &name_##_detail)

LINKR_DEBUGGER_SERIAL_HTTP_RESOURCE(
	linkr_debugger_serial_j4_resource, LINKR_DEBUGGER_SERIAL_HTTP_STATUS_PATH,
	BIT(HTTP_GET), LINKR_DEBUGGER_SERIAL_HTTP_ROUTE_STATUS);
LINKR_DEBUGGER_SERIAL_HTTP_RESOURCE(
	linkr_debugger_serial_j4_config_resource,
	LINKR_DEBUGGER_SERIAL_HTTP_CONFIG_PATH, BIT(HTTP_PUT),
	LINKR_DEBUGGER_SERIAL_HTTP_ROUTE_CONFIG);

static uint8_t linkr_debugger_ws_resource_buffers[LINKR_DEBUGGER_WS_MAX_CLIENTS][LINKR_DEBUGGER_WS_RECV_BUFFER_SIZE];
static uint8_t linkr_debugger_ws_resource_slots[LINKR_DEBUGGER_WS_MAX_CLIENTS] = { 0, 1, 2, 3 };

#define LINKR_DEBUGGER_WS_RESOURCE_DETAIL(slot_)                                                     \
	static struct http_resource_detail_websocket linkr_debugger_ws_resource_detail_##slot_ = {    \
		.common = {                                                                        \
			.type = HTTP_RESOURCE_TYPE_WEBSOCKET,                                        \
			.bitmask_of_supported_http_methods = BIT(HTTP_GET),                          \
		},                                                                                \
		.cb = guarded_ws_setup,                                                       \
		.data_buffer = linkr_debugger_ws_resource_buffers[slot_],                            \
		.data_buffer_len = sizeof(linkr_debugger_ws_resource_buffers[slot_]),                \
		.user_data = &linkr_debugger_ws_resource_slots[slot_],                               \
	};                                                                                   \
	HTTP_RESOURCE_DEFINE(linkr_debugger_ws_resource_##slot_, linkr_debugger_http_service,       \
			     "/api/v1/ws/" #slot_, &linkr_debugger_ws_resource_detail_##slot_)

LINKR_DEBUGGER_WS_RESOURCE_DETAIL(0);
LINKR_DEBUGGER_WS_RESOURCE_DETAIL(1);
LINKR_DEBUGGER_WS_RESOURCE_DETAIL(2);
LINKR_DEBUGGER_WS_RESOURCE_DETAIL(3);

static int linkr_debugger_http_encode_net(struct linkr_debugger_http_env *env,
					  const char *action,
					  const struct linkr_debugger_net_identity *identity,
					  bool reconnect_required)
{
	char mac[LINKR_DEBUGGER_NET_MAC_STR_LEN];
	char network[LINKR_DEBUGGER_NET_IPV4_STR_LEN];
	char ip[LINKR_DEBUGGER_NET_IPV4_STR_LEN];
	char dhcp_base[LINKR_DEBUGGER_NET_IPV4_STR_LEN];
	char url[LINKR_DEBUGGER_NET_URL_STR_LEN];
	int ret;

	ret = linkr_debugger_net_format_mac(identity->mac, mac, sizeof(mac));
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_net_format_ipv4(identity->network, 0U, network,
					     sizeof(network));
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_net_format_ipv4(identity->network,
					     LINKR_DEBUGGER_NET_DEVICE_HOST,
					     ip, sizeof(ip));
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_net_format_ipv4(identity->network,
					     LINKR_DEBUGGER_NET_DHCP_BASE_HOST,
					     dhcp_base, sizeof(dhcp_base));
	if (ret < 0) {
		return ret;
	}

	ret = linkr_debugger_net_format_url(identity->network, url, sizeof(url));
	if (ret < 0) {
		return ret;
	}

	if (linkr_debugger_http_json_begin(env, "net", true) < 0 ||
	    linkr_debugger_http_append(env, ",\"action\":") < 0 ||
	    linkr_debugger_http_json_string(env, action) < 0 ||
	    linkr_debugger_http_append(env, ",\"mac\":") < 0 ||
	    linkr_debugger_http_json_string(env, mac) < 0 ||
	    linkr_debugger_http_append(env, ",\"origin\":") < 0 ||
	    linkr_debugger_http_json_string(
		    env, identity->origin == LINKR_DEBUGGER_NET_ORIGIN_MANUAL
				 ? "manual"
				 : "derived") < 0 ||
	    linkr_debugger_http_append(env, ",\"network\":") < 0 ||
	    linkr_debugger_http_json_string(env, network) < 0 ||
	    linkr_debugger_http_append(env, ",\"prefix\":%u,\"ip\":",
				      (unsigned int)LINKR_DEBUGGER_NET_PREFIX) < 0 ||
	    linkr_debugger_http_json_string(env, ip) < 0 ||
	    linkr_debugger_http_append(env, ",\"dhcp_base\":") < 0 ||
	    linkr_debugger_http_json_string(env, dhcp_base) < 0 ||
	    linkr_debugger_http_append(env, ",\"url\":") < 0 ||
	    linkr_debugger_http_json_string(env, url) < 0 ||
	    linkr_debugger_http_append(env, ",\"reconnect_required\":%s",
				     reconnect_required ? "true" : "false") < 0) {
		return -ENOMEM;
	}

	if (reconnect_required &&
	    (linkr_debugger_http_append(env, ",\"message\":") < 0 ||
	     linkr_debugger_http_json_string(
		     env, "Reconnect the USB NCM interface or renew its DHCP lease") < 0)) {
		return -ENOMEM;
	}

	return linkr_debugger_http_append(env, "}\n") < 0 ? -ENOMEM : 0;
}

static int linkr_debugger_http_encode_pd(struct linkr_debugger_http_env *env,
					 const char *action,
					 const struct linkr_debugger_pd_status *status)
{
	if (linkr_debugger_http_json_begin(env, "pd", true) < 0 ||
	    linkr_debugger_http_append(env, ",\"action\":") < 0 ||
	    linkr_debugger_http_json_string(env, action) < 0 ||
	    linkr_debugger_http_append(env, ",") < 0 ||
	    linkr_debugger_http_json_pd_fields(env, status) < 0 ||
	    linkr_debugger_http_append(env, "}\n") < 0) {
		return -ENOMEM;
	}

	return 0;
}

static int linkr_debugger_http_handle_pd(struct http_client_ctx *client,
				  enum http_transaction_status status,
				  const struct http_request_ctx *request_ctx,
				  struct http_response_ctx *response_ctx,
				  void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	struct linkr_debugger_http_pd_set_request req = { 0 };
	struct linkr_debugger_pd_status pd_status;
	struct linkr_debugger_http_body_view body = { 0 };
	enum linkr_debugger_http_body_event body_event =
		linkr_debugger_http_body_event_from_status(status);
	enum linkr_debugger_http_body_result body_result;
	int64_t parsed_fields;
	int ret;

	ARG_UNUSED(user_data);

	if (!linkr_debugger_http_body_should_handle(client->method == HTTP_PUT,
						    body_event)) {
		return 0;
	}
	if (client->method == HTTP_PUT) {
		body_result = linkr_debugger_http_body_accumulate(
			(uintptr_t)client, (uint16_t)client->method,
			LINKR_DEBUGGER_HTTP_ROUTE_PD, body_event,
			request_ctx != NULL ? request_ctx->data : NULL,
			request_ctx != NULL ? request_ctx->data_len : 0U, &body);
		if (body_result == LINKR_DEBUGGER_HTTP_BODY_WAITING ||
		    body_result == LINKR_DEBUGGER_HTTP_BODY_CLEARED) {
			return 0;
		}
		if (body_result == LINKR_DEBUGGER_HTTP_BODY_TOO_LARGE) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_413_PAYLOAD_TOO_LARGE, "pd",
					     "body_too_large", "JSON request body is too large");
			return 0;
		}
		if (body_result != LINKR_DEBUGGER_HTTP_BODY_READY) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "pd", "invalid_body",
					     "failed to assemble JSON request body");
			return 0;
		}
	}

	switch (client->method) {
	case HTTP_GET:
		ret = linkr_debugger_pd_get_status(&pd_status);
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_503_SERVICE_UNAVAILABLE, "pd",
					     "unavailable", "PD controller is unavailable");
			return 0;
		}
		if (linkr_debugger_http_encode_pd(&env, "get", &pd_status) < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "pd",
					     "response_too_large",
					     "failed to encode PD response");
			return 0;
		}
		linkr_debugger_http_set_json_response(response_ctx, json_buf,
						 env.cap, HTTP_200_OK);
		return 0;

	case HTTP_PUT:
		if (body.len == 0U) {
			linkr_debugger_http_body_clear((uintptr_t)client, HTTP_PUT,
						 LINKR_DEBUGGER_HTTP_ROUTE_PD);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "pd", "missing_body",
					     "missing JSON request body");
			return 0;
		}
		parsed_fields = linkr_debugger_http_parse_object(
			(const char *)body.data, body.len, pd_set_request_descr,
			ARRAY_SIZE(pd_set_request_descr), &req);
		linkr_debugger_http_body_clear((uintptr_t)client, HTTP_PUT,
					 LINKR_DEBUGGER_HTTP_ROUTE_PD);
		/* json_obj_parse returns a bitmap, not a decoded-field count. */
		if (parsed_fields != (BIT64(0) | BIT64(1))) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "pd", "invalid_body",
					     "body must be {\"mode\":0|1,\"voltage_mv\":N}");
			return 0;
		}
		if (req.mode != (int)LINKR_DEBUGGER_PD_MODE_FIXED &&
		    req.mode != (int)LINKR_DEBUGGER_PD_MODE_PPS) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "pd", "invalid_mode",
					     "mode must be 0 (fixed) or 1 (PPS)");
			return 0;
		}
		/* Validate the signed JSON value before narrowing it for the service. */
		if (req.voltage_mv <= 0 || req.voltage_mv > (int)LINKR_DEBUGGER_PD_VOLTAGE_20V) {
			ret = -EINVAL;
		} else if (req.mode == (int)LINKR_DEBUGGER_PD_MODE_PPS) {
			ret = linkr_debugger_pd_set_pps((uint16_t)req.voltage_mv);
		} else {
			ret = linkr_debugger_pd_set_fixed((uint16_t)req.voltage_mv);
		}
		if (ret == -EINVAL || ret == -ERANGE || ret == -ENOTSUP) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "pd", "invalid_voltage",
					     "voltage must be within the 20 V board limit and "
					     "advertised by the connected source");
			return 0;
		}
		if (ret == -ENODEV) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_503_SERVICE_UNAVAILABLE, "pd",
					     "unavailable", "PD controller is unavailable");
			return 0;
		}
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "pd",
					     "set_failed", "failed to apply PD voltage");
			return 0;
		}
		(void)linkr_debugger_pd_get_status(&pd_status);
		if (linkr_debugger_http_encode_pd(&env, "set", &pd_status) < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "pd",
					     "response_too_large",
					     "failed to encode PD response");
			return 0;
		}
		linkr_debugger_http_set_json_response(response_ctx, json_buf,
						 env.cap, HTTP_200_OK);
		return 0;

	default:
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED, "pd",
				     "method_not_allowed", "method not allowed");
		return 0;
	}
}

static int linkr_debugger_http_handle_net(struct http_client_ctx *client,
					  enum http_transaction_status status,
					  const struct http_request_ctx *request_ctx,
					  struct http_response_ctx *response_ctx,
					  void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	struct linkr_debugger_http_net_set_request req = { 0 };
	struct linkr_debugger_net_identity identity = { 0 };
	struct linkr_debugger_net_identity current_identity = { 0 };
	struct linkr_debugger_http_body_view body = { 0 };
	enum linkr_debugger_http_body_event body_event =
		linkr_debugger_http_body_event_from_status(status);
	enum linkr_debugger_http_body_result body_result;
	bool mac_changed = false;
	bool network_changed = false;
	bool reconnect_required = false;
	int64_t parsed_fields;
	int ret;

	ARG_UNUSED(user_data);

	if (!linkr_debugger_http_body_should_handle(client->method == HTTP_PUT,
						    body_event)) {
		return 0;
	}

	if (client->method == HTTP_PUT) {
		body_result = linkr_debugger_http_body_accumulate(
			(uintptr_t)client, (uint16_t)client->method,
			LINKR_DEBUGGER_HTTP_ROUTE_NET, body_event,
			request_ctx != NULL ? request_ctx->data : NULL,
			request_ctx != NULL ? request_ctx->data_len : 0U, &body);
		if (body_result == LINKR_DEBUGGER_HTTP_BODY_WAITING ||
		    body_result == LINKR_DEBUGGER_HTTP_BODY_CLEARED) {
			return 0;
		}
		if (body_result == LINKR_DEBUGGER_HTTP_BODY_TOO_LARGE) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_413_PAYLOAD_TOO_LARGE, "net",
					     "body_too_large", "JSON request body is too large");
			return 0;
		}
		if (body_result != LINKR_DEBUGGER_HTTP_BODY_READY) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "net", "invalid_body",
					     "failed to assemble JSON request body");
			return 0;
		}
	}

	switch (client->method) {
	case HTTP_GET:
		ret = linkr_debugger_network_identity(&identity);
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "net",
					     "identity_unavailable",
					     "identity unavailable");
			return 0;
		}

		if (linkr_debugger_http_encode_net(&env, "get", &identity, false) < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "net",
					     "response_too_large",
					     "failed to encode network response");
			return 0;
		}

		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap,
						 HTTP_200_OK);
		return 0;

	case HTTP_PUT:
		if (body.len == 0U) {
			linkr_debugger_http_body_clear((uintptr_t)client,
						HTTP_PUT, LINKR_DEBUGGER_HTTP_ROUTE_NET);
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "net", "missing_body",
					     "missing JSON request body");
			return 0;
		}

		parsed_fields = linkr_debugger_http_parse_object(
			(const char *)body.data, body.len, net_set_request_descr,
			ARRAY_SIZE(net_set_request_descr), &req);
		linkr_debugger_http_body_clear((uintptr_t)client,
					HTTP_PUT, LINKR_DEBUGGER_HTTP_ROUTE_NET);
		if (parsed_fields < 0 ||
		    (parsed_fields & (BIT64(0) | BIT64(1))) == 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "net", "invalid_body",
					     "body requires mac and/or network");
			return 0;
		}

		ret = linkr_debugger_network_identity(&identity);
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "net",
					     "identity_unavailable",
					     "identity unavailable");
			return 0;
		}
		current_identity = identity;

		if ((parsed_fields & BIT64(0)) != 0) {
			ret = linkr_debugger_net_parse_mac(req.mac, identity.mac);
			if (ret < 0) {
				linkr_debugger_http_error(
					response_ctx, json_buf, env.cap,
					HTTP_400_BAD_REQUEST, "net", "invalid_mac",
					"invalid locally administered unicast mac");
				return 0;
			}
			mac_changed = memcmp(identity.mac, current_identity.mac,
					     LINKR_DEBUGGER_NET_MAC_LEN) != 0;
		}

		if ((parsed_fields & BIT64(1)) != 0) {
			ret = linkr_debugger_net_parse_network(req.network,
							       &identity.network);
			if (ret < 0) {
				linkr_debugger_http_error(
					response_ctx, json_buf, env.cap,
					HTTP_400_BAD_REQUEST, "net", "invalid_network",
					"invalid private /30 network base");
				return 0;
			}
			network_changed = identity.network != current_identity.network;
		}

		if (mac_changed || network_changed) {
			identity.origin = LINKR_DEBUGGER_NET_ORIGIN_MANUAL;
		}

		ret = linkr_debugger_network_set_identity_with_result(
			&identity, &reconnect_required);
		if (ret == -EINVAL) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_400_BAD_REQUEST, "net", "invalid_identity",
					     "invalid identity");
			return 0;
		}
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "net",
					     "set_failed", "failed to apply identity");
			return 0;
		}

		if (linkr_debugger_http_encode_net(&env, "set", &identity,
						  reconnect_required) < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap,
					     HTTP_500_INTERNAL_SERVER_ERROR, "net",
					     "response_too_large",
					     "failed to encode network response");
			return 0;
		}

		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap,
						 HTTP_200_OK);
		return 0;

	default:
		linkr_debugger_http_error(response_ctx, json_buf, env.cap,
				     HTTP_405_METHOD_NOT_ALLOWED, "net",
				     "method_not_allowed", "method not allowed");
		return 0;
	}
}

static int linkr_debugger_http_handle_live_sessions(struct http_client_ctx *client,
					 enum http_transaction_status status,
					 const struct http_request_ctx *request_ctx,
					 struct http_response_ctx *response_ctx,
					 void *user_data)
{
	uint8_t *const json_buf = linkr_debugger_http_json_workspace;
	struct linkr_debugger_http_env env = {
		.buf = (char *)json_buf,
		.cap = LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
	};
	struct linkr_debugger_ws_session_info info = { 0 };
	char ws_url[96];
	char *path;
	uint32_t session_id = 0U;
	int ret;

	ARG_UNUSED(request_ctx);
	ARG_UNUSED(user_data);

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	path = strchr((char *)client->url_buffer + strlen("/api/v1/live-sessions"), '/');
	if (client->method == HTTP_GET || client->method == HTTP_DELETE) {
		for (const char *p = path ? path + 1 : ""; *p; ++p) {
			unsigned int digit = (unsigned int)(*p - '0');

			if (digit > 9U || session_id > (UINT32_MAX - digit) / 10U) {
				session_id = 0U;
				break;
			}
			session_id = session_id * 10U + digit;
		}
		if (session_id == 0U) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_400_BAD_REQUEST,
					     "live-sessions", "invalid_session_id", "invalid session id");
			return 0;
		}
	}

	switch (client->method) {
	case HTTP_POST:
		if (path != NULL) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "live-sessions", "not_found", "unknown live session path");
			return 0;
		}
		ret = linkr_debugger_ws_session_create(&info);
		if (ret == -EBUSY) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_503_SERVICE_UNAVAILABLE,
					     "live-sessions", "no_slots_available",
					     "no websocket session slots available");
			return 0;
		}
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "live-sessions", "create_failed",
					     "failed to create live websocket session");
			return 0;
		}
		if (linkr_debugger_http_json_begin(&env, "live-sessions", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"create\",\"session_id\":%u,\"ws_url\":",
				     (unsigned int)info.session_id) < 0 ||
		    snprintk(ws_url, sizeof(ws_url), "ws://%s:%u%s",
			     linkr_debugger_http_listener_host(), (unsigned int)linkr_debugger_http_listener_port(),
			     info.ws_path) < 0 ||
		    linkr_debugger_http_json_string(&env, ws_url) < 0 ||
		    linkr_debugger_http_append(&env, ",\"connected\":false}\n") < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "live-sessions", "response_too_large",
					     "failed to encode live session response");
			return 0;
		}
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_201_CREATED);
		return 0;

	case HTTP_GET:
		ret = linkr_debugger_ws_session_lookup(session_id, &info);
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "live-sessions", "unknown_session_id",
					     "unknown live session id");
			return 0;
		}
		if (linkr_debugger_http_json_begin(&env, "live-sessions", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"get\",\"session_id\":%u,\"slot\":%u,\"connected\":%s,\"ws_url\":",
				     (unsigned int)info.session_id, (unsigned int)info.slot,
				     info.connected ? "true" : "false") < 0 ||
		    snprintk(ws_url, sizeof(ws_url), "ws://%s:%u%s",
			     linkr_debugger_http_listener_host(), (unsigned int)linkr_debugger_http_listener_port(),
			     info.ws_path) < 0 ||
		    linkr_debugger_http_json_string(&env, ws_url) < 0 ||
		    linkr_debugger_http_append(&env, "}\n") < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "live-sessions", "response_too_large",
					     "failed to encode live session response");
			return 0;
		}
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	case HTTP_DELETE:
		ret = linkr_debugger_ws_session_delete(session_id);
		if (ret == -ENOENT) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_404_NOT_FOUND,
					     "live-sessions", "unknown_session_id",
					     "unknown live session id");
			return 0;
		}
		if (ret == -EBUSY) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_409_CONFLICT,
					     "live-sessions", "session_connected",
					     "session is already connected");
			return 0;
		}
		if (ret < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "live-sessions", "delete_failed",
					     "failed to delete live session");
			return 0;
		}
		if (linkr_debugger_http_json_begin(&env, "live-sessions", true) < 0 ||
		    linkr_debugger_http_append(&env, ",\"action\":\"delete\",\"session_id\":%u}\n",
				     (unsigned int)session_id) < 0) {
			linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_500_INTERNAL_SERVER_ERROR,
					     "live-sessions", "response_too_large",
					     "failed to encode live session delete response");
			return 0;
		}
		linkr_debugger_http_set_json_response(response_ctx, json_buf, env.cap, HTTP_200_OK);
		return 0;

	default:
		linkr_debugger_http_error(response_ctx, json_buf, env.cap, HTTP_405_METHOD_NOT_ALLOWED,
				     "live-sessions", "method_not_allowed", "method not allowed");
		return 0;
	}
}

static enum linkr_debugger_captive_method linkr_debugger_http_captive_method(
	enum http_method method)
{
	switch (method) {
	case HTTP_GET:
		return LINKR_DEBUGGER_CAPTIVE_METHOD_GET;
	case HTTP_HEAD:
		return LINKR_DEBUGGER_CAPTIVE_METHOD_HEAD;
	default:
		return LINKR_DEBUGGER_CAPTIVE_METHOD_OTHER;
	}
}

static bool linkr_debugger_http_path_matches(const char *path, const char *prefix,
					     bool allow_children)
{
	size_t prefix_len = strlen(prefix);

	return strncmp(path, prefix, prefix_len) == 0 &&
	       (path[prefix_len] == '\0' || path[prefix_len] == '?' ||
		(allow_children && path[prefix_len] == '/'));
}

/* Consume complete control bodies synchronously; clear storage even on early
 * handler errors, without clearing the transaction's drain state. */
static int linkr_debugger_http_handle_control_body(struct http_client_ctx *client,
	enum http_transaction_status status, const struct http_request_ctx *request_ctx,
	struct http_response_ctx *response_ctx, void *user_data,
	enum linkr_debugger_http_route_id route, const char *command,
	int (*handler)(struct http_client_ctx *, enum http_transaction_status,
		       const struct http_request_ctx *, struct http_response_ctx *, void *))
{
	struct linkr_debugger_http_body_view body = { 0 };
	struct http_request_ctx complete = { 0 };
	int ret;

	if (client->method != HTTP_PUT) {
		return handler(client, status, request_ctx, response_ctx, user_data);
	}
	ret = linkr_debugger_http_body_accumulate((uintptr_t)client, HTTP_PUT, route,
		linkr_debugger_http_body_event_from_status(status),
		request_ctx != NULL ? request_ctx->data : NULL,
		request_ctx != NULL ? request_ctx->data_len : 0U, &body);
	if (ret == LINKR_DEBUGGER_HTTP_BODY_WAITING || ret == LINKR_DEBUGGER_HTTP_BODY_CLEARED) {
		return 0;
	}
	if (ret != LINKR_DEBUGGER_HTTP_BODY_READY) {
		bool large = ret == LINKR_DEBUGGER_HTTP_BODY_TOO_LARGE;

		linkr_debugger_http_error(response_ctx, linkr_debugger_http_json_workspace,
			LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
			large ? HTTP_413_PAYLOAD_TOO_LARGE : HTTP_400_BAD_REQUEST, command,
			large ? "body_too_large" : "invalid_body",
			large ? "JSON request body is too large" : "failed to assemble JSON request body");
		return 0;
	}
	if (request_ctx != NULL) {
		complete = *request_ctx;
	}
	complete.data = (void *)body.data;
	complete.data_len = body.len;
	ret = handler(client, HTTP_SERVER_REQUEST_DATA_FINAL, &complete, response_ctx, user_data);
	linkr_debugger_http_body_clear((uintptr_t)client, HTTP_PUT, route);
	return ret;
}

static int linkr_debugger_http_route_request(struct http_client_ctx *client,
					 enum http_transaction_status status,
					 const struct http_request_ctx *request_ctx,
					 struct http_response_ctx *response_ctx,
					 void *user_data)
{
	char *path = (char *)client->url_buffer;
	enum linkr_debugger_captive_method captive_method;
	enum linkr_debugger_captive_action captive_action;
	static const enum linkr_debugger_serial_http_route serial_status_route =
		LINKR_DEBUGGER_SERIAL_HTTP_ROUTE_STATUS;
	static const enum linkr_debugger_serial_http_route serial_config_route =
		LINKR_DEBUGGER_SERIAL_HTTP_ROUTE_CONFIG;

	/* Only ADC consumes query parameters. Keep resource identifiers separate. */
	if (strncmp(path, "/api/v1/", 8U) == 0 &&
	    !linkr_debugger_http_path_matches(path, "/api/v1/adc/read", false)) {
		char *query = strchr(path, '?');

		if (query != NULL) {
			*query = '\0';
		}
	}

	/* Teardown owns the client key, independent of the current method/path.
	 * Keep rejected/consumed tombstones until this terminal callback, never a
	 * timeout or an error MORE: trailing FINAL still belongs to the old body.
	 */
	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		(void)linkr_debugger_http_body_accumulate(
			(uintptr_t)client, 0U, 0U,
			linkr_debugger_http_body_event_from_status(status), NULL, 0U, NULL);
	}

	/* Body owners must receive MORE/FINAL and terminal lifecycle callbacks. */
	if (linkr_debugger_http_path_matches(path, "/api/v1/power", true)) {
		return linkr_debugger_http_handle_control_body(client, status, request_ctx,
			response_ctx, user_data, LINKR_DEBUGGER_HTTP_ROUTE_POWER, "power",
			linkr_debugger_http_handle_power);
	}
	if (linkr_debugger_http_path_matches(path, "/api/v1/switch", true)) {
		return linkr_debugger_http_handle_control_body(client, status, request_ctx,
			response_ctx, user_data, LINKR_DEBUGGER_HTTP_ROUTE_SWITCH, "switch",
			linkr_debugger_http_handle_switch);
	}
	if (linkr_debugger_http_path_matches(path, "/api/v1/gpio", true)) {
		return linkr_debugger_http_handle_control_body(client, status, request_ctx,
			response_ctx, user_data, LINKR_DEBUGGER_HTTP_ROUTE_GPIO, "gpio",
			linkr_debugger_http_handle_gpio);
	}
	if (linkr_debugger_http_path_matches(path, "/api/v1/net", false)) {
		return linkr_debugger_http_handle_net(client, status, request_ctx,
					      response_ctx, user_data);
	}
	if (linkr_debugger_http_path_matches(path, "/api/v1/pd", false)) {
		return linkr_debugger_http_handle_pd(client, status, request_ctx,
					     response_ctx, user_data);
	}
	if (linkr_debugger_http_path_matches(
		    path, LINKR_DEBUGGER_SERIAL_HTTP_STATUS_PATH, false)) {
		return linkr_debugger_serial_http_handle(
			client, status, request_ctx, response_ctx,
			(void *)&serial_status_route);
	}
	if (linkr_debugger_http_path_matches(
		    path, LINKR_DEBUGGER_SERIAL_HTTP_CONFIG_PATH, false)) {
		return linkr_debugger_serial_http_handle(
			client, status, request_ctx, response_ctx,
			(void *)&serial_config_route);
	}
	/* Task resources own their arenas through COMPLETE/ABORTED, including raw
	 * GET responses. Do not put this dispatch behind the final-only gate or
	 * accumulate task bodies in the generic JSON workspace.
	 */
	for (size_t i = 0U; i < ARRAY_SIZE(linkr_debugger_task_http_resources); i++) {
		if (linkr_debugger_http_path_matches(path,
				linkr_debugger_task_http_resources[i].path, false)) {
			struct http_resource_detail_dynamic *detail =
				linkr_debugger_task_http_resources[i].detail;

			return linkr_debugger_task_http_handle(client, status, request_ctx, response_ctx,
					  detail->user_data);
		}
	}

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	captive_method = linkr_debugger_http_captive_method(client->method);
	captive_action = linkr_debugger_captive_select_action(captive_method, path);
	if (captive_action == LINKR_DEBUGGER_CAPTIVE_ACTION_CAPPORT_JSON) {
		linkr_debugger_http_set_capport_response(response_ctx, captive_method);
		return 0;
	}

	if (linkr_debugger_http_path_matches(path, "/api/v1/status", false)) {
		return linkr_debugger_http_handle_status(client, status, request_ctx, response_ctx, user_data);
	}

	if (linkr_debugger_http_path_matches(path, "/api/v1/adc/read", false)) {
		return linkr_debugger_http_handle_adc(client, status, request_ctx, response_ctx, user_data);
	}

	if (linkr_debugger_http_path_matches(path, "/api/v1/bootloader", false)) {
		return linkr_debugger_http_handle_bootloader(client, status, request_ctx, response_ctx, user_data);
	}

	if (linkr_debugger_http_path_matches(path, "/api/v1/reboot", false)) {
		return linkr_debugger_http_handle_reboot(client, status, request_ctx, response_ctx, user_data);
	}

	if (linkr_debugger_http_path_matches(path, "/api/v1/watchdog", false)) {
		return linkr_debugger_http_handle_watchdog(client, status, request_ctx, response_ctx, user_data);
	}

#if defined(CONFIG_LINKR_DEBUGGER_FAULT_INJECTION)
	if (linkr_debugger_http_path_matches(path, "/api/v1/watchdog/fault", false)) {
		return linkr_debugger_http_handle_watchdog_fault(
			client, status, request_ctx, response_ctx, user_data);
	}
#endif

	if (linkr_debugger_http_path_matches(path, "/api/v1/live-sessions", true)) {
		return linkr_debugger_http_handle_live_sessions(client, status, request_ctx, response_ctx, user_data);
	}

	if (captive_action == LINKR_DEBUGGER_CAPTIVE_ACTION_REDIRECT) {
		linkr_debugger_http_set_redirect_response(response_ctx);
		return 0;
	}

	if (captive_action == LINKR_DEBUGGER_CAPTIVE_ACTION_METHOD_NOT_ALLOWED) {
		linkr_debugger_http_set_method_not_allowed_response(response_ctx);
		return 0;
	}

	linkr_debugger_http_error(response_ctx, linkr_debugger_http_json_workspace, LINKR_DEBUGGER_HTTP_JSON_BUFSZ,
			     HTTP_404_NOT_FOUND, "http", "not_found", "unknown API path");
	return 0;
}

HTTP_SERVICE_DEFINE(linkr_debugger_http_service, LINKR_DEBUGGER_HTTP_HOST, &linkr_debugger_http_port,
		    CONFIG_HTTP_SERVER_MAX_CLIENTS, CONFIG_HTTP_SERVER_MAX_CLIENTS, NULL,
		    &fallback_resource_detail.common, NULL);

int linkr_debugger_http_listener_fd(void)
{
	return linkr_debugger_http_service.fd != NULL ? *linkr_debugger_http_service.fd : -1;
}

uint16_t linkr_debugger_http_listener_port(void)
{
	return linkr_debugger_http_port;
}

const char *linkr_debugger_http_listener_host(void)
{
	static char host[LINKR_DEBUGGER_NET_IPV4_STR_LEN];
	struct linkr_debugger_net_identity identity;

	if (linkr_debugger_network_identity(&identity) < 0 ||
	    linkr_debugger_net_format_ipv4(identity.network,
					   LINKR_DEBUGGER_NET_DEVICE_HOST,
					   host, sizeof(host)) < 0) {
		return "";
	}

	return host;
}

void linkr_debugger_http_init(void)
{
	k_mutex_init(&linkr_debugger_http_lock);
	k_work_init_delayable(&linkr_debugger_bootloader_work, linkr_debugger_bootloader_work_handler);
	if (IS_ENABLED(CONFIG_LINKR_DEBUGGER_OTA)) {
		linkr_debugger_ota_init();
	}
}

void linkr_debugger_http_publish_state_change(void)
{
	linkr_debugger_ws_publish_state_change();
}
#endif /* !LINKR_DEBUGGER_HTTP_TASK_ROUTE_HOST_TEST */
