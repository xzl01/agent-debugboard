#!/bin/sh
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Copyright (c) Radxa Computer (Shenzhen) Co., Ltd.
# Copyright (c) xzl <xiangzelong@radxa.com>
# Copyright (c) Jiali Chen <chenjiali@radxa.com>

set -eu

CC="${CC:-cc}"
GC_SECTIONS=-Wl,--gc-sections
if [ "$(uname -s)" = Darwin ]; then
	GC_SECTIONS=-Wl,-dead_strip
fi

SCRIPT_DIR="$(dirname -- "$0")"
ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
OUT="${ROOT}/build/radxa_linkr_debugger_unit"

mkdir -p "${OUT}"

HOST_STUB_DIR="$(mktemp -d "${TMPDIR:-/tmp}/radxa-linkr-debugger-unit.XXXXXX")"
trap 'rm -rf "${HOST_STUB_DIR}"' EXIT
mkdir -p "${HOST_STUB_DIR}/zephyr/drivers"
cat > "${HOST_STUB_DIR}/zephyr/drivers/sensor.h" <<'EOF'
#ifndef LINKR_DEBUGGER_UNIT_SENSOR_H_
#define LINKR_DEBUGGER_UNIT_SENSOR_H_

#include <stdint.h>

struct sensor_value {
	int32_t val1;
	int32_t val2;
};

#endif
EOF
cat > "${HOST_STUB_DIR}/zephyr/app_version.h" <<'EOF'
#ifndef LINKR_DEBUGGER_UNIT_APP_VERSION_H_
#define LINKR_DEBUGGER_UNIT_APP_VERSION_H_

#define APP_VERSION_STRING "0.3.0-test"
#define APP_VERSION_EXTENDED_STRING "0.3.0-test+0"
#define APP_BUILD_VERSION app-git-build-1
#define CONFIG_ARCH "arm-test"
#define CONFIG_SOC "rp2350a-test"
#define CONFIG_BOARD_TARGET "test-board-target"
#define CONFIG_LINKR_DEBUGGER_FAULT_INJECTION 1
#define CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION "test-image"

#endif
EOF
cat > "${HOST_STUB_DIR}/zephyr/version.h" <<'EOF'
#ifndef LINKR_DEBUGGER_UNIT_VERSION_H_
#define LINKR_DEBUGGER_UNIT_VERSION_H_

#define BUILD_VERSION unit-test-build-1

#endif
EOF
mkdir -p "${HOST_STUB_DIR}/zephyr/drivers"
cat > "${HOST_STUB_DIR}/zephyr/drivers/sensor.h" <<'EOF'
#ifndef LINKR_DEBUGGER_UNIT_SENSOR_H_
#define LINKR_DEBUGGER_UNIT_SENSOR_H_

#include <stdint.h>

struct sensor_value {
	int32_t val1;
	int32_t val2;
};

#endif
EOF

${CC} -std=c11 -Wall -Wextra -Werror \
	-DCONFIG_SOC_SERIES_RP2350 \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/linkr_debugger_board_model_fixture.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_model.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_model.c" \
	-o "${OUT}/linkr_debugger_model_rp2350_test"

"${OUT}/linkr_debugger_model_rp2350_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_serial_model.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_serial_model.c" \
	-o "${OUT}/linkr_debugger_serial_model_test"

"${OUT}/linkr_debugger_serial_model_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_SERIAL_HOST_TEST \
	-pthread \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/serial_runtime_stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_serial_model.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_serial.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_serial_runtime.c" \
	-o "${OUT}/linkr_debugger_serial_runtime_test"

"${OUT}/linkr_debugger_serial_runtime_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_CODEC_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_codec.c" \
	-o "${OUT}/linkr_debugger_config_codec_test"

"${OUT}/linkr_debugger_config_codec_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_CODEC_HOST_TEST \
	-DLINKR_DEBUGGER_CONFIG_STORE_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_store.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_store.c" \
	-o "${OUT}/linkr_debugger_config_store_test"

