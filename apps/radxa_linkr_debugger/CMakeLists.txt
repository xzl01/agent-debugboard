# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Copyright (c) Radxa Computer (Shenzhen) Co., Ltd.
# Copyright (c) Jiali Chen <chenjiali@radxa.com>

cmake_minimum_required(VERSION 3.28.0)

# Zephyr has built-in application-version support: a VERSION file produces
# generated app_version.h and APP_BUILD_VERSION from git describe. Pass the
# application repository's own describe result as BUILD_VERSION so the kernel
# build identity used by uname-style output describes this firmware image
# rather than the Zephyr checkout.
set(LINKR_DEBUGGER_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
if(NOT DEFINED BUILD_VERSION)
  find_program(LINKR_DEBUGGER_GIT_EXECUTABLE NAMES git)
  set(LINKR_DEBUGGER_GIT_RESULT 1)
  if(LINKR_DEBUGGER_GIT_EXECUTABLE)
    execute_process(
      COMMAND "${LINKR_DEBUGGER_GIT_EXECUTABLE}" describe
              --always --abbrev=12 --dirty
      WORKING_DIRECTORY "${LINKR_DEBUGGER_REPO_ROOT}"
      OUTPUT_VARIABLE LINKR_DEBUGGER_GIT_DESCRIPTION
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
      RESULT_VARIABLE LINKR_DEBUGGER_GIT_RESULT
    )
  endif()
  if(LINKR_DEBUGGER_GIT_RESULT EQUAL 0)
    set(BUILD_VERSION "${LINKR_DEBUGGER_GIT_DESCRIPTION}")
  else()
    set(BUILD_VERSION "unknown")
    message(WARNING "radxa-linkr-debugger firmware build id unavailable; using 'unknown'")
  endif()
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(radxa_linkr_debugger)

if(CONFIG_SOC_FAMILY_RPI_PICO_CPU1_ENABLE)
  set(worker_bin ${CMAKE_BINARY_DIR}/../linkr_worker/zephyr/zephyr.bin)
  set_source_files_properties(${worker_bin} PROPERTIES GENERATED TRUE)
  generate_inc_file_for_target(app ${worker_bin}
    ${ZEPHYR_BINARY_DIR}/include/generated/linkr_worker.inc)
  target_sources(app PRIVATE src/linkr_debugger_amp.c)
endif()

zephyr_linker_sources(SECTIONS sections-rom.ld)
zephyr_linker_sources(RAM_SECTIONS SORT_KEY 0 sections-ram.ld)
zephyr_iterable_section(NAME http_resource_desc_linkr_debugger_http_service
  KVMA RAM_REGION GROUP RODATA_REGION)

find_program(NPM_EXECUTABLE NAMES npm REQUIRED)
find_program(ZOPFLI_EXECUTABLE NAMES zopfli REQUIRED)

set(linkr_debugger_web_dir ${CMAKE_CURRENT_SOURCE_DIR}/../../web)
set(linkr_debugger_web_dist_dir ${ZEPHYR_BINARY_DIR}/web-dist)
set(linkr_debugger_web_gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
set(linkr_debugger_web_dist_files
  ${linkr_debugger_web_dist_dir}/index.html
  ${linkr_debugger_web_dist_dir}/assets/app.css
  ${linkr_debugger_web_dist_dir}/assets/app.js
  ${linkr_debugger_web_dist_dir}/assets/decoder/logic-decoder.js
  ${linkr_debugger_web_dist_dir}/assets/decoder/logic-decoder_bg.wasm
  ${linkr_debugger_web_dist_dir}/linkr-mark.svg
  ${linkr_debugger_web_dist_dir}/linkr-logo.svg
  ${linkr_debugger_web_dist_dir}/robots.txt
)

file(GLOB_RECURSE linkr_debugger_web_sources CONFIGURE_DEPENDS
  ${linkr_debugger_web_dir}/src/*
  ${linkr_debugger_web_dir}/scripts/*
  ${linkr_debugger_web_dir}/decoder/src/*
  ${linkr_debugger_web_dir}/decoder/tests/*
)
list(APPEND linkr_debugger_web_sources
  ${linkr_debugger_web_dir}/decoder/Cargo.lock
  ${linkr_debugger_web_dir}/decoder/Cargo.toml
  ${linkr_debugger_web_dir}/index.html
  ${linkr_debugger_web_dir}/public/linkr-mark.svg
  ${linkr_debugger_web_dir}/public/linkr-logo.svg
  ${linkr_debugger_web_dir}/public/robots.txt
  ${linkr_debugger_web_dir}/package-lock.json
  ${linkr_debugger_web_dir}/package.json
  ${linkr_debugger_web_dir}/postcss.config.js
  ${linkr_debugger_web_dir}/tailwind.config.js
  ${linkr_debugger_web_dir}/tsconfig.json
  ${linkr_debugger_web_dir}/tsconfig.node.json
  ${linkr_debugger_web_dir}/vite.config.ts
)

add_custom_command(
  OUTPUT ${linkr_debugger_web_dist_files}
  COMMAND ${NPM_EXECUTABLE} ci --ignore-scripts --no-audit --no-fund
  COMMAND ${CMAKE_COMMAND} -E env VITE_OUT_DIR=${linkr_debugger_web_dist_dir}
          ${NPM_EXECUTABLE} run build:firmware
  COMMAND ${CMAKE_COMMAND} -E copy
          ${linkr_debugger_web_dir}/public/linkr-mark.svg
          ${linkr_debugger_web_dist_dir}/linkr-mark.svg
  COMMAND ${CMAKE_COMMAND} -E copy
          ${linkr_debugger_web_dir}/public/linkr-logo.svg
          ${linkr_debugger_web_dist_dir}/linkr-logo.svg
  COMMAND ${CMAKE_COMMAND} -E copy
          ${linkr_debugger_web_dir}/public/robots.txt
          ${linkr_debugger_web_dist_dir}/robots.txt
  DEPENDS ${linkr_debugger_web_sources}
  WORKING_DIRECTORY ${linkr_debugger_web_dir}
  COMMENT "Building embedded Web UI"
  VERBATIM
)

# Zopfli 1.0.3 produces reproducible gzip streams without changing web-dist.
# file2hex only encodes the verified gzip bytes; it must not compress again.
set(linkr_debugger_zopfli_script
  ${CMAKE_CURRENT_SOURCE_DIR}/scripts/zopfli_compress.py)
function(linkr_debugger_embed_web_resource source_name output_name)
  set(source_file "${linkr_debugger_web_dist_dir}/${source_name}")
  set(gzip_file "${linkr_debugger_web_gen_dir}/${output_name}.gz")
  add_custom_command(
    OUTPUT "${gzip_file}"
    COMMAND ${Python3_EXECUTABLE} "${linkr_debugger_zopfli_script}"
            --zopfli "${ZOPFLI_EXECUTABLE}"
            --input "${source_file}" --output "${gzip_file}"
    DEPENDS "${source_file}" "${linkr_debugger_zopfli_script}"
            "${ZOPFLI_EXECUTABLE}"
    COMMENT "Compressing ${source_name} with Zopfli"
    VERBATIM
  )
  generate_inc_file_for_target(app "${gzip_file}" "${gzip_file}.inc")
endfunction()

linkr_debugger_embed_web_resource(index.html linkr_debugger_web_index.html)
linkr_debugger_embed_web_resource(linkr-mark.svg linkr_debugger_web_linkr_mark.svg)
linkr_debugger_embed_web_resource(linkr-logo.svg linkr_debugger_web_linkr_logo.svg)
linkr_debugger_embed_web_resource(robots.txt linkr_debugger_web_robots.txt)
linkr_debugger_embed_web_resource(assets/app.css linkr_debugger_web_app.css)
linkr_debugger_embed_web_resource(assets/app.js linkr_debugger_web_app.js)
linkr_debugger_embed_web_resource(assets/decoder/logic-decoder.js
  linkr_debugger_web_logic_decoder.js)
linkr_debugger_embed_web_resource(assets/decoder/logic-decoder_bg.wasm
  linkr_debugger_web_logic_decoder_bg.wasm)

target_sources(app PRIVATE
  src/main.c
  src/i2c_rpi_pico_pio.c
  src/linkr_debugger_build_info.c
  src/linkr_debugger_bootsel_button.c
  src/linkr_debugger_board_model.c
  src/linkr_debugger_serial_model.c
  src/linkr_debugger_serial.c
  src/linkr_debugger_serial_net.c
  src/linkr_debugger_serial_http.c
  src/linkr_debugger_captive_portal.c
  src/linkr_debugger_capture_arbiter.c
  src/linkr_debugger_capture_arena.c
  src/linkr_debugger_capture_gpio_guard.c
  src/linkr_debugger_control.c
  src/linkr_debugger_gpio_error.c
  src/linkr_debugger_config_codec.c
  src/linkr_debugger_config_store.c
  src/linkr_debugger_config_replay.c
  src/linkr_debugger_config_policy.c
  src/linkr_debugger_config_service.c
  src/linkr_debugger_config_service_adapters.c
  src/linkr_debugger_config_service_state.c
  src/linkr_debugger_config_http.c
  src/linkr_debugger_config_http_encode.c
  src/linkr_debugger_config_http_json.c
  src/linkr_debugger_config_http_parse.c
  src/linkr_debugger_config_http_result.c
  src/linkr_debugger_config_summary.c
  src/linkr_debugger_config_shell.c
  src/linkr_debugger_flash_arbiter.c
  src/linkr_debugger_http_body.c
  src/linkr_debugger_http_task_response.c
  src/linkr_debugger_task_catalog.c
  src/linkr_debugger_task_http.c
  src/linkr_debugger_task_blob.c
  src/linkr_debugger_http.c
  src/linkr_debugger_logic_analyzer.c
  src/linkr_debugger_json_cursor.c
  src/linkr_debugger_json_value.c
  src/linkr_debugger_monitoring.c
  src/linkr_debugger_model.c
  src/linkr_debugger_network.c
  src/linkr_debugger_net_settings.c
  src/linkr_debugger_pd.c
  src/linkr_debugger_power_json.c
  src/linkr_debugger_reboot.c
  src/wch_ch224a.c
  src/linkr_debugger_task.c
  src/linkr_debugger_task_parse.c
  src/linkr_debugger_task_sha256.c
  src/linkr_debugger_task_mutation.c
  src/linkr_debugger_task_shell.c
  src/linkr_debugger_shell.c
  src/linkr_debugger_sigrok_linkr.c
  src/linkr_debugger_ws.c
  src/linkr_debugger_webusb_url.c
  src/linkr_debugger_usb_net.c
)

target_sources_ifdef(CONFIG_LINKR_DEBUGGER_OTA app PRIVATE
  src/linkr_debugger_ota.c
)

# Zephyr emits zephyr.uf2 from the raw header-less app hex, which MCUboot
# refuses to boot; BOOTSEL-flashing that file bricks the board. Regenerate
# the app-only UF2 from the imgtool-formatted hex after every build.
# The combined MCUboot+app UF2 is generated by the sysbuild-level target
# defined in sysbuild.cmake.
if(CONFIG_BOOTLOADER_MCUBOOT)
  add_custom_target(linkr_debugger_merge_uf2 ALL
    COMMAND ${CMAKE_COMMAND}
      -DAPP_BUILD_DIR=${CMAKE_BINARY_DIR}
      -DSYSBUILD_DIR=${CMAKE_BINARY_DIR}/..
      -DZEPHYR_BASE=${ZEPHYR_BASE}
      -DPYTHON=${Python3_EXECUTABLE}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/merge_uf2.cmake
    DEPENDS ${CMAKE_BINARY_DIR}/zephyr/zephyr.signed.hex
    COMMENT "Generating MCUboot-bootable and combined UF2 artifacts"
  )
endif()