"${OUT}/linkr_debugger_config_store_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_CODEC_HOST_TEST \
	-DLINKR_DEBUGGER_CONFIG_SERVICE_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_policy.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_policy.c" \
	-o "${OUT}/linkr_debugger_config_policy_test"

"${OUT}/linkr_debugger_config_policy_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_CODEC_HOST_TEST \
	-DLINKR_DEBUGGER_CONFIG_SERVICE_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_replay.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_replay.c" \
	-o "${OUT}/linkr_debugger_config_replay_test"

"${OUT}/linkr_debugger_config_replay_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_CODEC_HOST_TEST \
	-DLINKR_DEBUGGER_CONFIG_SERVICE_HOST_TEST \
	-pthread \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_policy.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_replay.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_service_state.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_service.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_service.c" \
	-o "${OUT}/linkr_debugger_config_service_test"

"${OUT}/linkr_debugger_config_service_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_HTTP_HOST_TEST=1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-include "${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_http_stubs.h" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_http_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_json.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_encode.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_result.c" \
	-o "${OUT}/linkr_debugger_config_http_codec_test"

"${OUT}/linkr_debugger_config_http_codec_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CONFIG_HTTP_HOST_TEST=1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-include "${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_http_stubs.h" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_http.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_codec.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_http_body.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_json.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_encode.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http_result.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_http.c" \
	-o "${OUT}/linkr_debugger_config_http_test"

"${OUT}/linkr_debugger_config_http_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_summary.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_summary.c" \
	-o "${OUT}/linkr_debugger_config_summary_test"

"${OUT}/linkr_debugger_config_summary_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_summary.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_config_shell.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_config_shell.c" \
	-o "${OUT}/linkr_debugger_config_shell_test"

"${OUT}/linkr_debugger_config_shell_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/pd_shell_stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_pd_shell.c" \
	-o "${OUT}/linkr_debugger_pd_shell_test"

"${OUT}/linkr_debugger_pd_shell_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_OTA_HOST_TEST \
	-DLINKR_DEBUGGER_OTA_FULL_HOST_TEST \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-pthread \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-include "${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_ota_stubs.h" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_ota.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_flash_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_ota.c" \
	-o "${OUT}/linkr_debugger_ota_parser_test"

"${OUT}/linkr_debugger_ota_parser_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CAPTIVE_PORTAL_HOST_TEST \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_captive_portal.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_portal.c" \
	-o "${OUT}/linkr_debugger_portal_test"

"${OUT}/linkr_debugger_portal_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_http_body.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_http_body.c" \
	-o "${OUT}/linkr_debugger_http_body_test"

"${OUT}/linkr_debugger_http_body_test"

HTTP_NET_STUB_DIR="${HOST_STUB_DIR}/http_net"
mkdir -p \
	"${HTTP_NET_STUB_DIR}/zephyr/data" \
	"${HTTP_NET_STUB_DIR}/zephyr/logging" \
	"${HTTP_NET_STUB_DIR}/zephyr/net/http" \
	"${HTTP_NET_STUB_DIR}/zephyr/sys"
for stub in \
	zephyr/data/json.h \
	zephyr/kernel.h \
	zephyr/logging/log.h \
	zephyr/net/http/service.h \
	zephyr/net/http/parser.h \
	zephyr/net/http/server.h \
	zephyr/net/http/status.h \
	zephyr/sys/printk.h
do
	: > "${HTTP_NET_STUB_DIR}/${stub}"
done
for asset in \
	linkr_debugger_web_index.html.gz.inc \
	linkr_debugger_web_app.css.gz.inc \
	linkr_debugger_web_app.js.gz.inc \
	linkr_debugger_web_logic_decoder.js.gz.inc \
	linkr_debugger_web_logic_decoder_bg.wasm.gz.inc \
	linkr_debugger_web_linkr_mark.svg.gz.inc \
	linkr_debugger_web_linkr_logo.svg.gz.inc \
	linkr_debugger_web_robots.txt.gz.inc
do
	printf '%s\n' '0x00' > "${HTTP_NET_STUB_DIR}/${asset}"
done

${CC} -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror \
	-Wno-unused-function -Wno-unused-variable -Wno-unused-parameter \
	-ffunction-sections -fdata-sections \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HTTP_NET_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_http_net.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_gpio_error.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_http_body.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${GC_SECTIONS}" \
	-o "${OUT}/linkr_debugger_http_net_test"

"${OUT}/linkr_debugger_http_net_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_build_info.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_build_info.c" \
	-o "${OUT}/linkr_debugger_build_info_test"

"${OUT}/linkr_debugger_build_info_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_gpio_error.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_gpio_error.c" \
	-o "${OUT}/linkr_debugger_gpio_error_test"

"${OUT}/linkr_debugger_gpio_error_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CAPTURE_ARENA_HOST_TEST \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arena.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_capture_arena.c" \
	-o "${OUT}/linkr_debugger_capture_arena_test"

"${OUT}/linkr_debugger_capture_arena_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_engine.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_capture_engine.c" \
	-o "${OUT}/linkr_debugger_capture_engine_test"

"${OUT}/linkr_debugger_capture_engine_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_gpio_guard.c" \
	-DLINKR_DEBUGGER_LA_HOST_TEST -DLINKR_DEBUGGER_CONTROL_GPIO_HOST_TEST \
	-DCONFIG_SOC_SERIES_RP2350 \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_logic_analyzer.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_capture_gpio_guard.c" \
	-o "${OUT}/linkr_debugger_capture_gpio_guard_test"

"${OUT}/linkr_debugger_capture_gpio_guard_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_ws_sampler_sync.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_gpio_error.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	-o "${OUT}/linkr_debugger_ws_sampler_sync_test"

"${OUT}/linkr_debugger_ws_sampler_sync_test"

${CC} -std=c11 -Wall -Wextra -Werror -Wno-unused-function \
	-pthread \
	-DLINKR_DEBUGGER_CAPTURE_ARENA_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_LA_HOST_TEST \
	-DLINKR_DEBUGGER_SIGROK_LINKR_HOST_TEST \
	-DCONFIG_SOC_SERIES_RP2350 \
	-ffunction-sections -fdata-sections \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arena.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_logic_analyzer.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_sigrok_linkr.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_ws_slot_pool.c" \
	"${GC_SECTIONS}" \
	-o "${OUT}/linkr_debugger_ws_slot_pool_test"

"${OUT}/linkr_debugger_ws_slot_pool_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-pthread \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_blob.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_catalog.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_sha256.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_mutation.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_flash_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task.c" \
	-o "${OUT}/linkr_debugger_task_test"

"${OUT}/linkr_debugger_task_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_blob.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_blob.c" \
	-o "${OUT}/linkr_debugger_task_blob_test"

"${OUT}/linkr_debugger_task_blob_test"

${CC} -std=c11 -O2 -Wall -Wextra -Werror \
	-Wframe-larger-than=256 \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	-c "${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	-o "${OUT}/stack_json_value.o"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_catalog.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_catalog.c" \
	-o "${OUT}/linkr_debugger_task_catalog_test"

"${OUT}/linkr_debugger_task_catalog_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_http_task_response.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_http_task_response.c" \
	-o "${OUT}/linkr_debugger_http_task_response_test"

"${OUT}/linkr_debugger_http_task_response_test"

${CC} -std=c11 -O2 -Wall -Wextra -Werror \
	-Wframe-larger-than=1024 \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_TASK_HTTP_HOST_TEST=1 \
	-include "${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_http_stubs.h" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	-c "${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_http.c" \
	-o "${OUT}/stack_task_http.o"

${CC} -std=c11 -O2 -Wall -Wextra -Werror \
	-Wframe-larger-than=1024 \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-I"${HOST_STUB_DIR}" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	-c "${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task.c" \
	-o "${OUT}/stack_task.o"

${CC} -std=c11 -O2 -Wall -Wextra -Werror \
	-Wframe-larger-than=512 \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	-c "${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_mutation.c" \
	-o "${OUT}/stack_task_mutation.o"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_TASK_HTTP_HOST_TEST=1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-include "${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_http_stubs.h" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_http.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_catalog.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_http.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_blob.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_sha256.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_mutation.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_http_task_response.c" \
	-o "${OUT}/linkr_debugger_task_http_test"

"${OUT}/linkr_debugger_task_http_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_TASK_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host" \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_task_shell.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_shell.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_cursor.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_json_value.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_parse.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_blob.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_catalog.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_sha256.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_task_mutation.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_flash_arbiter.c" \
	-o "${OUT}/linkr_debugger_task_shell_test"

"${OUT}/linkr_debugger_task_shell_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_capture_arbiter.c" \
	-o "${OUT}/linkr_debugger_capture_arbiter_test"

"${OUT}/linkr_debugger_capture_arbiter_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_FLASH_ARBITER_HOST_TEST \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_flash_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_flash_arbiter.c" \
	-o "${OUT}/linkr_debugger_flash_arbiter_test"

"${OUT}/linkr_debugger_flash_arbiter_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_LA_HOST_TEST \
	-DCONFIG_SOC_SERIES_RP2350 \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_logic_analyzer.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_logic_analyzer.c" \
	-o "${OUT}/linkr_debugger_logic_analyzer_test"

"${OUT}/linkr_debugger_logic_analyzer_test"

${CC} -std=c11 -Wall -Wextra -Werror -DLINKR_AMP_HOST_TEST \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_amp.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_amp.c" \
	-o "${OUT}/linkr_debugger_amp_test"

"${OUT}/linkr_debugger_amp_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_CAPTURE_ARBITER_HOST_TEST \
	-DLINKR_DEBUGGER_CAPTURE_ARENA_HOST_TEST \
	-DLINKR_DEBUGGER_LA_HOST_TEST \
	-DLINKR_DEBUGGER_SIGROK_LINKR_HOST_TEST \
	-DCONFIG_SOC_SERIES_RP2350 \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arbiter.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_capture_arena.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_logic_analyzer.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_sigrok_linkr.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_sigrok_linkr.c" \
	-o "${OUT}/linkr_debugger_sigrok_linkr_test"

"${OUT}/linkr_debugger_sigrok_linkr_test"

python3 "${ROOT}/apps/radxa_linkr_debugger/tests/test_logic_analyzer_hil_perf.py"

python3 "${ROOT}/apps/radxa_linkr_debugger/tests/test_i2c_pio_timing.py"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_NET_SETTINGS_HOST_TEST=1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_net_settings.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_net_settings.c" \
	-o "${OUT}/linkr_debugger_net_settings_test"

"${OUT}/linkr_debugger_net_settings_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_NET_SETTINGS_HOST_TEST=1 \
	-ffunction-sections -fdata-sections \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_net_settings.c" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_webusb_url.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_webusb_url.c" \
	"${GC_SECTIONS}" \
	-o "${OUT}/linkr_debugger_webusb_url_test"

"${OUT}/linkr_debugger_webusb_url_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/pd_stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_pd.c" \
	-o "${OUT}/linkr_debugger_pd_test"

"${OUT}/linkr_debugger_pd_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-DLINKR_DEBUGGER_BOOTSEL_BUTTON_HOST_TEST=1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/src/linkr_debugger_bootsel_button.c" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_bootsel_button.c" \
	-o "${OUT}/linkr_debugger_bootsel_button_test"

"${OUT}/linkr_debugger_bootsel_button_test"

${CC} -std=c11 -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/reboot_stubs" \
	-I"${ROOT}/apps/radxa_linkr_debugger/src" \
	"${ROOT}/apps/radxa_linkr_debugger/tests/model_host/test_linkr_debugger_reboot.c" \
	-o "${OUT}/linkr_debugger_reboot_test"

"${OUT}/linkr_debugger_reboot_test"
