#!/usr/bin/env python3
"""Offline unit tests for logic_analyzer_hil_perf.py."""

import argparse
import copy
import errno
import gzip
import importlib.util
import json
import pathlib
import sys
import types
import unittest
from dataclasses import asdict
from collections.abc import Mapping
from typing import cast
from unittest import mock

RUNNER_PATH = pathlib.Path(__file__).resolve().with_name("logic_analyzer_hil_perf.py")
RUNNER_SPEC = importlib.util.spec_from_file_location("logic_analyzer_hil_perf", RUNNER_PATH)
if RUNNER_SPEC is None or RUNNER_SPEC.loader is None:
    raise RuntimeError(f"failed to load {RUNNER_PATH}")
runner = importlib.util.module_from_spec(RUNNER_SPEC)
sys.modules[RUNNER_SPEC.name] = runner
RUNNER_SPEC.loader.exec_module(runner)

DECODER_PATH = RUNNER_PATH.with_name("sigrok_data_decoder.py")
DECODER_SPEC = importlib.util.spec_from_file_location("sigrok_data_decoder", DECODER_PATH)
if DECODER_SPEC is None or DECODER_SPEC.loader is None:
    raise RuntimeError(f"failed to load {DECODER_PATH}")
ws_decoder = importlib.util.module_from_spec(DECODER_SPEC)
DECODER_SPEC.loader.exec_module(ws_decoder)

FakeWebSocketTimeoutException = type("WebSocketTimeoutException", (Exception,), {})
ADC0_PAD_RAW = 2000
ADC0_PAD_MV = 2608
ADC0_SOURCE_UV = 20_000_002


class FakeSocket:
    def __init__(self, frames: list[bytes]) -> None:
        self.buffer = b"".join(frames)
        self.sent: list[bytes] = []
        self.closed = False

    def __enter__(self) -> "FakeSocket":
        return self

    def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
        self.close()

    def settimeout(self, timeout: float) -> None:
        pass

    def close(self) -> None:
        self.closed = True

    def sendall(self, data: bytes) -> None:
        self.sent.append(data)

    def recv(self, byte_count: int) -> bytes:
        if not self.buffer:
            return b""
        chunk = self.buffer[:byte_count]
        self.buffer = self.buffer[byte_count:]
        return chunk


class FakeWsConnection:
    def __init__(self, frames: list[bytes]) -> None:
        self.frames = frames
        self.sent: list[tuple[bytes, int]] = []
        self.timeout: float | None = None
        self.closed = False
        self.recv_calls = 0

    def settimeout(self, timeout: float) -> None:
        self.timeout = timeout

    def send(self, data: bytes, opcode: int) -> None:
        self.sent.append((data, opcode))

    def recv(self) -> bytes:
        self.recv_calls += 1
        if not self.frames:
            raise TimeoutError("no frames")
        return self.frames.pop(0)

    def close(self) -> None:
        self.closed = True


class FakeWebSocketModule:
    class ABNF:
        OPCODE_BINARY = 2


class FakeJsonWsConnection:
    def __init__(self, frames: list[object]) -> None:
        self.frames = frames
        self.sent: list[object] = []
        self.timeout: float | None = None
        self.closed = False

    def settimeout(self, timeout: float) -> None:
        self.timeout = timeout

    def send(self, data: object, opcode: int | None = None) -> None:
        self.sent.append((data, opcode))

    def recv(self) -> object:
        if not self.frames:
            raise TimeoutError("no json frames")
        frame = self.frames.pop(0)
        if isinstance(frame, BaseException):
            raise frame
        return frame

    def close(self) -> None:
        self.closed = True


def adc_http_readings() -> list[dict[str, object]]:
    return [
        {
            "name": "5v_out",
            "signal": "INA226_5V",
            "power_enabled": True,
            "raw": None,
            "mv": 5010,
            "voltage_valid": True,
            "voltage_uv": 5010000,
            "sensor_channel": "current",
            "unit": "A",
            "sensor_value": {"val1": 0, "val2": 540000},
            "current_ua": 540000,
        },
        {
            "name": "12v_out",
            "signal": "INA226_12V",
            "power_enabled": False,
            "raw": None,
            "mv": 12020,
            "voltage_valid": True,
            "voltage_uv": 12020000,
            "sensor_channel": "current",
            "unit": "A",
            "sensor_value": {"val1": 0, "val2": 120000},
            "current_ua": 120000,
        },
        {
            "name": "20v_out",
            "signal": "INA226_20V",
            "power_enabled": True,
            "raw": None,
            "mv": 20030,
            "voltage_valid": True,
            "voltage_uv": 20030000,
            "sensor_channel": "current",
            "unit": "A",
            "sensor_value": {"val1": 0, "val2": 20000},
            "current_ua": 20000,
        },
        {
            "name": "vdd_5v",
            "signal": "INA226_VDD_5V",
            "power_enabled": True,
            "raw": None,
            "mv": 5000,
            "voltage_valid": True,
            "voltage_uv": 5000000,
            "sensor_channel": "current",
            "unit": "A",
            "sensor_value": {"val1": 0, "val2": 150000},
            "current_ua": 150000,
        },
        {
            "name": "adc0",
            "signal": "GPIO26_ADC0",
            "note": "PD input divider; source voltage",
            "role": "pd_input",
            "raw": ADC0_PAD_RAW,
            "mv": ADC0_PAD_MV,
            "sensor_channel": "voltage",
            "unit": "V",
            "sensor_value": {"val1": 20, "val2": 2},
        },
        {
            "name": "adc1",
            "signal": "GPIO27_ADC1",
            "role": "native",
            "raw": 1700,
            "mv": 1100,
            "sensor_channel": "voltage",
            "unit": "V",
            "sensor_value": {"val1": 1, "val2": 100000},
        },
        {
            "name": "adc2",
            "signal": "GPIO28_ADC2",
            "role": "native",
            "raw": 3000,
            "mv": 2200,
            "sensor_channel": "voltage",
            "unit": "V",
            "sensor_value": {"val1": 2, "val2": 200000},
        },
        {
            "name": "adc3",
            "signal": "GPIO29_ADC3",
            "role": "native",
            "raw": 1900,
            "mv": 1234,
            "sensor_channel": "voltage",
            "unit": "V",
            "sensor_value": {"val1": 1, "val2": 234000},
        },
    ]


def adc_ws_single_readings() -> list[dict[str, object]]:
    return [
        {
            "name": "5v_out",
            "signal": "INA226_5V",
            "kind": "current",
            "unit": "uA",
            "power_enabled": True,
            "current_ua": 540000,
            "voltage_valid": True,
            "voltage_uv": 5010000,
            "value": 540000,
        },
        {
            "name": "12v_out",
            "signal": "INA226_12V",
            "kind": "current",
            "unit": "uA",
            "power_enabled": False,
            "current_ua": 120000,
            "voltage_valid": True,
            "voltage_uv": 12020000,
            "value": 120000,
        },
        {
            "name": "20v_out",
            "signal": "INA226_20V",
            "kind": "current",
            "unit": "uA",
            "power_enabled": True,
            "current_ua": 20000,
            "voltage_valid": True,
            "voltage_uv": 20030000,
            "value": 20000,
        },
        {
            "name": "vdd_5v",
            "signal": "INA226_VDD_5V",
            "kind": "current",
            "unit": "uA",
            "power_enabled": True,
            "current_ua": 150000,
            "voltage_valid": True,
            "voltage_uv": 5000000,
            "value": 150000,
        },
        {
            "name": "adc0",
            "signal": "GPIO26_ADC0",
            "kind": "voltage",
            "unit": "uV",
            "role": "pd_input",
            "note": "source voltage",
            "value": ADC0_SOURCE_UV,
        },
        {"name": "adc1", "signal": "GPIO27_ADC1", "kind": "voltage", "unit": "uV", "role": "native", "value": 1100000},
        {"name": "adc2", "signal": "GPIO28_ADC2", "kind": "voltage", "unit": "uV", "role": "native", "value": 2200000},
        {"name": "adc3", "signal": "GPIO29_ADC3", "kind": "voltage", "unit": "uV", "role": "native", "value": 1234000},
    ]


def adc_ws_single_message(
    sequence: int = 1,
    *,
    uptime_us: int | None = None,
    device_t_mono_us: int | None = None,
) -> str:
    if uptime_us is None:
        uptime_us = sequence
    if device_t_mono_us is None:
        device_t_mono_us = uptime_us
    return json.dumps(
        {
            "type": "telemetry",
            "topic": "adc",
            "schema": "radxa-linkr-debugger.v1",
            "sequence": sequence,
            "uptime_us": uptime_us,
            "sample_sequence": sequence,
            "device_t_mono_us": device_t_mono_us,
            "readings": adc_ws_single_readings(),
        },
        separators=(",", ":"),
    )


def adc_ws_batch_channels() -> list[dict[str, object]]:
    return [
        {"name": "5v_out", "signal": "INA226_5V", "kind": "current", "unit": "uA"},
        {"name": "12v_out", "signal": "INA226_12V", "kind": "current", "unit": "uA"},
        {"name": "20v_out", "signal": "INA226_20V", "kind": "current", "unit": "uA"},
        {"name": "vdd_5v", "signal": "INA226_VDD_5V", "kind": "current", "unit": "uA"},
        {
            "name": "adc0",
            "signal": "GPIO26_ADC0",
            "kind": "voltage",
            "unit": "uV",
            "role": "pd_input",
            "note": "source voltage",
        },
        {"name": "adc1", "signal": "GPIO27_ADC1", "kind": "voltage", "unit": "uV", "role": "native"},
        {"name": "adc2", "signal": "GPIO28_ADC2", "kind": "voltage", "unit": "uV", "role": "native"},
        {"name": "adc3", "signal": "GPIO29_ADC3", "kind": "voltage", "unit": "uV", "role": "native"},
    ]


def adc_ws_batch_sample(
    sequence: int = 1,
    *,
    uptime_us: int = 1000,
    power_enabled_mask: object = 15,
    voltage_valid_mask: object = 15,
) -> dict[str, object]:
    return {
        "sequence": sequence,
        "uptime_us": uptime_us,
        "power_enabled_mask": power_enabled_mask,
        "voltage_valid_mask": voltage_valid_mask,
        "values": [540000, 120000, 20000, 150000, ADC0_SOURCE_UV, 1100000, 2200000, 1234000],
        "voltages_uv": [5010000, 12020000, 20030000, 5000000],
    }


def adc_ws_batch_message(samples: list[dict[str, object]] | None = None) -> dict[str, object]:
    return {
        "type": "telemetry-batch",
        "topic": "adc",
        "schema": "radxa-linkr-debugger.v1",
        "dropped_samples": 0,
        "channels": adc_ws_batch_channels(),
        "samples": samples if samples is not None else [adc_ws_batch_sample()],
    }


class SigrokDataDecoderTests(unittest.TestCase):
    @staticmethod
    def decode(module, sample_count: int, channel_mask: int, compression: int, payload: bytes) -> bytes:
        meta = runner.SigrokDataMeta(0xFFFFFC, sample_count, compression, channel_mask)
        if module is runner:
            return runner.decode_sigrok_data_payload(meta, payload)
        return ws_decoder.decode_data_payload(asdict(meta), payload)

    def test_short_runs(self) -> None:
        for module in (runner, ws_decoder):
            self.assertEqual(self.decode(module, 13, 0x7c, 9, bytes([31, 0xe0, 0x65])),
                             bytes([31]) + bytes(8) + bytes([5]) * 4)
            for k in range(2, 8):
                mask = (1 << k) - 1
                n = 256 >> k
                self.assertEqual(self.decode(module, 4096, mask, 9, b"\xff" * (4096 // n)),
                                 bytes([mask]) * 4096)
            for count, mask, body in [(1, 1, b"a"), (1, 255, b"a"), (4097, 3, b"a"),
                                      (1, 3, b""), (1, 3, b"\x04"), (2, 3, b"\x00")]:
                with self.assertRaisesRegex(ValueError, "SHORT_RUNS"):
                    self.decode(module, count, mask, 9, body)

    def test_periodic_motifs(self) -> None:
        for module in (runner, ws_decoder):
            self.assertEqual(self.decode(module, 4096, 0x7c, 8, bytes(range(32))), bytes(range(32)) * 128)
            wide = bytes.fromhex("0001ff07")
            self.assertEqual(self.decode(module, 5, 0x7ff, 8, wide), wide * 2 + wide[:2])
            for count, mask, body in [(3, 3, bytes(2)), (4097, 3, bytes(2)), (200, 3, bytes(65)),
                                      (5, 3, bytes([0, 4])), (5, 0x7ff, bytes(3)), (5, 3, b"")]:
                with self.assertRaisesRegex(ValueError, "PERIODIC"):
                    self.decode(module, count, mask, 8, body)

    def test_dense_bits_golden_vectors(self) -> None:
        vectors = [
            (0x024B, 9, "2088418a391f", bytes([0, 1, 2, 3, 4, 5, 6, 7, 31])),
            (0x07FF, 7, "0008c0ff015815554913", bytes.fromhex("00000100ff0700045501aa02d204")),
            (0x0441, 9, "c8d59900", bytes([0, 1, 7, 2, 5, 3, 6, 4, 0])),
        ]
        for module in (runner, ws_decoder):
            for mask, count, body_hex, expected in vectors:
                with self.subTest(decoder=module.__name__, mask=mask):
                    self.assertEqual(self.decode(module, count, mask, 7, bytes.fromhex(body_hex)), expected)

    def test_dense_bits_all_widths_and_odd_counts(self) -> None:
        for width in range(1, 12):
            for count in (1, 7, 9, 17):
                mask = (1 << width) - 1
                samples = [(index * 37 + index // 2) & mask for index in range(count)]
                samples[-1] = mask
                bitstream = sum(sample << (index * width) for index, sample in enumerate(samples))
                payload = bitstream.to_bytes((count * width + 7) // 8, "little")
                expected = b"".join(sample.to_bytes((width + 7) // 8, "little") for sample in samples)
                for module in (runner, ws_decoder):
                    with self.subTest(decoder=module.__name__, width=width, count=count):
                        self.assertEqual(self.decode(module, count, mask, 7, payload), expected)

    def test_dense_bits_rejects_invalid_inputs_before_output_allocation(self) -> None:
        body = bytes.fromhex("2088418a391f")
        cases = [
            (9, 0x024B, body[:-1], "length"),
            (9, 0x024B, body + b"\x00", "length"),
            (9, 0x024B, body[:-1] + b"\x3f", "padding"),
            (1, 1, b"", "length"),
            (1, 0, b"\x00", "channel_mask"),
            (1, 0x0800, b"\x00", "channel_mask"),
            (9, 0x824B, body, "channel_mask"),
            (1, 0x10000, b"\x00", "channel_mask"),
            (1, -1, b"\x00", "channel_mask"),
            (0, 1, b"", "sample_count"),
            (-1, 1, b"", "sample_count"),
            (65536, 1, b"\x00" * 8192, "sample_count"),
            (32769, 1, b"\x00" * 4097, "4096"),
        ]
        for module in (runner, ws_decoder):
            for count, mask, payload, error in cases:
                with self.subTest(decoder=module.__name__, count=count, mask=mask, error=error):
                    with mock.patch.object(module, "bytearray", side_effect=AssertionError("allocated before validation"), create=True):
                        with self.assertRaisesRegex(ValueError, error):
                            self.decode(module, count, mask, 7, payload)

    def test_dense_bits_accepts_maximum_payload(self) -> None:
        for module in (runner, ws_decoder):
            with self.subTest(decoder=module.__name__):
                self.assertEqual(self.decode(module, 32768, 1, 7, b"\x55" * 4096), b"\x01\x00" * 16384)

    def test_existing_codecs_keep_sample_bytes_and_rejection_policy(self) -> None:
        vectors = [
            (0, 3, 0x0441, b"\x00\x07\x02", b"\x00\x07\x02"),
            (1, 3, 0x0441, b"\x00\x07\x02", b"\x00\x07\x02"),
            (3, 3, 0x07FF, b"\x01\x00\x02\x00\xff\x07\x01\x00", b"\x01\x00\x01\x00\xff\x07"),
            (4, 9, 0x0400, b"\x4d\x01", bytes([1, 0, 1, 1, 0, 0, 1, 0, 1])),
            (5, 16, 0x0400, b"\x55\x02\x00", b"\x01\x00" * 8),
            (6, 9, 0x07FF, b"\x00\x00\xff\x07\xaa\x01", b"\x00\x00\xff\x07" * 4 + b"\xff\x07"),
        ]
        malformed = [
            (1, 1, 1, b"\x00\x00"),
            (3, 1, 1, b"\x00\x00\x00"),
            (3, 1, 1, b"\x00\x02\x00"),
            (4, 9, 1, b"\x00\x80"),
            (4, 8, 3, b"\x00"),
            (5, 9, 1, b"\x80\x02\x00"),
            (6, 9, 1, b"\x00\x01\xaa\x80"),
            (6, 8, 1, b"\x00\x00\x00"),
            (2, 1, 1, b"\x00\x01\x00"),
            (8, 1, 1, b"\x00"),
        ]
        for module in (runner, ws_decoder):
            for codec, count, mask, payload, expected in vectors:
                with self.subTest(decoder=module.__name__, codec=codec):
                    self.assertEqual(self.decode(module, count, mask, codec, payload), expected)
            for codec, count, mask, payload in malformed:
                with self.subTest(decoder=module.__name__, invalid_codec=codec, payload=payload):
                    with self.assertRaises(ValueError):
                        self.decode(module, count, mask, codec, payload)

    def test_dense_bits_stats_use_sample_counts_and_indices(self) -> None:
        stats = runner.StreamStats()
        body = bytes.fromhex("2088418a391f")
        for first_index in (0xFFFFFC, 5):
            frame_payload = first_index.to_bytes(3, "little") + bytes.fromhex("0900074b02") + body
            meta = runner.parse_data_meta(frame_payload)
            runner.observe_sigrok_data_payload(stats, meta, frame_payload, expected_channel_mask=0x024B, sample_bytes=1)
        self.assertEqual(stats.data_decode_error_frames, 0)
        self.assertEqual(stats.channel_mask_mismatch_frames, 0)
        self.assertEqual(stats.compression_frame_counts, {"7": 2})
        self.assertEqual(stats.received_sample_count, 18)
        self.assertEqual(stats.activity_analyzed_samples, 18)
        self.assertEqual(stats.payload_bytes, 12)
        self.assertEqual(stats.sample_index_gaps, 0)
        self.assertEqual(stats.last_sample_index, 13)
        self.assertEqual(stats.sample_value_or, 31)


class LogicAnalyzerHilPerfTests(unittest.TestCase):
    def test_ncm_http_isolated_read_only_downloads(self) -> None:
        args = runner.parse_args(["--matrix", "ncm-http", "--http-base", "http://board:8080", "--dry-run"])
        with mock.patch.object(runner.http.client, "HTTPConnection") as connect, \
             mock.patch.object(runner, "perform_uart_stimulus") as uart:
            plan = runner.run(args)["plan"]["matrices"]
            self.assertEqual([item["name"] for item in plan], ["ncm_http"])
            connect.assert_not_called()
            args.dry_run = False
            conn = connect.return_value
            response = conn.getresponse.return_value
            response.status = 200
            response.getheader.return_value = "gzip"
            body = gzip.compress(b"fixture")
            response.read.return_value = body
            with mock.patch.object(runner.time, "perf_counter", side_effect=[0, 0.5] * 11):
                output = runner.run(args)
            self.assertTrue(output["overall_pass"])
            self.assertEqual(output["results"][0]["median_bytes_per_s"], 2 * len(body))
            self.assertEqual(conn.close.call_count, 11)
            connect.assert_called_with("board", 8080, timeout=args.timeout)
            conn.request.assert_called_with("GET", "/assets/app.js", headers={"Accept-Encoding": "gzip", "Connection": "close"})
            uart.assert_not_called()

    def test_ncm_http_rejects_corrupt_or_changed_body(self) -> None:
        args = runner.parse_args(["--matrix", "ncm-http"])
        body = gzip.compress(b"fixture")
        for invalid in (body[:-1], gzip.compress(b"different")):
            with mock.patch.object(runner.http.client, "HTTPConnection") as connect:
                conn = connect.return_value
                response = conn.getresponse.return_value
                response.status = 200
                response.getheader.return_value = "gzip"
                response.read.side_effect = [body, invalid]
                output = runner.run(args)
                self.assertFalse(output["overall_pass"])
                self.assertIn("error", output["results"][0])
                self.assertEqual(conn.close.call_count, 2)

    @staticmethod
    def ack_payload() -> bytes:
        return bytes([1, 0, 2, 0xE8, 0x03, 0])

    @staticmethod
    def data_payload(
        sample_index: int = 0,
        sample_count: int = 1,
        channel_mask: int = 1,
        compression: int = runner.COMPRESSION_NONE,
        sample_payload: bytes = b"\x01",
    ) -> bytes:
        return bytes([
            sample_index & 0xFF,
            (sample_index >> 8) & 0xFF,
            (sample_index >> 16) & 0xFF,
            sample_count & 0xFF,
            (sample_count >> 8) & 0xFF,
            compression,
            channel_mask & 0xFF,
            (channel_mask >> 8) & 0xFF,
        ]) + sample_payload

    @classmethod
    def restart_probe_frames(cls) -> list[bytes]:
        ack = cls.ack_payload()
        return [
            runner.build_frame(runner.FRAME_HELLO_RESP, b"hello", 1),
            runner.build_frame(runner.FRAME_CAPS_RESP, b"caps", 2),
            runner.build_frame(runner.FRAME_CONFIG_RESP, ack, 200),
            runner.build_frame(runner.FRAME_START_RESP, ack, 201),
            runner.build_frame(runner.FRAME_DATA, cls.data_payload(), 9),
            runner.build_frame(runner.FRAME_STOP_RESP, ack, 202),
        ]

    def test_parse_data_meta_uses_exact_8_byte_layout(self) -> None:
        payload = bytes([0x56, 0x34, 0x12, 0x00, 0x04, 0x01, 0xFF, 0x00]) + b"payload"
        meta = runner.parse_data_meta(payload)
        self.assertEqual(meta.sample_index, 0x123456)
        self.assertEqual(meta.sample_count, 1024)
        self.assertEqual(meta.compression, 1)
        self.assertEqual(meta.channel_mask, runner.MASK_FAST8)

    def test_build_config_payload_carries_trigger_type_and_channel(self) -> None:
        payload = runner.build_config_payload(runner.MODE_FAST8, runner.MASK_SINGLE, 1000, 0, 1024, runner.TRIGGER_RISING, 0)
        self.assertEqual(payload[:5], bytes([runner.MODE_FAST8, runner.TRIGGER_RISING, 0, 1, 0]))
        self.assertEqual(len(payload), 12)

    def test_parse_hello_resp_exposes_config_v2_flag(self) -> None:
        hello = runner.parse_hello_resp(bytes([runner.SIGROK_PROTOCOL_VERSION, runner.SERVER_FLAG_CONFIG_V2, 2, 0x00, 0x40]))
        self.assertEqual(hello["protocol_version"], runner.SIGROK_PROTOCOL_VERSION)
        self.assertEqual(hello["server_flags"], runner.SERVER_FLAG_CONFIG_V2)
        self.assertTrue(hello["supports_config_v2"])
        self.assertFalse(hello["supports_generic_packed_burst"])
        self.assertFalse(hello["expected_high_rate_flags_present"])
        self.assertEqual(hello["max_payload_len"], 0x4000)

    def test_parse_hello_resp_exposes_generic_packed_burst_flag(self) -> None:
        flags = runner.SERVER_FLAG_CONFIG_V2 | runner.SERVER_FLAG_GENERIC_PACKED_BURST
        hello = runner.parse_hello_resp(bytes([runner.SIGROK_PROTOCOL_VERSION, flags, 2, 0x00, 0x40]))
        self.assertEqual(hello["server_flags"], flags)
        self.assertTrue(hello["supports_config_v2"])
        self.assertTrue(hello["supports_generic_packed_burst"])
        self.assertTrue(hello["expected_high_rate_flags_present"])
        self.assertEqual(hello["expected_high_rate_flags"], flags)

    def test_build_config_request_keeps_uint16_on_v1_even_with_v2_support(self) -> None:
        frame_type, payload, encoding = runner.build_config_request(
            runner.MODE_FAST8,
            runner.MASK_SINGLE,
            100000,
            0,
            65535,
            runner.TRIGGER_RISING,
            0,
            True,
        )
        self.assertEqual(frame_type, runner.FRAME_CONFIG_REQ)
        self.assertEqual(encoding, "v1")
        self.assertEqual(payload, bytes([0x01, 0x01, 0x00, 0x01, 0x00, 0xA0, 0x86, 0x01, 0x00, 0x00, 0xFF, 0xFF]))

    def test_build_config_request_preserves_post_zero_sentinel_as_v1(self) -> None:
        frame_type, payload, encoding = runner.build_config_request(
            runner.MODE_WIDE11,
            runner.MASK_WIDE11,
            25000,
            0,
            0,
        )
        self.assertEqual(frame_type, runner.FRAME_CONFIG_REQ)
        self.assertEqual(encoding, "v1")
        self.assertEqual(payload, bytes([0x02, 0x00, 0x00, 0xFF, 0x07, 0xA8, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00]))

    def test_build_config_request_uses_config_v2_for_100000_when_advertised(self) -> None:
        frame_type, payload, encoding = runner.build_config_request(
            runner.MODE_WIDE11,
            runner.MASK_WIDE11,
            100000,
            0,
            100000,
            runner.TRIGGER_EITHER,
            11,
            True,
        )
        self.assertEqual(frame_type, runner.FRAME_CONFIG_V2_REQ)
        self.assertEqual(encoding, "v2")
        self.assertEqual(payload, bytes([0x02, 0x03, 0x0B, 0xFF, 0x07, 0xA0, 0x86, 0x01, 0x00, 0x00, 0x00, 0x00, 0xA0, 0x86, 0x01, 0x00]))

    def test_build_config_request_rejects_large_request_without_v2_flag(self) -> None:
        with self.assertRaisesRegex(ValueError, "require CONFIG_V2"):
            runner.build_config_request(runner.MODE_WIDE11, runner.MASK_WIDE11, 100000, 0, 100000)

    def test_stream_stats_counts_sample_index_gaps(self) -> None:
        stats = runner.StreamStats()
        stats.observe_data(runner.SigrokDataMeta(0, 1024, 1, runner.MASK_FAST8), 1024)
        stats.observe_data(runner.SigrokDataMeta(2048, 1024, 1, runner.MASK_FAST8), 1024)
        self.assertEqual(stats.data_frames, 2)
        self.assertEqual(stats.received_sample_count, 2048)
        self.assertEqual(stats.sample_index_gaps, 1)
        self.assertEqual(stats.first_data_sample_indices, [0, 2048])
        self.assertEqual(stats.first_gap_records, [{"expected": 1024, "actual": 2048}])
        self.assertEqual(stats.payload_bytes, 2048)

    def test_stream_stats_bounds_gap_diagnostics(self) -> None:
        stats = runner.StreamStats()
        for index in range(20):
            stats.observe_data(runner.SigrokDataMeta(index * 2, 1, 1, runner.MASK_FAST8), 1)
        self.assertEqual(stats.sample_index_gaps, 19)
        self.assertEqual(len(stats.first_data_sample_indices), 16)
        self.assertEqual(len(stats.first_gap_records), 16)

    def test_stream_stats_handles_24_bit_sample_index_wrap(self) -> None:
        stats = runner.StreamStats()
        stats.observe_data(runner.SigrokDataMeta(0xFFFF00, 512, 1, runner.MASK_FAST8), 512)
        stats.observe_data(runner.SigrokDataMeta(0x000100, 1024, 1, runner.MASK_FAST8), 1024)
        self.assertEqual(stats.sample_index_gaps, 0)
        self.assertEqual(stats.last_sample_index, 0x0004FF)
        stats.observe_data(runner.SigrokDataMeta(0x000700, 1024, 1, runner.MASK_FAST8), 1024)
        self.assertEqual(stats.sample_index_gaps, 1)

    def test_stream_stats_records_raw_event_details_and_counts_overrun(self) -> None:
        stats = runner.StreamStats()
        stats.observe_event(bytes([1, 0, runner.EVENT_TRIGGERED, 0x10, 0x00, 0x00]))
        stats.observe_event(bytes([1, 0, runner.EVENT_OVERRUN, 0x20, 0x00, 0x00]))
        stats.observe_event(bytes([1, 0, runner.EVENT_ERROR, 0x30, 0x00, 0x00]))

        snapshot = asdict(stats)

        self.assertEqual(stats.triggered_events, 1)
        self.assertEqual(stats.stopped_events, 0)
        self.assertEqual(stats.overrun_events, 1)
        self.assertEqual(stats.error_events, 1)
        self.assertEqual(snapshot["overrun_events"], 1)
        self.assertEqual(snapshot["error_events"], 1)
        self.assertEqual(
            snapshot["event_records"],
            [
                {"type_detail": runner.EVENT_TRIGGERED, "sample_index": 16},
                {"type_detail": runner.EVENT_OVERRUN, "sample_index": 32},
                {"type_detail": runner.EVENT_ERROR, "sample_index": 48},
            ],
        )

    def test_stream_stats_caps_raw_event_records(self) -> None:
        stats = runner.StreamStats()
        for index in range(runner.MAX_STREAM_DIAGNOSTIC_RECORDS + 4):
            stats.observe_event(bytes([1, 0, runner.EVENT_OVERRUN, index, 0x00, 0x00]))

        snapshot = asdict(stats)

        self.assertEqual(stats.overrun_events, runner.MAX_STREAM_DIAGNOSTIC_RECORDS + 4)
        self.assertEqual(len(stats.event_records), runner.MAX_STREAM_DIAGNOSTIC_RECORDS)
        self.assertEqual(len(snapshot["event_records"]), runner.MAX_STREAM_DIAGNOSTIC_RECORDS)
        self.assertEqual(snapshot["event_records"][0], {"type_detail": runner.EVENT_OVERRUN, "sample_index": 0})
        self.assertEqual(snapshot["event_records"][-1], {"type_detail": runner.EVENT_OVERRUN, "sample_index": runner.MAX_STREAM_DIAGNOSTIC_RECORDS - 1})

    def test_stream_stats_records_trigger_event_offset(self) -> None:
        stats = runner.StreamStats()
        stats.observe_event(bytes([1, 0, runner.EVENT_TRIGGERED, 0x10, 0x00, 0x00]))
        stats.observe_data(runner.SigrokDataMeta(0x08, 16, 0, runner.MASK_SINGLE), 16, expected_channel_mask=runner.MASK_SINGLE, sample_bytes=1)
        self.assertEqual(stats.triggered_events, 1)
        self.assertEqual(stats.trigger_sample_index, 0x10)
        self.assertEqual(stats.trigger_sample_offset(), 8)
        self.assertTrue(stats.trigger_sample_offset_valid())

    def test_stream_stats_flags_frame_payload_budget_and_mask_errors(self) -> None:
        stats = runner.StreamStats()
        stats.observe_data(runner.SigrokDataMeta(0, 4, 0, runner.MASK_FAST8), 5, expected_channel_mask=runner.MASK_SINGLE, sample_bytes=1)
        self.assertEqual(stats.payload_over_budget_frames, 1)
        self.assertEqual(stats.channel_mask_mismatch_frames, 1)
        self.assertEqual(stats.first_payload_budget_records, [{"sample_count": 4, "payload_len": 5, "budget": 4}])

    def test_decode_bit_pack_rle_roundtrip_1_and_2_byte_units(self) -> None:
        fast_meta = runner.SigrokDataMeta(0, 8, runner.COMPRESSION_BIT_PACK_RLE, runner.MASK_FAST8)
        fast_payload = bytes([0xFF, 3, 0, 0x00, 2, 0, 0x81, 3, 0])
        self.assertEqual(runner.decode_sigrok_data_payload(fast_meta, fast_payload), b"\xff\xff\xff\x00\x00\x81\x81\x81")

        wide_meta = runner.SigrokDataMeta(0, 5, runner.COMPRESSION_BIT_PACK_RLE, runner.MASK_WIDE11)
        wide_payload = bytes([0x01, 0x08, 3, 0, 0x01, 0x00, 2, 0])
        self.assertEqual(
            runner.decode_sigrok_data_payload(wide_meta, wide_payload),
            bytes([0x01, 0x08, 0x01, 0x08, 0x01, 0x08, 0x01, 0x00, 0x01, 0x00]),
        )

    def test_decode_single_bits_and_dense_rle(self) -> None:
        dense_meta = runner.SigrokDataMeta(0, 10, runner.COMPRESSION_SINGLE_BITS, runner.MASK_SINGLE)
        self.assertEqual(
            runner.decode_sigrok_data_payload(dense_meta, bytes([0x4D, 0x03])),
            bytes([1, 0, 1, 1, 0, 0, 1, 0, 1, 1]),
        )
        rle_meta = runner.SigrokDataMeta(0, 16, runner.COMPRESSION_SINGLE_BITS_RLE, runner.MASK_SINGLE)
        self.assertEqual(
            runner.decode_sigrok_data_payload(rle_meta, bytes([0x55, 0x02, 0x00])),
            bytes([1, 0, 1, 0, 1, 0, 1, 0] * 2),
        )

    def test_decode_single_bits_rejects_invalid_shape_and_tail(self) -> None:
        with self.assertRaises(ValueError):
            runner.decode_sigrok_data_payload(
                runner.SigrokDataMeta(0, 8, runner.COMPRESSION_SINGLE_BITS, runner.MASK_FAST8),
                b"\x00",
            )
        with self.assertRaises(ValueError):
            runner.decode_sigrok_data_payload(
                runner.SigrokDataMeta(0, 9, runner.COMPRESSION_SINGLE_BITS, runner.MASK_SINGLE),
                b"\x00\x80",
            )

    def test_decode_packed_palette2_fast8_and_wide11(self) -> None:
        fast_meta = runner.SigrokDataMeta(
            0,
            16,
            runner.COMPRESSION_PACKED_PALETTE2,
            runner.MASK_FAST8,
        )
        self.assertEqual(
            runner.decode_sigrok_data_payload(fast_meta, bytes([0x00, 0x40, 0xAA, 0xAA])),
            bytes([0x00, 0x40] * 8),
        )
        wide_meta = runner.SigrokDataMeta(
            0,
            16,
            runner.COMPRESSION_PACKED_PALETTE2,
            runner.MASK_WIDE11,
        )
        self.assertEqual(
            runner.decode_sigrok_data_payload(
                wide_meta,
                bytes([0x00, 0x00, 0x40, 0x00, 0xAA, 0xAA]),
            ),
            bytes([0x00, 0x00, 0x40, 0x00] * 8),
        )

    def test_decode_packed_palette2_rejects_invalid_shape_palette_and_tail(self) -> None:
        meta = runner.SigrokDataMeta(
            0,
            9,
            runner.COMPRESSION_PACKED_PALETTE2,
            runner.MASK_FAST8,
        )
        malformed_payloads = [
            bytes([0x00, 0x40, 0x00]),
            bytes([0x00, 0x00, 0x00, 0x00]),
            bytes([0x00, 0x40, 0x00, 0x80]),
        ]
        for payload in malformed_payloads:
            with self.assertRaises(ValueError):
                runner.decode_sigrok_data_payload(meta, payload)

    def test_decode_bit_pack_rle_rejects_malformed_inputs(self) -> None:
        meta = runner.SigrokDataMeta(0, 4, runner.COMPRESSION_BIT_PACK_RLE, runner.MASK_FAST8)
        malformed_payloads = [
            b"\x00\x01",
            b"\x00\x00\x00",
            b"\x00\x05\x00",
            b"\x00\x02\x00",
        ]
        for payload in malformed_payloads:
            with self.assertRaises(ValueError):
                runner.decode_sigrok_data_payload(meta, payload)

    def test_observe_sigrok_data_payload_records_decode_error(self) -> None:
        stats = runner.StreamStats()
        payload = self.data_payload(sample_count=4, compression=runner.COMPRESSION_BIT_PACK_RLE, sample_payload=b"\x00\x00\x00")
        meta = runner.parse_data_meta(payload)
        runner.observe_sigrok_data_payload(stats, meta, payload, expected_channel_mask=runner.MASK_SINGLE, sample_bytes=1)
        self.assertEqual(stats.data_decode_error_frames, 1)
        self.assertEqual(stats.data_frames, 1)

    def test_stream_stats_record_bounded_decoded_activity_and_compression(self) -> None:
        stats = runner.StreamStats()
        first_payload = self.data_payload(
            sample_count=10,
            channel_mask=runner.MASK_FAST8,
            compression=runner.COMPRESSION_BIT_PACK_RLE,
            sample_payload=bytes([0x00, 0x02, 0x00, 0x40, 0x06, 0x00, 0x00, 0x02, 0x00]),
        )
        first_meta = runner.parse_data_meta(first_payload)
        runner.observe_sigrok_data_payload(
            stats,
            first_meta,
            first_payload,
            expected_channel_mask=runner.MASK_FAST8,
            sample_bytes=1,
        )
        second_payload = self.data_payload(
            sample_index=10,
            sample_count=2,
            channel_mask=runner.MASK_FAST8,
            compression=runner.COMPRESSION_BIT_PACK,
            sample_payload=bytes([0x40, 0x00]),
        )
        second_meta = runner.parse_data_meta(second_payload)
        runner.observe_sigrok_data_payload(
            stats,
            second_meta,
            second_payload,
            expected_channel_mask=runner.MASK_FAST8,
            sample_bytes=1,
        )

        self.assertEqual(stats.compression_frame_counts, {"1": 1, "3": 1})
        self.assertEqual(stats.activity_analyzed_samples, 12)
        self.assertEqual(stats.sample_value_or, 0x40)
        self.assertEqual(stats.sample_value_and, 0x00)
        self.assertEqual(stats.sample_value_transitions, 4)

    def test_dry_run_plan_has_all_mandatory_matrices(self) -> None:
        args = runner.parse_args(["--dry-run"])
        plan = runner.build_plan(args)
        names = {matrix["name"] for matrix in plan["matrices"]}
        self.assertIn("sigrok_tcp_bounded_samples", names)
        self.assertIn("sigrok_tcp_continuous_duration", names)
        self.assertIn("sigrok_ws_bounded_samples", names)
        self.assertIn("sigrok_ws_continuous_duration", names)
        self.assertNotIn("http_finite_burst_boundary", names)
        self.assertIn("SINGLE", plan["modes"])
        self.assertIn("FAST8", plan["modes"])
        self.assertIn("WIDE11", plan["modes"])
        self.assertEqual(plan["bounded_triggers"], [{"type": runner.TRIGGER_NONE, "name": "none", "channel": 0}])

    def test_runner_contains_no_http_logic_analyzer_protocol(self) -> None:
        source = RUNNER_PATH.read_text(encoding="utf-8")
        forbidden = [
            "/api/v1/logic-analyzer",
            "HTTP_MAX_TIMEPOINTS",
            "probe_http_logic_analyzer_endpoint",
            "http_capture_case",
            "poll_http_capture",
            "http_finite_burst",
        ]
        for token in forbidden:
            self.assertNotIn(token, source)

    def test_all_matrix_default_is_authoritative_ws_tcp_only(self) -> None:
        args = runner.parse_args([])
        self.assertEqual(args.matrix, ["tcp-bounded", "tcp-continuous", "ws-bounded", "ws-continuous"])

    def test_http_logic_analyzer_cli_options_are_rejected(self) -> None:
        with self.assertRaises(SystemExit):
            runner.parse_args(["--matrix", "http"])
        with self.assertRaises(SystemExit):
            runner.parse_args(["--http-rates-hz", "1000000"])
        with self.assertRaises(SystemExit):
            runner.parse_args(["--http-samples", "512"])

    def test_single_case_uses_fast8_protocol_mode_with_single_bit_mask(self) -> None:
        single = runner.MODE_CASES["SINGLE"]
        self.assertEqual(single.mode_id, runner.MODE_FAST8)
        self.assertEqual(single.mode_id, 1)
        self.assertEqual(single.mask, 0x0001)
        self.assertEqual(single.pins, [10])

    def test_sparse_fast8_case_uses_exact_selected_mask_and_sample_bytes(self) -> None:
        sparse = runner.MODE_CASES["FAST8_SPARSE_GP10_GP13_GP17"]
        self.assertEqual(sparse.mode_id, runner.MODE_FAST8)
        self.assertEqual(sparse.mask, 0x0089)
        self.assertEqual(sparse.pins, [10, 13, 17])
        self.assertEqual(sparse.sample_bytes, 1)
        self.assertEqual(runner.sigrok_expected_sample_bytes(sparse.mask), 1)

    def test_tcp_request_wait_skips_event_before_config_response(self) -> None:
        ack = bytes([1, 0, 2, 0xE8, 0x03, 0])
        sock = FakeSocket([
            runner.build_frame(runner.FRAME_EVENT, bytes([0, 0, 4]), 99),
            runner.build_frame(runner.FRAME_CONFIG_RESP, ack, 200),
        ])
        header, payload, diagnostics = runner.sigrok_send_request_wait_response(sock, runner.FRAME_CONFIG_REQ, b"cfg", 200, runner.FRAME_CONFIG_RESP, 1.0)
        self.assertEqual(header.frame_type, runner.FRAME_CONFIG_RESP)
        self.assertEqual(header.frame_id, 200)
        self.assertEqual(payload, ack)
        self.assertEqual(diagnostics["skipped_events"], 1)
        self.assertEqual(diagnostics["skipped_data_frames"], 0)

    def test_tcp_partial_data_frame_after_deadline_keeps_stop_response_aligned(self) -> None:
        # Given
        data_payload = b"\xff" + b"\x00" * 9
        data_frame = runner.build_frame(runner.FRAME_DATA, data_payload, 41)
        stop_frame = runner.build_frame(runner.FRAME_STOP_RESP, self.ack_payload(), 42)
        chunks = iter([
            data_frame[:runner.SIGROK_HEADER_BYTES],
            data_frame[runner.SIGROK_HEADER_BYTES:runner.SIGROK_HEADER_BYTES + 1],
            data_frame[runner.SIGROK_HEADER_BYTES + 1:],
            stop_frame[:runner.SIGROK_HEADER_BYTES],
            stop_frame[runner.SIGROK_HEADER_BYTES:],
        ])
        sock = FakeSocket([])
        current_time = 0.0

        def monotonic() -> float:
            return current_time

        def recv(byte_count: int) -> bytes:
            nonlocal current_time
            chunk = next(chunks)
            self.assertLessEqual(len(chunk), byte_count)
            if len(chunk) == 1:
                current_time = 1.0
            return chunk

        # When
        with mock.patch.object(runner.time, "monotonic", side_effect=monotonic), mock.patch.object(sock, "recv", side_effect=recv):
            try:
                data_frame = runner.recv_frame(sock, 0.25)
            except TimeoutError:
                data_frame = None
            stop = runner.sigrok_stop(sock, 1.0, 42)

        # Then
        self.assertTrue(stop["received"], stop)
        if data_frame is None:
            self.fail("DATA frame was discarded after its read started")
        header, payload = data_frame
        self.assertEqual(header.frame_type, runner.FRAME_DATA)
        self.assertEqual(payload, data_payload)
        self.assertTrue(stop["sent"], stop)
        self.assertEqual(stop["frame_type"], runner.FRAME_STOP_RESP)

    def test_ws_request_wait_skips_event_before_config_response(self) -> None:
        ack = bytes([1, 0, 2, 0xE8, 0x03, 0])
        ws_conn = FakeWsConnection([
            runner.build_frame(runner.FRAME_EVENT, bytes([0, 0, 4]), 99),
            runner.build_frame(runner.FRAME_CONFIG_RESP, ack, 200),
        ])
        header, payload, diagnostics = runner.ws_send_request_wait_response(ws_conn, FakeWebSocketModule, runner.FRAME_CONFIG_REQ, b"cfg", 200, runner.FRAME_CONFIG_RESP, 1.0)
        self.assertEqual(header.frame_type, runner.FRAME_CONFIG_RESP)
        self.assertEqual(header.frame_id, 200)
        self.assertEqual(payload, ack)
        self.assertEqual(diagnostics["skipped_events"], 1)
        self.assertEqual(diagnostics["skipped_data_frames"], 0)

    def test_strict_start_wait_helper_allows_zero_skips_and_other_frames(self) -> None:
        self.assertIsNone(runner.strict_start_wait_failure_reason({"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 2}))

    def test_strict_start_wait_helper_rejects_data_or_event_before_start(self) -> None:
        data_reason = runner.strict_start_wait_failure_reason({"skipped_data_frames": 1, "skipped_events": 0, "skipped_other_frames": 0})
        self.assertIsNotNone(data_reason)
        self.assertIn("DATA/EVENT arrived before START_RESP", data_reason)
        self.assertIn("skipped_data_frames=1", data_reason)
        self.assertIn("skipped_events=0", data_reason)

        event_reason = runner.strict_start_wait_failure_reason({"skipped_data_frames": 0, "skipped_events": 1, "skipped_other_frames": 3})
        self.assertIsNotNone(event_reason)
        self.assertIn("DATA/EVENT arrived before START_RESP", event_reason)
        self.assertIn("skipped_events=1", event_reason)
        self.assertIn("skipped_other_frames=3", event_reason)

    def test_tcp_capture_case_fails_when_start_wait_skips_data(self) -> None:
        fake_sock = FakeSocket([])
        ack = self.ack_payload()
        start_wait = {"skipped_data_frames": 1, "skipped_events": 0, "skipped_other_frames": 0}
        with mock.patch.object(runner.socket, "create_connection", return_value=fake_sock), \
            mock.patch.object(runner, "sigrok_handshake", return_value={"hello_payload_bytes": 5, "caps_payload_bytes": 4, "hello_wait": {}, "caps_wait": {}}), \
            mock.patch.object(runner, "sigrok_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, start_wait),
            ]):
            result = runner.sigrok_capture_case("host", 5556, "http://board", "SINGLE", 1000, 0, 1024, None, 1.0)
        self.assertFalse(result["pass"])
        self.assertIn("DATA/EVENT arrived before START_RESP", result["reason"])
        self.assertEqual(result["start_wait"], start_wait)

    def test_ws_capture_case_fails_when_start_wait_skips_event(self) -> None:
        fake_ws = FakeWsConnection([])

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                return fake_ws

        ack = self.ack_payload()
        start_wait = {"skipped_data_frames": 0, "skipped_events": 1, "skipped_other_frames": 2}
        with mock.patch.object(runner, "load_websocket_module", return_value=WsModule()), \
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://example"), \
            mock.patch.object(runner, "ws_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_HELLO_RESP, 1, 5), b"hello", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CAPS_RESP, 2, 4), b"caps", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, start_wait),
            ]):
            result = runner.sigrok_ws_capture_case("http://board", "SINGLE", 1000, 0, 1024, None, 1.0)
        self.assertFalse(result["pass"])
        self.assertIn("DATA/EVENT arrived before START_RESP", result["reason"])
        self.assertEqual(result["start_wait"], start_wait)

    def test_tcp_capture_case_records_stream_disconnect_error_details(self) -> None:
        fake_sock = FakeSocket([])
        ack = self.ack_payload()
        with (
            mock.patch.object(runner.socket, "create_connection", return_value=fake_sock),
            mock.patch.object(runner, "sigrok_handshake", return_value={"hello_payload_bytes": 5, "caps_payload_bytes": 4, "hello_wait": {}, "caps_wait": {}}),
            mock.patch.object(runner, "sigrok_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "recv_frame", side_effect=ConnectionError("stream_disconnect_error")),
            mock.patch.object(runner, "sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}),
            mock.patch.object(runner, "sigrok_fresh_restart_probe", return_value={"ok": True}),
            mock.patch.object(runner, "board_health", return_value={"ok": True}),
        ):
            result = runner.sigrok_capture_case("host", 5556, "http://board", "SINGLE", 1000, 0, 1024, None, 1.0)
        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "no DATA frames received")
        self.assertEqual(result["stream_disconnect_error"], {"type": "ConnectionError", "message": "stream_disconnect_error"})
        self.assertEqual(result["stats"]["disconnects"], 1)

    def test_tcp_capture_case_rejects_early_server_overrun_without_stop_req_or_disconnect_wait(self) -> None:
        fake_sock = FakeSocket([])
        ack = self.ack_payload()
        with (
            mock.patch.object(runner.socket, "create_connection", return_value=fake_sock),
            mock.patch.object(runner, "sigrok_handshake", return_value={"hello_payload_bytes": 5, "caps_payload_bytes": 4, "hello_wait": {}, "caps_wait": {}}),
            mock.patch.object(runner, "sigrok_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "recv_frame", side_effect=[
                (runner.SigrokHeader(runner.FRAME_EVENT, 10, 6), bytes([1, 0, runner.EVENT_OVERRUN, 0x00, 0x80, 0x01])),
                AssertionError("should stop after server terminal"),
            ]),
            mock.patch.object(runner, "sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}) as stop_mock,
            mock.patch.object(runner, "sigrok_fresh_restart_probe", return_value={"ok": True}) as restart_probe_mock,
            mock.patch.object(runner, "board_health", return_value={"ok": True}) as board_health_mock,
        ):
            result = runner.sigrok_capture_case("host", 5556, "http://board", "SINGLE", 1000, 0, 0, 1.0, 1.0)
        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "continuous data window duration not met")
        self.assertEqual(result["terminal_reason"], "server_overrun")
        self.assertTrue(result["server_auto_stopped"])
        self.assertFalse(result["client_stop_sent"])
        self.assertFalse(result["client_stopped"])
        self.assertEqual(result["stats"]["overrun_events"], 1)
        self.assertTrue(result["capacity_stop_before_data"])
        self.assertFalse(result["continuous_data_observed"])
        self.assertNotIn("stream_disconnect_error", result)
        stop_mock.assert_not_called()
        restart_probe_mock.assert_called_once()
        board_health_mock.assert_called_once_with("http://board", 1.0)

    def test_ws_capture_case_records_stream_disconnect_error_details(self) -> None:
        fake_ws = FakeWsConnection([])

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                return fake_ws

        ack = self.ack_payload()
        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule()),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://example"),
            mock.patch.object(runner, "ws_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_HELLO_RESP, 1, 5), b"hello", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CAPS_RESP, 2, 4), b"caps", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "ws_recv_frame", side_effect=RuntimeError("stream_disconnect_error")),
            mock.patch.object(runner, "ws_sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}),
            mock.patch.object(runner, "ws_sigrok_fresh_restart_probe", return_value={"ok": True}),
            mock.patch.object(runner, "board_health", return_value={"ok": True}),
        ):
            result = runner.sigrok_ws_capture_case("http://board", "SINGLE", 1000, 0, 1024, None, 1.0)
        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "no DATA frames received")
        self.assertEqual(result["stream_disconnect_error"], {"type": "RuntimeError", "message": "stream_disconnect_error"})
        self.assertEqual(result["stats"]["disconnects"], 1)

    def test_ws_capture_case_rejects_early_server_overrun_without_stop_req_or_disconnect_wait(self) -> None:
        fake_ws = FakeWsConnection([])

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                return fake_ws

        ack = self.ack_payload()
        data_payload = self.data_payload(sample_index=0, sample_count=1, sample_payload=b"\x01")
        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule()),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://example"),
            mock.patch.object(runner, "ws_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_HELLO_RESP, 1, 5), b"hello", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CAPS_RESP, 2, 4), b"caps", {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "ws_recv_frame", side_effect=[
                (runner.SigrokHeader(runner.FRAME_DATA, 9, len(data_payload)), data_payload),
                (runner.SigrokHeader(runner.FRAME_EVENT, 10, 6), bytes([1, 0, runner.EVENT_OVERRUN, 0x00, 0x80, 0x01])),
                AssertionError("should stop after server terminal"),
            ]),
            mock.patch.object(runner, "ws_sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}) as stop_mock,
            mock.patch.object(runner, "ws_sigrok_fresh_restart_probe", return_value={"ok": True}) as restart_probe_mock,
            mock.patch.object(runner, "board_health", return_value={"ok": True}) as board_health_mock,
        ):
            result = runner.sigrok_ws_capture_case("http://board", "SINGLE", 1000, 0, 0, 1.0, 1.0)
        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "continuous data window duration not met")
        self.assertEqual(result["terminal_reason"], "server_overrun")
        self.assertTrue(result["server_auto_stopped"])
        self.assertFalse(result["client_stop_sent"])
        self.assertFalse(result["client_stopped"])
        self.assertEqual(result["stats"]["overrun_events"], 1)
        self.assertFalse(result["capacity_stop_before_data"])
        self.assertTrue(result["continuous_data_observed"])
        self.assertNotIn("stream_disconnect_error", result)
        stop_mock.assert_not_called()
        restart_probe_mock.assert_called_once()
        board_health_mock.assert_called_once_with("http://board", 1.0)

    def test_tcp_fresh_restart_probe_fails_when_start_wait_skips_data(self) -> None:
        ack = self.ack_payload()
        frames = [
            runner.build_frame(runner.FRAME_HELLO_RESP, b"hello", 1),
            runner.build_frame(runner.FRAME_CAPS_RESP, b"caps", 2),
            runner.build_frame(runner.FRAME_CONFIG_RESP, ack, 200),
            runner.build_frame(runner.FRAME_DATA, self.data_payload(), 9),
            runner.build_frame(runner.FRAME_START_RESP, ack, 201),
        ]
        fake_sock = FakeSocket(frames)
        with mock.patch.object(runner.socket, "create_connection", return_value=fake_sock):
            result = runner.sigrok_fresh_restart_probe("host", 5556, runner.MODE_FAST8, runner.MASK_SINGLE, 1000, 1.0)
        self.assertFalse(result["ok"])
        self.assertIn("DATA/EVENT arrived before START_RESP", result["reason"])
        self.assertEqual(result["start_wait"]["skipped_data_frames"], 1)

    def test_ws_fresh_restart_probe_fails_when_start_wait_skips_event(self) -> None:
        ack = self.ack_payload()
        fake_ws = FakeWsConnection([
            runner.build_frame(runner.FRAME_HELLO_RESP, b"hello", 1),
            runner.build_frame(runner.FRAME_CAPS_RESP, b"caps", 2),
            runner.build_frame(runner.FRAME_CONFIG_RESP, ack, 200),
            runner.build_frame(runner.FRAME_EVENT, bytes([0, 0, 4]), 99),
            runner.build_frame(runner.FRAME_START_RESP, ack, 201),
        ])

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                return fake_ws

        with mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://fresh-session"), \
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule()):
            result = runner.ws_sigrok_fresh_restart_probe("http://board", WsModule(), runner.MODE_FAST8, runner.MASK_SINGLE, 1000, 1.0)
        self.assertFalse(result["ok"])
        self.assertIn("DATA/EVENT arrived before START_RESP", result["reason"])
        self.assertEqual(result["start_wait"]["skipped_events"], 1)

    def test_ws_recv_frame_returns_coalesced_inner_frames_successively(self) -> None:
        first = runner.build_frame(runner.FRAME_DATA, self.data_payload(sample_index=0), 10)
        second = runner.build_frame(runner.FRAME_DATA, self.data_payload(sample_index=1), 11)
        ws_conn = FakeWsConnection([first + second])

        first_header, first_payload = runner.ws_recv_frame(ws_conn, 1.0)
        second_header, second_payload = runner.ws_recv_frame(ws_conn, 1.0)

        self.assertEqual(first_header.frame_type, runner.FRAME_DATA)
        self.assertEqual(first_header.frame_id, 10)
        self.assertEqual(first_payload, self.data_payload(sample_index=0))
        self.assertEqual(second_header.frame_type, runner.FRAME_DATA)
        self.assertEqual(second_header.frame_id, 11)
        self.assertEqual(second_payload, self.data_payload(sample_index=1))
        self.assertEqual(ws_conn.recv_calls, 1)

    def test_ws_recv_frame_returns_coalesced_compressed_data_frames(self) -> None:
        compressed_first = self.data_payload(
            sample_index=0,
            sample_count=8,
            channel_mask=runner.MASK_FAST8,
            compression=runner.COMPRESSION_BIT_PACK_RLE,
            sample_payload=bytes([0x00, 8, 0]),
        )
        compressed_second = self.data_payload(
            sample_index=8,
            sample_count=8,
            channel_mask=runner.MASK_FAST8,
            compression=runner.COMPRESSION_BIT_PACK_RLE,
            sample_payload=bytes([0xFF, 8, 0]),
        )
        first = runner.build_frame(runner.FRAME_DATA, compressed_first, 10)
        second = runner.build_frame(runner.FRAME_DATA, compressed_second, 11)
        ws_conn = FakeWsConnection([first + second])

        stats = runner.StreamStats()
        first_header, first_payload = runner.ws_recv_frame(ws_conn, 1.0)
        first_meta = runner.parse_data_meta(first_payload)
        runner.observe_sigrok_data_payload(stats, first_meta, first_payload, expected_channel_mask=runner.MASK_FAST8, sample_bytes=1)
        second_header, second_payload = runner.ws_recv_frame(ws_conn, 1.0)
        second_meta = runner.parse_data_meta(second_payload)
        runner.observe_sigrok_data_payload(stats, second_meta, second_payload, expected_channel_mask=runner.MASK_FAST8, sample_bytes=1)

        self.assertEqual(first_header.frame_id, 10)
        self.assertEqual(second_header.frame_id, 11)
        self.assertEqual(stats.data_decode_error_frames, 0)
        self.assertEqual(stats.received_sample_count, 16)
        self.assertEqual(stats.sample_index_gaps, 0)
        self.assertEqual(ws_conn.recv_calls, 1)

    def test_tcp_fresh_restart_probe_opens_new_socket(self) -> None:
        fake_sock = FakeSocket(self.restart_probe_frames())
        with mock.patch.object(runner.socket, "create_connection", return_value=fake_sock) as create_connection:
            result = runner.sigrok_fresh_restart_probe("host", 5556, runner.MODE_FAST8, runner.MASK_SINGLE, 1000, 1.0)
        self.assertTrue(result["ok"], result.get("reason"))
        self.assertTrue(result["fresh_connection"])
        self.assertTrue(fake_sock.closed)
        create_connection.assert_called_once_with(("host", 5556), timeout=1.0)

    def test_ws_fresh_restart_probe_creates_new_live_session(self) -> None:
        fake_ws = FakeWsConnection(self.restart_probe_frames())
        created_urls: list[str] = []

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                created_urls.append(url)
                return fake_ws

        with mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://fresh-session") as create_session:
            result = runner.ws_sigrok_fresh_restart_probe("http://board", WsModule, runner.MODE_FAST8, runner.MASK_SINGLE, 1000, 1.0)
        self.assertTrue(result["ok"], result.get("reason"))
        self.assertTrue(result["fresh_session"])
        self.assertEqual(created_urls, ["ws://fresh-session"])
        self.assertTrue(fake_ws.closed)
        create_session.assert_called_once_with("http://board", 1.0)

    def test_ws_matrix_plan_cases_can_be_selected(self) -> None:
        args = runner.parse_args(["--dry-run", "--matrix", "ws-bounded", "--matrix", "ws-continuous", "--modes", "FAST8", "--tcp-rates-khz", "1000", "--tcp-post-samples", "1024"])
        plan = runner.build_plan(args)
        names = [matrix["name"] for matrix in plan["matrices"]]
        self.assertEqual(names, ["sigrok_ws_bounded_samples", "sigrok_ws_continuous_duration"])

    def test_high_rate_packed_burst_plan_includes_required_ws_tcp_cases(self) -> None:
        args = runner.parse_args(["--dry-run", "--matrix", "high-rate-packed-burst"])
        plan = runner.build_plan(args)
        self.assertEqual(args.matrix, ["high-rate-packed-burst"])
        self.assertEqual(plan["high_rate_capability_flags"]["required_mask"], runner.SERVER_EXPECTED_HIGH_RATE_FLAGS)
        matrix = plan["matrices"][0]
        self.assertEqual(matrix["name"], "sigrok_high_rate_packed_burst")
        cases = matrix["cases"]
        transports = {case["transport"] for case in cases}
        self.assertEqual(transports, {"tcp", "websocket"})
        self.assertEqual(sum(1 for case in cases if case.get("case_kind") == "hello_flags"), 2)

        single_bounded = [case for case in cases if case.get("mode") == "SINGLE" and case.get("sigrok_post_samples") in (513, 65535, 65536, 100000)]
        self.assertTrue(any(case["transport"] == "tcp" and case["requested_samplerate_khz"] == 100000 and case["sigrok_post_samples"] == 513 and case["trigger"]["type"] == runner.TRIGGER_NONE for case in single_bounded))
        self.assertTrue(any(case["transport"] == "websocket" and case["requested_samplerate_khz"] == 125000 and case["sigrok_post_samples"] == 100000 and case["trigger"]["type"] == runner.TRIGGER_EITHER for case in single_bounded))

        sparse = next(case for case in cases if case.get("mode") == "FAST8_SPARSE_GP10_GP13_GP17")
        self.assertEqual(sparse["channel_mask"], 0x0089)
        self.assertEqual(sparse["mapping_bits"], {"GP10": 0, "GP13": 3, "GP17": 7})
        self.assertIn("expected-low", sparse["physical_stimulus_scope"])

        wide_reject = next(case for case in cases if case.get("mode") == "WIDE11" and case.get("requested_samplerate_khz") == 125000)
        self.assertTrue(wide_reject["expect_rejection"])
        capacity = next(case for case in cases if case.get("capture_semantics") == "continuous_until_capacity_exact_data_then_normal_stopped")
        self.assertEqual(capacity["sigrok_post_samples"], 0)
        self.assertEqual(capacity["target_data_samples"], 100000)
        manual = next(case for case in cases if case.get("capture_semantics") == "manual_stop_lower_rate_distinguished_from_capacity_stop")
        self.assertEqual(manual["manual_stop_after_s"], 0.25)

    def test_high_rate_packed_burst_does_not_change_all_default(self) -> None:
        args = runner.parse_args([])
        self.assertNotIn("high-rate-packed-burst", args.matrix)

    def test_bounded_trigger_plan_adds_trigger_dimension_without_continuous_trigger(self) -> None:
        args = runner.parse_args([
            "--dry-run",
            "--matrix",
            "ws-bounded",
            "--matrix",
            "ws-continuous",
            "--modes",
            "SINGLE",
            "--tcp-rates-khz",
            "1000",
            "--tcp-post-samples",
            "1024",
            "--continuous-durations-s",
            "5",
            "--trigger-types",
            "rising,falling",
            "--trigger-channel",
            "0",
        ])
        plan = runner.build_plan(args)
        bounded = next(matrix for matrix in plan["matrices"] if matrix["name"] == "sigrok_ws_bounded_samples")
        continuous = next(matrix for matrix in plan["matrices"] if matrix["name"] == "sigrok_ws_continuous_duration")
        self.assertEqual(len(bounded["cases"]), 2)
        self.assertEqual({case[4] for case in bounded["cases"]}, {runner.TRIGGER_RISING, runner.TRIGGER_FALLING})
        self.assertEqual(continuous["cases"], [("SINGLE", 1000, 5.0)])
        self.assertIn("TRIGGER_NONE", plan["continuous_trigger_note"])

    def test_uart_stimulus_requires_exact_device(self) -> None:
        args = argparse.Namespace(uart_stimulus="x", uart_device="/dev/ttyACM0", uart_baud=115200, timeout=5)
        with self.assertRaises(ValueError):
            runner.perform_uart_stimulus(args)

    def test_uart_stimulus_retries_transient_ebusy_then_succeeds(self) -> None:
        args = argparse.Namespace(uart_stimulus="UU", uart_device="/dev/ttyACM1", uart_baud=115200, timeout=5)
        created: list[object] = []

        class FakeSerial:
            calls = 0

            def __init__(self, **kwargs: object) -> None:
                type(self).calls += 1
                self.kwargs = kwargs
                self.closed = False
                self.payload = b""
                self.flushed = False
                created.append(self)
                if type(self).calls <= 2:
                    raise OSError(errno.EBUSY, "Device or resource busy")

            def __enter__(self) -> "FakeSerial":
                return self

            def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
                self.closed = True

            def write(self, payload: bytes) -> int:
                self.payload = payload
                return len(payload)

            def flush(self) -> None:
                self.flushed = True

        fake_serial_module = types.SimpleNamespace(Serial=FakeSerial, EIGHTBITS=8, PARITY_NONE="N", STOPBITS_ONE=1)
        with (
            mock.patch.object(runner.importlib, "import_module", return_value=fake_serial_module),
            mock.patch.object(runner.time, "sleep") as sleep,
        ):
            result = runner.perform_uart_stimulus(args)

        self.assertEqual(FakeSerial.calls, 3)
        self.assertEqual(result["attempts"], 3)
        self.assertEqual(result["bytes_written"], 2)
        successful_serial = cast(FakeSerial, created[-1])
        self.assertEqual(successful_serial.kwargs["port"], "/dev/ttyACM1")
        self.assertEqual(successful_serial.payload, b"UU")
        self.assertTrue(successful_serial.flushed)
        self.assertTrue(successful_serial.closed)
        self.assertEqual(sleep.call_count, 2)

    def test_uart_stimulus_non_ebusy_serial_error_fails_immediately(self) -> None:
        args = argparse.Namespace(uart_stimulus="UU", uart_device="/dev/ttyACM1", uart_baud=115200, timeout=5)

        class FakeSerial:
            calls = 0

            def __init__(self, **kwargs: object) -> None:
                type(self).calls += 1
                raise OSError(errno.EACCES, "Permission denied")

        fake_serial_module = types.SimpleNamespace(Serial=FakeSerial, EIGHTBITS=8, PARITY_NONE="N", STOPBITS_ONE=1)
        with (
            mock.patch.object(runner.importlib, "import_module", return_value=fake_serial_module),
            mock.patch.object(runner.time, "sleep") as sleep,
            self.assertRaises(OSError) as raised,
        ):
            runner.perform_uart_stimulus(args)

        self.assertEqual(raised.exception.errno, errno.EACCES)
        self.assertEqual(FakeSerial.calls, 1)
        sleep.assert_not_called()

    def test_uart_ebusy_detection_accepts_errno_and_message_without_pyserial_internals(self) -> None:
        self.assertTrue(runner.exception_matches_ebusy(OSError(errno.EBUSY, "Device or resource busy")))
        self.assertTrue(runner.exception_matches_ebusy(Exception("could not open port: [Errno 16] Device or resource busy")))
        self.assertFalse(runner.exception_matches_ebusy(OSError(errno.EACCES, "Permission denied")))

    def test_sigrok_pass_criteria_require_no_gaps_stop_restart_and_health(self) -> None:
        stats = runner.StreamStats(data_frames=2, received_sample_count=2048, payload_bytes=2048)
        stop = {"received": True, "frame_type": runner.FRAME_STOP_RESP}
        restart = {"ok": True}
        health = {"ok": True}
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=True,
            trigger_required=False,
            stats=stats,
            requested_samples=2048,
            requested_duration_s=None,
            stream_elapsed_s=1.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
        )
        self.assertTrue(passed, reason)
        stats.sample_index_gaps = 1
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=True,
            trigger_required=False,
            stats=stats,
            requested_samples=2048,
            requested_duration_s=None,
            stream_elapsed_s=1.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "sample_index gaps detected")

    def test_sigrok_pass_accepts_continuous_overrun_at_duration_threshold_when_clean_and_restart_ok(self) -> None:
        stats = runner.StreamStats(data_frames=2, received_sample_count=413696, payload_bytes=413696, overrun_events=1)
        stop = {"received": False, "sent": False, "reason": "server terminal"}
        restart = {"ok": True}
        health = {"ok": True}
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=1.0,
            stream_elapsed_s=0.95,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            terminal_reason="server_overrun",
            actual_rate_khz=400,
        )
        self.assertTrue(passed, reason)

    def test_sigrok_pass_rejects_continuous_overrun_before_duration_window(self) -> None:
        stats = runner.StreamStats(overrun_events=1)
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=5.0,
            stream_elapsed_s=0.001,
            stop_response={"received": False, "sent": False, "reason": "server terminal"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            terminal_reason="server_overrun",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "continuous data window duration not met")

    def test_sigrok_pass_rejects_continuous_stopped_before_duration_window(self) -> None:
        stats = runner.StreamStats(data_frames=1, received_sample_count=1, payload_bytes=1, stopped_events=1)
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=5.0,
            stream_elapsed_s=0.001,
            stop_response={"received": False, "sent": False, "reason": "server terminal"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            terminal_reason="server_stopped",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "continuous data window duration not met")

    def test_sigrok_pass_rejects_bounded_overrun_before_requested_samples(self) -> None:
        stats = runner.StreamStats(data_frames=2, received_sample_count=95072, payload_bytes=95072, overrun_events=1)
        stop = {"received": False, "sent": False, "reason": "server terminal"}
        restart = {"ok": True}
        health = {"ok": True}
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=True,
            trigger_required=False,
            stats=stats,
            requested_samples=100000,
            requested_duration_s=None,
            stream_elapsed_s=1.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            terminal_reason="server_overrun",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "requested pre+post sample count not met")

    def test_sigrok_pass_rejects_server_error_terminal(self) -> None:
        stats = runner.StreamStats(data_frames=1, received_sample_count=1024, payload_bytes=1024, error_events=1)
        stop = {"received": False, "sent": False, "reason": "server terminal"}
        restart = {"ok": True}
        health = {"ok": True}
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=1.0,
            stream_elapsed_s=0.1,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            terminal_reason="server_error",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "server terminal error received")

    def test_high_rate_pass_criteria_require_exact_samples_stopped_restart_health_and_flags(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="tcp",
            mode_name="SINGLE",
            samplerate_khz=100000,
            pre_samples=0,
            post_samples=100000,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="high_rate_bounded_capture",
        )
        descriptor["handshake"] = {"hello": {"expected_high_rate_flags_present": True}}
        stats = runner.StreamStats(data_frames=98, received_sample_count=100000, payload_bytes=100000, stopped_events=1)
        stop = {"received": False, "sent": False, "reason": "not sent"}
        restart = {"ok": True}
        health = {"ok": True, "arena_telemetry": {"memory_available": True}}
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            rejected=False,
            rejection_error=None,
        )
        self.assertTrue(passed, reason)

        stats.received_sample_count = 99999
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            rejected=False,
            rejection_error=None,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "exact DATA sample count mismatch")

    def test_high_rate_pass_criteria_distinguish_manual_stop_from_auto_stop(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="websocket",
            mode_name="SINGLE",
            samplerate_khz=1000,
            pre_samples=0,
            post_samples=0,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="manual_stop_lower_rate_distinguished_from_capacity_stop",
            manual_stop_after_s=0.25,
        )
        descriptor["handshake"] = {"hello": {"expected_high_rate_flags_present": True}}
        stats = runner.StreamStats(data_frames=1, received_sample_count=1024, payload_bytes=1024, stopped_events=0)
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
        )
        self.assertTrue(passed, reason)

        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": False, "sent": False},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "manual STOP_REQ was not sent")

    def test_high_rate_rejection_case_passes_only_on_rejection(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="tcp",
            mode_name="WIDE11",
            samplerate_khz=125000,
            pre_samples=0,
            post_samples=100000,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="wide11_125mhz_rejection",
            expect_rejection=True,
        )
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=runner.StreamStats(),
            stop_response={},
            immediate_restart={},
            board_health_after={"ok": False},
            rejected=True,
            rejection_error={"error_code": 1, "detail": 2},
        )
        self.assertTrue(passed, reason)
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=runner.StreamStats(),
            stop_response={},
            immediate_restart={},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "expected rejection did not occur")

    def test_high_rate_evaluate_accepts_manual_stop_server_overrun_as_capacity_stop(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="tcp",
            mode_name="SINGLE",
            samplerate_khz=1000,
            pre_samples=0,
            post_samples=0,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="manual_stop_lower_rate_distinguished_from_capacity_stop",
            manual_stop_after_s=0.25,
        )
        descriptor["handshake"] = {"hello": {"expected_high_rate_flags_present": True}}
        stats = runner.StreamStats(data_frames=90, received_sample_count=91104, payload_bytes=91104, overrun_events=1)
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": False, "sent": False, "reason": "server terminal before manual STOP_REQ"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
            terminal_reason="server_overrun",
        )
        self.assertTrue(passed, reason)

        stats.sample_index_gaps = 1
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": False, "sent": False, "reason": "server terminal before manual STOP_REQ"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
            terminal_reason="server_overrun",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "sample_index gaps detected")

    def test_high_rate_evaluate_rejects_bounded_overrun_before_exact_samples(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="tcp",
            mode_name="SINGLE",
            samplerate_khz=100000,
            pre_samples=0,
            post_samples=100000,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="high_rate_bounded_capture",
        )
        descriptor["handshake"] = {"hello": {"expected_high_rate_flags_present": True}}
        stats = runner.StreamStats(data_frames=90, received_sample_count=91104, payload_bytes=91104, overrun_events=1)
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": False, "sent": False, "reason": "not sent"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
            terminal_reason="server_overrun",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "server overrun before bounded capture completion")

    def test_high_rate_evaluate_rejects_server_error_terminal(self) -> None:
        descriptor = runner.high_rate_case_descriptor(
            transport="websocket",
            mode_name="SINGLE",
            samplerate_khz=1000,
            pre_samples=0,
            post_samples=0,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="manual_stop_lower_rate_distinguished_from_capacity_stop",
            manual_stop_after_s=0.25,
        )
        descriptor["handshake"] = {"hello": {"expected_high_rate_flags_present": True}}
        stats = runner.StreamStats(data_frames=10, received_sample_count=10240, payload_bytes=10240, error_events=1)
        passed, reason = runner.high_rate_evaluate_result(
            descriptor=descriptor,
            stats=stats,
            stop_response={"received": False, "sent": False, "reason": "server terminal before manual STOP_REQ"},
            immediate_restart={"ok": True},
            board_health_after={"ok": True},
            rejected=False,
            rejection_error=None,
            terminal_reason="server_error",
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "server terminal error received")

    def test_high_rate_tcp_manual_stop_case_stops_on_server_overrun_without_disconnect(self) -> None:
        fake_sock = FakeSocket([])
        ack = self.ack_payload()
        data_payload = self.data_payload(sample_index=0, sample_count=1, sample_payload=b"\x01")
        args = argparse.Namespace(tcp_host="host", tcp_port=5556, http_base="http://board", timeout=1.0, uart_stimulus=None)
        descriptor = runner.high_rate_case_descriptor(
            transport="tcp",
            mode_name="SINGLE",
            samplerate_khz=1000,
            pre_samples=0,
            post_samples=0,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="manual_stop_lower_rate_distinguished_from_capacity_stop",
            manual_stop_after_s=30.0,
        )
        with (
            mock.patch.object(runner.socket, "create_connection", return_value=fake_sock),
            mock.patch.object(runner, "sigrok_handshake", return_value={"hello": {"expected_high_rate_flags_present": True, "supports_config_v2": True}, "hello_payload_bytes": 5, "caps_payload_bytes": 4, "hello_wait": {}, "caps_wait": {}}),
            mock.patch.object(runner, "sigrok_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "recv_frame", side_effect=[
                (runner.SigrokHeader(runner.FRAME_DATA, 9, len(data_payload)), data_payload),
                (runner.SigrokHeader(runner.FRAME_EVENT, 10, 6), bytes([1, 0, runner.EVENT_OVERRUN, 0x00, 0x80, 0x01])),
                ConnectionError("peer idle close after overrun"),
            ]),
            mock.patch.object(runner, "sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}) as stop_mock,
            mock.patch.object(runner, "sigrok_fresh_restart_probe", return_value={"ok": True}),
            mock.patch.object(runner, "board_health", return_value={"ok": True}),
        ):
            result = runner.sigrok_high_rate_packed_burst_capture_case(args, descriptor)
        self.assertTrue(result["pass"], result["reason"])
        self.assertEqual(result["terminal_reason"], "server_overrun")
        self.assertTrue(result["server_auto_stopped"])
        self.assertFalse(result["client_stop_sent"])
        self.assertFalse(result["client_stopped"])
        self.assertEqual(result["stats"]["overrun_events"], 1)
        self.assertEqual(result["stats"]["disconnects"], 0)
        self.assertNotIn("stream_disconnect_error", result)
        stop_mock.assert_not_called()

    def test_high_rate_ws_manual_stop_case_stops_on_server_overrun_without_disconnect(self) -> None:
        fake_ws = FakeWsConnection([])

        class WsModule:
            ABNF = FakeWebSocketModule.ABNF

            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeWsConnection:
                return fake_ws

        ack = self.ack_payload()
        hello_payload = bytes([1, runner.SERVER_EXPECTED_HIGH_RATE_FLAGS, 2, 0x00, 0x40])
        caps_payload = b"caps"
        data_payload = self.data_payload(sample_index=0, sample_count=1, sample_payload=b"\x01")
        args = argparse.Namespace(tcp_host="host", tcp_port=5556, http_base="http://board", timeout=1.0, uart_stimulus=None)
        descriptor = runner.high_rate_case_descriptor(
            transport="websocket",
            mode_name="SINGLE",
            samplerate_khz=1000,
            pre_samples=0,
            post_samples=0,
            trigger_type=runner.TRIGGER_NONE,
            trigger_channel=0,
            semantics="manual_stop_lower_rate_distinguished_from_capacity_stop",
            manual_stop_after_s=30.0,
        )
        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule()),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://example"),
            mock.patch.object(runner, "ws_send_request_wait_response", side_effect=[
                (runner.SigrokHeader(runner.FRAME_HELLO_RESP, 1, len(hello_payload)), hello_payload, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CAPS_RESP, 2, len(caps_payload)), caps_payload, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
                (runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}),
            ]),
            mock.patch.object(runner, "ws_recv_frame", side_effect=[
                (runner.SigrokHeader(runner.FRAME_DATA, 9, len(data_payload)), data_payload),
                (runner.SigrokHeader(runner.FRAME_EVENT, 10, 6), bytes([1, 0, runner.EVENT_OVERRUN, 0x00, 0x80, 0x01])),
                ConnectionError("peer idle close after overrun"),
            ]),
            mock.patch.object(runner, "ws_sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}) as stop_mock,
            mock.patch.object(runner, "ws_sigrok_fresh_restart_probe", return_value={"ok": True}),
            mock.patch.object(runner, "board_health", return_value={"ok": True}),
        ):
            result = runner.sigrok_high_rate_packed_burst_capture_case(args, descriptor)
        self.assertTrue(result["pass"], result["reason"])
        self.assertEqual(result["terminal_reason"], "server_overrun")
        self.assertTrue(result["server_auto_stopped"])
        self.assertFalse(result["client_stop_sent"])
        self.assertFalse(result["client_stopped"])
        self.assertEqual(result["stats"]["overrun_events"], 1)
        self.assertEqual(result["stats"]["disconnects"], 0)
        self.assertNotIn("stream_disconnect_error", result)
        stop_mock.assert_not_called()

    def test_positive_trigger_pass_criteria_require_trigger_event_and_valid_offset(self) -> None:
        stats = runner.StreamStats(data_frames=1, received_sample_count=16, payload_bytes=16, first_sample_index=8, trigger_sample_index=16, triggered_events=1)
        stop = {"received": True, "frame_type": runner.FRAME_STOP_RESP}
        restart = {"ok": True}
        health = {"ok": True}
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=True,
            trigger_required=True,
            stats=stats,
            requested_samples=16,
            requested_duration_s=None,
            stream_elapsed_s=1.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
        )
        self.assertTrue(passed, reason)
        stats.triggered_events = 0
        stats.trigger_sample_index = None
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=True,
            trigger_required=True,
            stats=stats,
            requested_samples=16,
            requested_duration_s=None,
            stream_elapsed_s=1.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "trigger event not received")

    def test_continuous_pass_requires_samples_matching_negotiated_rate(self) -> None:
        stop = {"received": True, "frame_type": runner.FRAME_STOP_RESP}
        restart = {"ok": True}
        health = {"ok": True}
        stats = runner.StreamStats(data_frames=1, received_sample_count=80_000_000)
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=5.0,
            stream_elapsed_s=5.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            actual_rate_khz=25_000,
        )
        self.assertFalse(passed)
        self.assertEqual(reason, "continuous sample count below negotiated rate")
        stats.received_sample_count = 118_750_000
        passed, reason = runner.evaluate_sigrok_pass(
            bounded=False,
            trigger_required=False,
            stats=stats,
            requested_samples=None,
            requested_duration_s=5.0,
            stream_elapsed_s=5.0,
            stop_response=stop,
            immediate_restart=restart,
            board_health_after=health,
            actual_rate_khz=25_000,
        )
        self.assertTrue(passed, reason)

    def test_sigrok_result_field_names_do_not_claim_auto_stop_for_client_stop(self) -> None:
        stop = {"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}
        stats = runner.StreamStats(data_frames=1, received_sample_count=1024)
        requested_met = stats.received_sample_count >= 1024
        result = {
            "bounded_target_met_before_stop": requested_met,
            "client_stop_sent": bool(stop.get("sent")),
            "client_stopped": bool(stop.get("received")) and stop.get("frame_type") == runner.FRAME_STOP_RESP,
            "server_auto_stopped": stats.stopped_events > 0 and not bool(stop.get("sent")),
        }
        self.assertTrue(result["bounded_target_met_before_stop"])
        self.assertTrue(result["client_stop_sent"])
        self.assertTrue(result["client_stopped"])
        self.assertFalse(result["server_auto_stopped"])

    def test_ws_dependency_error_is_clear(self) -> None:
        with mock.patch.object(runner.importlib, "import_module", side_effect=ImportError("missing")):
            result = runner.sigrok_ws_capture_case("http://board", "FAST8", 1000, 0, 1024, None, 5.0)
        self.assertFalse(result["pass"])
        self.assertTrue(result["dependency_error"])
        self.assertIn("websocket-client", result["reason"])

    def test_stream_rates_use_stream_elapsed_window(self) -> None:
        stats = runner.StreamStats(data_frames=1, received_sample_count=1000, payload_bytes=2000)
        rates = stats.rates(2.0)
        self.assertEqual(rates["effective_receive_samples_per_s"], 500.0)
        self.assertEqual(rates["effective_receive_bytes_per_s"], 1000.0)

    def test_wide11_mapping_validator_accepts_independent_gp10_gp11_gp18_pattern(self) -> None:
        pattern = list(runner.WIDE11_MAPPING_DEFAULT_PATTERN_NIBBLES)
        hold = 4
        sample_count = len(pattern) * hold * 3
        samples = [runner.wide11_mapping_expected_sample(pattern, hold, index) for index in range(sample_count)]
        payload = b"".join(sample.to_bytes(2, "little") for sample in samples)

        result = runner.validate_wide11_mapping_payload(
            payload,
            pattern_nibbles=pattern,
            hold_samples=hold,
            check_samples=sample_count,
        )

        self.assertTrue(result["pass"], result)
        self.assertEqual(set(result["bit_values"]), {"0", "1", "8"})
        self.assertEqual(set(result["bit_transitions"]), {"0", "1", "8"})
        for bit in ("0", "1", "8"):
            self.assertEqual(result["bit_values"][bit], [0, 1])
            self.assertGreater(result["bit_transitions"][bit], 0)
        self.assertEqual(result["unverified_bits"], [2, 3, 4, 5, 6, 7, 9, 10])
        self.assertFalse(result["read_only_taps"]["read_only_no_contention_verified"])
        self.assertEqual(result["read_only_taps"]["GP20"]["bit"], 10)
        self.assertFalse(result["read_only_taps"]["GP20"]["dynamic_scl_mapping_validated"])

    def test_wide11_mapping_validator_rejects_malformed_payload(self) -> None:
        with self.assertRaisesRegex(ValueError, "even"):
            runner.validate_wide11_mapping_payload(
                b"\x01",
                pattern_nibbles=list(runner.WIDE11_MAPPING_DEFAULT_PATTERN_NIBBLES),
                hold_samples=4,
                check_samples=1,
            )

    def test_wide11_mapping_validator_rejects_pattern_mismatch(self) -> None:
        pattern = list(runner.WIDE11_MAPPING_DEFAULT_PATTERN_NIBBLES)
        hold = 4
        sample_count = len(pattern) * hold * 3
        samples = [runner.wide11_mapping_expected_sample(pattern, hold, index) for index in range(sample_count)]
        samples[5] ^= 0x1
        payload = b"".join(sample.to_bytes(2, "little") for sample in samples)

        result = runner.validate_wide11_mapping_payload(
            payload,
            pattern_nibbles=pattern,
            hold_samples=hold,
            check_samples=sample_count,
        )

        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "WIDE11 mapping payload mismatches expected pattern")
        self.assertGreater(result["mismatch_count"], 0)

    def test_wide11_mapping_validator_reports_gp20_as_read_only_observation(self) -> None:
        pattern = list(runner.WIDE11_MAPPING_DEFAULT_PATTERN_NIBBLES)
        hold = 4
        sample_count = len(pattern) * hold * 3
        samples = []
        for index in range(sample_count):
            sample = runner.wide11_mapping_expected_sample(pattern, hold, index)
            gp20 = 1 if (index // hold) % 2 == 0 else 0
            samples.append((sample & ~(1 << 10)) | (gp20 << 10))
        payload = b"".join(sample.to_bytes(2, "little") for sample in samples)

        result = runner.validate_wide11_mapping_payload(
            payload,
            pattern_nibbles=pattern,
            hold_samples=hold,
            check_samples=sample_count,
        )

        self.assertTrue(result["pass"], result)
        self.assertNotIn("10", result["bit_values"])
        gp20_tap = result["read_only_taps"]["GP20"]
        self.assertEqual(gp20_tap["bit"], 10)
        self.assertEqual(gp20_tap["values_seen"], [0, 1])
        self.assertGreater(gp20_tap["transitions"], 0)
        self.assertEqual(gp20_tap["status"], "not_verified")
        self.assertFalse(gp20_tap["fixed_level_validated"])
        self.assertFalse(gp20_tap["dynamic_scl_mapping_validated"])

    def test_wide11_mapping_validator_rejects_pattern_without_independent_required_bits(self) -> None:
        pattern = list(runner.WIDE11_MAPPING_DEFAULT_PATTERN_NIBBLES)
        hold = 4
        sample_count = len(pattern) * hold * 2
        payload = b"".join((0).to_bytes(2, "little") for _ in range(sample_count))

        result = runner.validate_wide11_mapping_payload(
            payload,
            pattern_nibbles=pattern,
            hold_samples=hold,
            check_samples=sample_count,
        )

        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "WIDE11 mapping pattern did not independently exercise every required bit")
        self.assertEqual(result["inactive_bits"], ["0", "1", "8"])

    def test_wide11_gp10_uart_low_others_validator_accepts_gp10_activity_without_zero_mask_claim(self) -> None:
        samples = [0, 0, 1, 1, 0, 0, 1, 1] * 4
        payload = b"".join(sample.to_bytes(2, "little") for sample in samples)

        result = runner.validate_wide11_gp10_uart_low_others_payload(payload, check_samples=len(samples))

        self.assertTrue(result["pass"], result)
        self.assertEqual(result["profile"], "gp10_uart_low_others")
        self.assertEqual(result["zero_mask"], 0)
        self.assertFalse(result["zero_mask_validated"])
        self.assertEqual(result["zero_mask_bits"], {})
        self.assertEqual(result["unverified_bits"], list(range(1, 11)))
        self.assertEqual(result["gp10_values"], [0, 1])
        self.assertTrue(result["gp10_low_high_seen"])
        self.assertIn("GP11-GP20", result["limitations"][1])
        self.assertIn("unverified", result["limitations"][1])

    def test_wide11_gp10_uart_low_others_validator_does_not_claim_zero_mask_for_unverified_bits(self) -> None:
        samples = [0, 1, 0, 1, 0x0002, 1, 0x0400, 0x0201]
        payload = b"".join(sample.to_bytes(2, "little") for sample in samples)

        result = runner.validate_wide11_gp10_uart_low_others_payload(payload, check_samples=len(samples))

        self.assertTrue(result["pass"], result)
        self.assertEqual(result["zero_mask"], 0)
        self.assertFalse(result["zero_mask_validated"])
        self.assertNotIn("zero_mask_violation_count", result)
        self.assertEqual(result["unverified_bits"], list(range(1, 11)))
        self.assertEqual(result["gp10_values"], [0, 1])

    def test_wide11_gp10_uart_low_others_validator_rejects_missing_gp10_high(self) -> None:
        payload = b"".join((0).to_bytes(2, "little") for _ in range(16))

        result = runner.validate_wide11_gp10_uart_low_others_payload(payload, check_samples=16)

        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "WIDE11 GP10 UART low-others check did not observe both low and high runs on bit0")
        self.assertEqual(result["gp10_values"], [0])

    def test_wide11_mapping_cli_parses_external_generator_flags(self) -> None:
        args = runner.parse_args([
            "--dry-run",
            "--matrix",
            "wide11-mapping",
            "--wide11-map-external-generator",
            "--wide11-map-pattern",
            "0x1,0x2,0x4,0x7",
            "--wide11-map-hold-samples",
            "8",
            "--wide11-map-check-samples",
            "128",
        ])
        self.assertEqual(args.matrix, ["wide11-mapping"])
        self.assertTrue(args.wide11_map_external_generator)
        self.assertEqual(args.wide11_map_pattern, [1, 2, 4, 7])
        self.assertEqual(args.wide11_map_hold_samples, 8)
        self.assertEqual(args.wide11_map_check_samples, 128)
        plan = runner.build_plan(args)
        case = plan["matrices"][0]["cases"][0]
        self.assertEqual(plan["matrices"][0]["name"], "sigrok_tcp_wide11_deep_burst_mapping")
        self.assertEqual(case["mapping_profile"], "external_3bit")
        self.assertEqual(case["validation_scope"], "multi_channel_external_3bit")
        self.assertEqual(case["fixture_driven_mapping"], {"GP10": 0, "GP11": 1, "GP18": 8})
        self.assertEqual(case["read_only_mapping"], {"GP19": 9, "GP20": 10})
        self.assertTrue(case["external_generator_acknowledged"])

    def test_wide11_mapping_cli_parses_gp10_uart_low_others_profile(self) -> None:
        args = runner.parse_args([
            "--dry-run",
            "--matrix",
            "wide11-mapping",
            "--wide11-map-gp10-uart-low-others",
            "--wide11-map-check-samples",
            "256",
        ])

        self.assertEqual(args.matrix, ["wide11-mapping"])
        self.assertTrue(args.wide11_map_gp10_uart_low_others)
        self.assertEqual(args.uart_stimulus, runner.WIDE11_MAPPING_GP10_UART_DEFAULT_STIMULUS)
        self.assertEqual(args.uart_device, "/dev/ttyACM1")
        self.assertEqual(args.uart_baud, 115200)
        plan = runner.build_plan(args)
        case = plan["matrices"][0]["cases"][0]
        self.assertEqual(plan["matrices"][0]["name"], "sigrok_tcp_wide11_gp10_uart_low_others")
        self.assertEqual(case["stimulus_profile"], "gp10_uart_low_others")
        self.assertEqual(case["mapping_profile"], "gp10_uart_low_others")
        self.assertEqual(case["validation_scope"], "single_channel_reduced")
        self.assertFalse(case["requires_external_generator"])
        self.assertEqual(case["zero_mask"], 0)
        self.assertFalse(case["read_only_no_contention_verified"])
        self.assertFalse(case["dynamic_scl_mapping_validated"])
        self.assertEqual(case["uart_stimulus"]["sent_after"], "START_RESP trigger-safe barrier")

    def test_wide11_mapping_cli_rejects_invalid_pattern_and_check_window(self) -> None:
        with self.assertRaises(SystemExit):
            runner.parse_args(["--matrix", "wide11-mapping", "--wide11-map-pattern", "0x10"])
        with self.assertRaises(SystemExit):
            runner.parse_args(["--matrix", "wide11-mapping", "--wide11-map-check-samples", "100001"])
        with self.assertRaises(SystemExit):
            runner.parse_args(["--matrix", "wide11-mapping", "--wide11-map-external-generator", "--wide11-map-gp10-uart-low-others"])

    def test_wide11_mapping_case_blocks_without_external_generator_ack(self) -> None:
        args = runner.parse_args(["--matrix", "wide11-mapping"])
        result = runner.sigrok_tcp_wide11_mapping_case(args)
        self.assertFalse(result["pass"])
        self.assertTrue(result["blocked"])
        self.assertIn("external-generator", result["reason"])

    def test_wide11_mapping_case_defers_gp10_uart_until_after_start_response(self) -> None:
        args = runner.parse_args(["--matrix", "wide11-mapping", "--wide11-map-gp10-uart-low-others", "--wide11-map-check-samples", "4"])
        ack = self.ack_payload()
        meta_payload = self.data_payload(
            sample_count=4,
            channel_mask=runner.MASK_WIDE11,
            compression=runner.COMPRESSION_NONE,
            sample_payload=b"\x00\x00\x01\x00\x00\x00\x01\x00",
        )
        fake_sock = FakeSocket([])
        calls: list[str] = []

        def fake_send_request(*call_args: object):
            frame_type = call_args[1]
            if frame_type == runner.FRAME_CONFIG_V2_REQ:
                calls.append("config")
                return runner.SigrokHeader(runner.FRAME_CONFIG_RESP, 3, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}
            if frame_type == runner.FRAME_START_REQ:
                calls.append("start")
                return runner.SigrokHeader(runner.FRAME_START_RESP, 4, len(ack)), ack, {"skipped_data_frames": 0, "skipped_events": 0, "skipped_other_frames": 0}
            raise AssertionError(f"unexpected frame_type {frame_type}")

        def fake_uart_stimulus(_args: argparse.Namespace) -> dict[str, object]:
            calls.append("uart")
            return {"bytes_written": 8}

        with (
            mock.patch.object(runner.socket, "create_connection", return_value=fake_sock),
            mock.patch.object(runner, "sigrok_handshake", return_value={"hello": {"supports_config_v2": True}, "hello_payload_bytes": 5, "caps_payload_bytes": 4, "hello_wait": {}, "caps_wait": {}}),
            mock.patch.object(runner, "sigrok_send_request_wait_response", side_effect=fake_send_request),
            mock.patch.object(runner, "recv_frame", side_effect=[
                (runner.SigrokHeader(runner.FRAME_EVENT, 9, 6), bytes([1, 0, runner.EVENT_TRIGGERED, 0, 0, 0])),
                (runner.SigrokHeader(runner.FRAME_DATA, 10, len(meta_payload)), meta_payload),
                TimeoutError("done"),
            ]),
            mock.patch.object(runner, "perform_uart_stimulus", side_effect=fake_uart_stimulus),
            mock.patch.object(runner, "sigrok_stop", return_value={"received": True, "sent": True, "frame_type": runner.FRAME_STOP_RESP}),
            mock.patch.object(runner, "board_health", return_value={"ok": True}),
        ):
            result = runner.sigrok_tcp_wide11_mapping_case(args)

        self.assertEqual(calls, ["config", "start", "uart"])
        self.assertFalse(result["pass"])
        self.assertEqual(result["reason"], "exact WIDE11 deep-burst sample count not received")
        self.assertEqual(result["stimulus_profile"], "gp10_uart_low_others")
        self.assertEqual(result["validation_scope"], "single_channel_reduced")
        self.assertFalse(result["selected_external_3bit_mapping_validated"])
        self.assertTrue(result["mapping_validation"]["pass"])
        self.assertEqual(result["mapping_validation"]["zero_mask"], 0)
        self.assertFalse(result["mapping_validation"]["zero_mask_validated"])
        self.assertTrue(result["gp10_bit0_activity_validated"])
        self.assertFalse(result["low_others_zero_mask_validated"])
        self.assertFalse(result["selected_gp11_gp18_high_mapping_validated"])
        self.assertEqual(result["read_only_taps"]["GP20"]["bit"], 10)
        self.assertIn("read-only", result["validation_limitations"][0])
        self.assertIn("not validated", result["validation_limitations"][1])

    def test_http_adc_schema_accepts_canonical_eight_descriptors_and_adc0_source_voltage(self) -> None:
        self.assertEqual(
            [descriptor.name for descriptor in runner.ADC_DESCRIPTORS],
            ["5v_out", "12v_out", "20v_out", "vdd_5v", "adc0", "adc1", "adc2", "adc3"],
        )
        self.assertEqual(
            [descriptor.kind for descriptor in runner.ADC_DESCRIPTORS],
            ["current", "current", "current", "current", "voltage", "voltage", "voltage", "voltage"],
        )
        readings = adc_http_readings()
        result = runner.validate_http_adc_readings(readings)
        self.assertTrue(result["valid"], result)
        self.assertEqual(result["reading_count"], 8)
        adc0 = readings[4]
        self.assertEqual(adc0["role"], "pd_input")
        self.assertEqual(adc0["note"], "PD input divider; source voltage")
        # raw/mv remain ADC-pad diagnostics; sensor_value is the firmware-provided
        # canonical source scalar. The host must not derive it from raw/mv.
        self.assertEqual(adc0["raw"], ADC0_PAD_RAW)
        self.assertEqual(adc0["mv"], ADC0_PAD_MV)
        self.assertNotEqual(ADC0_PAD_MV * 1000, ADC0_SOURCE_UV)
        self.assertEqual(adc0["sensor_value"], {"val1": 20, "val2": 2})
        self.assertEqual(
            adc0["sensor_value"]["val1"] * 1_000_000 + adc0["sensor_value"]["val2"],
            ADC0_SOURCE_UV,
        )
        self.assertEqual([reading["role"] for reading in readings[5:]], ["native"] * 3)
        self.assertEqual(readings[5]["sensor_value"], {"val1": 1, "val2": 100000})

    def test_http_adc_schema_rejects_order_kind_unit_and_non_signed_scalars(self) -> None:
        mutations = {
            "missing descriptor": lambda readings: readings.pop(),
            "wrong order": lambda readings: readings.reverse(),
            "wrong kind": lambda readings: readings[0].update({"sensor_channel": "voltage"}),
            "wrong unit": lambda readings: readings[0].update({"unit": "uA"}),
            "non-signed current": lambda readings: readings[0].update({"current_ua": 1.5}),
            "non-signed sensor value": lambda readings: readings[7]["sensor_value"].update({"val2": True}),
            "voltage with current fields": lambda readings: readings[4].update({"power_enabled": True}),
        }
        for name, mutate in mutations.items():
            with self.subTest(name=name):
                readings = adc_http_readings()
                mutate(readings)
                result = runner.validate_http_adc_readings(readings)
                self.assertFalse(result["valid"])
                self.assertGreater(len(result["errors"]), 0)

    def test_adc_schemas_accept_negative_signed_and_absent_voltage_values(self) -> None:
        http_readings = adc_http_readings()
        http_readings[0].update(
            {
                "current_ua": -540000,
                "sensor_value": {"val1": -1, "val2": 460000},
                "voltage_valid": False,
                "voltage_uv": None,
            }
        )
        self.assertTrue(runner.validate_http_adc_readings(http_readings)["valid"])

        single_readings = adc_ws_single_readings()
        single_readings[0].update({"current_ua": -540000, "value": -540000, "voltage_uv": -1})
        self.assertTrue(runner.validate_ws_adc_single_readings(single_readings)["valid"])

        batch = adc_ws_batch_message()
        batch["samples"][0]["values"][0] = -540000
        batch["samples"][0]["voltages_uv"][0] = -1
        self.assertTrue(runner.validate_ws_adc_batch(batch)["valid"])

    def test_ws_single_adc_schema_requires_eight_readings_and_kind_unit_signed_values(self) -> None:
        readings = adc_ws_single_readings()
        result = runner.validate_ws_adc_single_readings(readings)
        self.assertTrue(result["valid"], result)
        self.assertEqual(result["reading_count"], 8)
        self.assertEqual(readings[4]["value"], ADC0_SOURCE_UV)
        self.assertEqual(readings[4]["role"], "pd_input")
        self.assertEqual(readings[4]["note"], "source voltage")
        self.assertEqual([reading["role"] for reading in readings[5:]], ["native"] * 3)
        self.assertEqual(readings[5]["value"], 1100000)

        mutations = {
            "missing descriptor": lambda items: items.pop(),
            "wrong order": lambda items: items.reverse(),
            "wrong kind": lambda items: items[0].update({"kind": "voltage"}),
            "wrong unit": lambda items: items[0].update({"unit": "uV"}),
            "non-signed value": lambda items: items[7].update({"value": 1.5}),
            "voltage with current fields": lambda items: items[4].update({"power_enabled": True}),
        }
        for name, mutate in mutations.items():
            with self.subTest(name=name):
                items = adc_ws_single_readings()
                mutate(items)
                result = runner.validate_ws_adc_single_readings(items)
                self.assertFalse(result["valid"])
                self.assertGreater(len(result["errors"]), 0)

    def test_ws_batch_adc_schema_requires_canonical_arrays_and_rejects_high_masks(self) -> None:
        message = adc_ws_batch_message()
        result = runner.validate_ws_adc_batch(message)
        self.assertTrue(result["valid"], result)
        self.assertEqual(result["descriptor_count"], 8)
        self.assertEqual(result["current_count"], 4)
        self.assertEqual(result["max_batch_samples"], 18)
        self.assertEqual(
            [channel["role"] for channel in message["channels"][4:]],
            ["pd_input", "native", "native", "native"],
        )
        self.assertEqual(message["channels"][4]["note"], "source voltage")
        self.assertEqual(message["samples"][0]["values"][4], ADC0_SOURCE_UV)
        self.assertEqual(message["samples"][0]["values"][5:8], [1100000, 2200000, 1234000])

        mutations = {
            "channels": lambda batch: batch["channels"].pop(),
            "values": lambda batch: batch["samples"][0]["values"].pop(),
            "voltages": lambda batch: batch["samples"][0]["voltages_uv"].pop(),
        }
        for name, mutate in mutations.items():
            with self.subTest(name=name):
                batch = adc_ws_batch_message()
                mutate(batch)
                result = runner.validate_ws_adc_batch(batch)
                self.assertFalse(result["valid"])
                self.assertGreater(len(result["errors"]), 0)

        for mask_field in ("power_enabled_mask", "voltage_valid_mask"):
            for invalid_mask in (0x10, 0x100, -1, "15", True):
                with self.subTest(mask_field=mask_field, mask=invalid_mask):
                    batch = adc_ws_batch_message()
                    batch["samples"][0][mask_field] = invalid_mask
                    result = runner.validate_ws_adc_batch(batch)
                    self.assertFalse(result["valid"])
                    self.assertTrue(any(mask_field in error for error in result["errors"]))

    def test_ws_batch_adc_schema_accepts_eighteen_samples_and_rejects_nineteen(self) -> None:
        accepted = adc_ws_batch_message([adc_ws_batch_sample(seq) for seq in range(1, 19)])
        self.assertTrue(runner.validate_ws_adc_batch(accepted)["valid"])
        rejected = adc_ws_batch_message([adc_ws_batch_sample(seq) for seq in range(1, 20)])
        result = runner.validate_ws_adc_batch(rejected)
        self.assertFalse(result["valid"])
        self.assertTrue(any("at most 18" in error for error in result["errors"]))

    def test_adc_http_health_requires_canonical_schema_not_just_nonempty_readings(self) -> None:
        valid_payload = {"ok": True, "readings": adc_http_readings(), "_http_status": 200}
        with mock.patch.object(runner, "http_json_request", return_value=valid_payload):
            healthy = runner.adc_http_health("http://board", 1.0)
        self.assertTrue(healthy["ok"])
        self.assertTrue(healthy["schema_valid"])
        self.assertEqual(healthy["reading_count"], 8)
        self.assertEqual(healthy["schema_errors"], [])

        invalid_payload = copy.deepcopy(valid_payload)
        invalid_payload["readings"].pop()
        with mock.patch.object(runner, "http_json_request", return_value=invalid_payload):
            unhealthy = runner.adc_http_health("http://board", 1.0)
        self.assertFalse(unhealthy["ok"])
        self.assertFalse(unhealthy["schema_valid"])
        self.assertEqual(unhealthy["reading_count"], 7)
        self.assertGreater(len(unhealthy["schema_errors"]), 0)

    def test_telemetry_record_from_message_accepts_single_and_batch_adc(self) -> None:
        single_message = json.loads(adc_ws_single_message(7, uptime_us=100, device_t_mono_us=101))
        single_message["sample_sequence"] = 17
        single = runner.telemetry_record_from_message(single_message, 1.25)
        self.assertEqual(single.schema_errors, ())
        self.assertIsNotNone(single.record)
        self.assertEqual(single.record["sample_sequence"], 17)
        self.assertEqual(single.record["received_monotonic_s"], 1.25)

        first_batch_sample = adc_ws_batch_sample(1, uptime_us=10)
        first_batch_sample.update({"sample_sequence": 11, "device_t_mono_us": 11})
        last_batch_sample = adc_ws_batch_sample(2, uptime_us=20)
        last_batch_sample.update({"sample_sequence": 12, "device_t_mono_us": 21})
        batch_message = adc_ws_batch_message([first_batch_sample, last_batch_sample])
        batch_message["dropped_samples"] = 2
        batch = runner.telemetry_record_from_message(batch_message, 2.0)
        self.assertEqual(batch.schema_errors, ())
        self.assertIsNotNone(batch.record)
        self.assertEqual(batch.record["sample_sequence"], 12)
        self.assertEqual(batch.record["batch_sample_count"], 2)
        self.assertEqual(batch.record["dropped_samples"], 2)
        non_telemetry = runner.telemetry_record_from_message({"type": "snapshot", "topic": "status"}, 0.0)
        self.assertIsNone(non_telemetry.record)
        self.assertEqual(non_telemetry.schema_errors, ())

    def test_telemetry_record_from_message_rejects_incomplete_adc_schema(self) -> None:
        single_message = json.loads(adc_ws_single_message(3))
        single_message["readings"].pop()
        single = runner.telemetry_record_from_message(single_message, 0.0)
        self.assertIsNone(single.record)
        self.assertGreater(len(single.schema_errors), 0)

        batch_message = adc_ws_batch_message()
        batch_message["samples"][0]["values"].pop()
        batch = runner.telemetry_record_from_message(batch_message, 0.0)
        self.assertIsNone(batch.record)
        self.assertGreater(len(batch.schema_errors), 0)

    def test_telemetry_live_topic_claiming_adc_schema_is_validated(self) -> None:
        message = json.loads(adc_ws_single_message(1))
        message["topic"] = "live"
        valid = runner.telemetry_record_from_message(message, 0.0)
        self.assertIsNotNone(valid.record)
        self.assertEqual(valid.schema_errors, ())

        message["readings"].pop()
        invalid = runner.telemetry_record_from_message(message, 0.0)
        self.assertIsNone(invalid.record)
        self.assertGreater(len(invalid.schema_errors), 0)

    def test_telemetry_read_until_records_invalid_claiming_frames_as_schema_errors(self) -> None:
        missing_adc3 = json.loads(adc_ws_single_message(1))
        missing_adc3["readings"].pop()
        invalid_mask = adc_ws_batch_message()
        invalid_mask["samples"][0]["voltage_valid_mask"] = 0x10
        ws = FakeJsonWsConnection([
            json.dumps({"type": "snapshot", "topic": "status"}),
            json.dumps(missing_adc3),
            json.dumps(invalid_mask),
            adc_ws_single_message(2),
        ])
        result = runner.telemetry_read_until(ws, timeout_s=1.0, min_records=1, phase="baseline")
        self.assertEqual(result["record_count"], 1)
        self.assertEqual(result["schema_errors"], 2)
        self.assertEqual(result["other_json"], 1)
        self.assertEqual(len(result["schema_error_records"]), 2)
        self.assertFalse(result["connected"])
        self.assertGreaterEqual(len(result["errors"]), 2)

    def test_telemetry_overlap_missing_adc3_fails_pause_observation(self) -> None:
        message = json.loads(adc_ws_single_message(1))
        message["readings"].pop()
        ws = FakeJsonWsConnection([json.dumps(message)])
        worker = mock.Mock()
        states = [True, False]
        worker.is_alive.side_effect = lambda: states.pop(0) if states else False
        with mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 0.01, 0.10, 0.11]):
            result = runner.telemetry_read_during_overlap(ws, start_monotonic_s=0.0, worker=worker, timeout_s=1.0)
        self.assertFalse(result["expected_pause_observed"])
        self.assertEqual(result["schema_errors"], 1)
        self.assertEqual(result["pause_record_count"], 0)
        self.assertFalse(result["connected"])
        self.assertGreater(len(result["errors"]), 0)

    def test_telemetry_overlap_invalid_batch_length_or_mask_fails_pause(self) -> None:
        mutations = {
            "values length": lambda message: message["samples"][0]["values"].pop(),
            "power mask": lambda message: message["samples"][0].update({"power_enabled_mask": 0x10}),
            "voltage mask": lambda message: message["samples"][0].update({"voltage_valid_mask": 0x100}),
        }
        for name, mutate in mutations.items():
            with self.subTest(name=name):
                message = adc_ws_batch_message()
                mutate(message)
                ws = FakeJsonWsConnection([json.dumps(message)])
                worker = mock.Mock()
                states = [True, False]
                worker.is_alive.side_effect = lambda: states.pop(0) if states else False
                with mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 0.01, 0.10, 0.11]):
                    result = runner.telemetry_read_during_overlap(
                        ws, start_monotonic_s=0.0, worker=worker, timeout_s=1.0
                    )
                self.assertFalse(result["expected_pause_observed"])
                self.assertEqual(result["schema_errors"], 1)
                self.assertEqual(result["pause_record_count"], 0)
                self.assertFalse(result["connected"])
                self.assertGreater(len(result["errors"]), 0)

    def test_telemetry_read_until_flags_binary_and_malformed_without_disconnect(self) -> None:
        ws = FakeJsonWsConnection([
            b"binary",
            "not json",
            adc_ws_single_message(3, uptime_us=1, device_t_mono_us=2),
        ])
        result = runner.telemetry_read_until(ws, timeout_s=1.0, min_records=1, phase="baseline")
        self.assertEqual(result["record_count"], 1)
        self.assertEqual(result["binary_frames"], 1)
        self.assertEqual(result["malformed_json"], 1)
        self.assertEqual(result["schema_errors"], 0)
        self.assertFalse(result["connected"])

    def test_telemetry_overlap_distinguishes_grace_from_pause_pollution(self) -> None:
        ws = FakeJsonWsConnection([
            adc_ws_single_message(1),
            TimeoutError("pause"),
            adc_ws_single_message(2),
        ])
        worker = mock.Mock()
        states = [True, True, True, False]
        worker.is_alive.side_effect = lambda: states.pop(0) if states else False
        with mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 0.01, 0.02, 0.10, 0.11, 0.12, 0.13, 0.14]):
            result = runner.telemetry_read_during_overlap(ws, start_monotonic_s=0.0, worker=worker, timeout_s=1.0)
        self.assertEqual(result["pre_pause_delivery_grace_count"], 1)
        self.assertEqual(result["pause_record_count"], 1)
        self.assertFalse(result["expected_pause_observed"])

    def test_telemetry_overlap_treats_websocket_timeout_as_connected_no_data(self) -> None:
        ws = FakeJsonWsConnection([
            FakeWebSocketTimeoutException("expected pause"),
            FakeWebSocketTimeoutException("expected pause"),
        ])
        worker = mock.Mock()
        states = [True, True, False]
        worker.is_alive.side_effect = lambda: states.pop(0) if states else False
        result = runner.telemetry_read_during_overlap(ws, start_monotonic_s=0.0, worker=worker, timeout_s=1.0)
        self.assertTrue(result["connected"])
        self.assertTrue(result["expected_pause_observed"])
        self.assertEqual(result["pause_record_count"], 0)
        self.assertEqual(result["binary_frames"], 0)
        self.assertEqual(result["malformed_json"], 0)
        self.assertEqual(result["schema_errors"], 0)
        self.assertEqual(result["recv_timeouts"], 2)
        self.assertEqual(result["errors"], [])

    def test_telemetry_overlap_uses_sequence_reset_as_inferred_release(self) -> None:
        grace_frames: list[object] = [
            adc_ws_single_message(seq, uptime_us=1000 + seq, device_t_mono_us=1000 + seq)
            for seq in range(13, 26)
        ]
        reset_frames: list[object] = [
            adc_ws_single_message(seq, uptime_us=2000 + seq, device_t_mono_us=2000 + seq)
            for seq in range(1, 10)
        ]
        ws = FakeJsonWsConnection(grace_frames + reset_frames)
        worker = mock.Mock()
        states = [True] * 22 + [False]
        worker.is_alive.side_effect = lambda: states.pop(0) if states else False
        receive_times = [0.01 + index * 0.003 for index in range(13)] + [0.06 + index * 0.003 for index in range(9)]
        monotonic_values = [0.0]
        for receive_time in receive_times:
            monotonic_values.extend([max(0.0, receive_time - 0.001), receive_time])
        monotonic_values.append(0.09)
        with mock.patch.object(runner.time, "monotonic", side_effect=monotonic_values):
            result = runner.telemetry_read_during_overlap(
                ws,
                start_monotonic_s=0.0,
                worker=worker,
                timeout_s=1.0,
                baseline_sequence=12,
                baseline_device_time_us=1000,
            )
        self.assertTrue(result["connected"])
        self.assertTrue(result["expected_pause_observed"])
        self.assertEqual(result["pre_pause_delivery_grace_count"], 13)
        self.assertEqual(result["old_epoch_pause_record_count"], 0)
        self.assertEqual(result["reset_epoch_record_count"], 9)
        self.assertTrue(result["sequence_reset_observed"])
        self.assertEqual(result["reset_epoch_records"][0]["sample_sequence"], 1)
        self.assertIsInstance(result["inferred_release_monotonic_s"], float)

    def test_telemetry_overlap_fails_same_epoch_post_grace_before_reset(self) -> None:
        ws = FakeJsonWsConnection([
            adc_ws_single_message(13, uptime_us=1013, device_t_mono_us=1013),
            adc_ws_single_message(14, uptime_us=1014, device_t_mono_us=1014),
        ])
        worker = mock.Mock()
        states = [True, True, False]
        worker.is_alive.side_effect = lambda: states.pop(0) if states else False
        with mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 0.01, 0.02, 0.10, 0.11, 0.12]):
            result = runner.telemetry_read_during_overlap(
                ws,
                start_monotonic_s=0.0,
                worker=worker,
                timeout_s=1.0,
                baseline_sequence=12,
                baseline_device_time_us=1000,
            )
        self.assertEqual(result["pre_pause_delivery_grace_count"], 1)
        self.assertEqual(result["old_epoch_pause_record_count"], 1)
        self.assertEqual(result["reset_epoch_record_count"], 0)
        self.assertFalse(result["expected_pause_observed"])

    def test_wide11_telemetry_isolation_cli_plan(self) -> None:
        args = runner.parse_args([
            "--dry-run",
            "--matrix",
            "wide11-telemetry-isolation",
            "--telemetry-isolation-rate-hz",
            "250",
            "--telemetry-isolation-baseline-samples",
            "3",
            "--telemetry-isolation-post-release-samples",
            "4",
        ])
        plan = runner.build_plan(args)
        self.assertEqual(args.matrix, ["wide11-telemetry-isolation"])
        case = plan["matrices"][0]["cases"][0]
        self.assertEqual(plan["matrices"][0]["name"], "wide11_telemetry_isolation")
        self.assertEqual(case["telemetry_client"]["rate_hz"], 250)
        self.assertEqual(case["capture_client"]["post_samples"], 100000)
        self.assertEqual(case["capture_client"]["expected_data_frames"], 98)

    def test_wide11_telemetry_isolation_case_success_with_pause_and_resume(self) -> None:
        args = runner.parse_args(["--matrix", "wide11-telemetry-isolation", "--telemetry-isolation-baseline-samples", "1", "--telemetry-isolation-post-release-samples", "1"])
        fake_ws = FakeJsonWsConnection([])

        class WsModule:
            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeJsonWsConnection:
                return fake_ws

        baseline = {"phase": "baseline", "records": [{"sample_sequence": 10, "device_t_mono_us": 868824800, "uptime_us": 868824800, "received_monotonic_s": 1.0}], "record_count": 1, "connected": True, "malformed_json": 0, "binary_frames": 0, "errors": []}
        overlap = {"phase": "overlap_pause", "connected": True, "expected_pause_observed": True, "pause_record_count": 0, "malformed_json": 0, "binary_frames": 0, "recv_timeouts": 1, "errors": [], "pre_pause_delivery_grace_records": []}
        post = {"phase": "post_release", "records": [{"sample_sequence": 1, "device_t_mono_us": 869354700, "uptime_us": 869354700, "received_monotonic_s": 2.0}, {"sample_sequence": 2, "device_t_mono_us": 869354800, "uptime_us": 869354800, "received_monotonic_s": 2.1}], "record_count": 2, "connected": True, "malformed_json": 0, "binary_frames": 0, "errors": []}
        raw = {"ok": True, "reason": "ok", "stats": {"received_sample_count": 100000, "data_frames": 98, "sample_index_gaps": 0}}

        def fake_burst(host: str, port: int, timeout_s: float, *, on_start_resp=None):
            if callable(on_start_resp):
                on_start_resp({"start_resp_monotonic_s": 1.5})
            return raw

        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://telemetry"),
            mock.patch.object(runner, "telemetry_subscribe", return_value={"connected": True}),
            mock.patch.object(runner, "telemetry_read_until", side_effect=[baseline, post]),
            mock.patch.object(runner, "telemetry_read_during_overlap", return_value=overlap),
            mock.patch.object(runner, "sigrok_tcp_wide11_deep_burst_raw_capture", side_effect=fake_burst),
            mock.patch.object(runner, "adc_http_health", return_value={"ok": True, "schema_valid": True, "reading_count": 8, "schema_errors": []}),
        ):
            result = runner.sigrok_tcp_wide11_telemetry_isolation_case(args)
        self.assertTrue(result["pass"], result)
        self.assertFalse(result["post_release_sequence_advanced"])
        self.assertTrue(result["post_release_sequence_reset_observed"])
        self.assertEqual(result["post_release_sequence_epoch"], "reset_or_reconstructed")
        self.assertTrue(result["post_release_device_time_advanced"])
        self.assertTrue(result["post_release_valid_epoch"])
        self.assertEqual(result["raw_tcp_wide11_burst"]["stats"]["data_frames"], 98)
        self.assertTrue(fake_ws.closed)

    def test_wide11_telemetry_isolation_case_rejects_schema_errors_during_pause(self) -> None:
        args = runner.parse_args(["--matrix", "wide11-telemetry-isolation", "--telemetry-isolation-baseline-samples", "1", "--telemetry-isolation-post-release-samples", "1"])
        fake_ws = FakeJsonWsConnection([])

        class WsModule:
            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeJsonWsConnection:
                return fake_ws

        baseline = {"phase": "baseline", "records": [{"sample_sequence": 10, "device_t_mono_us": 868824800, "uptime_us": 868824800, "received_monotonic_s": 1.0}], "record_count": 1, "connected": True, "schema_errors": 0, "malformed_json": 0, "binary_frames": 0, "errors": []}
        overlap = {"phase": "overlap_pause", "connected": True, "expected_pause_observed": True, "pause_record_count": 0, "schema_errors": 1, "schema_error_records": [{"type": "telemetry", "topic": "adc", "errors": ["missing adc3"]}], "malformed_json": 0, "binary_frames": 0, "recv_timeouts": 1, "errors": ["schema:telemetry:missing adc3"], "pre_pause_delivery_grace_records": []}
        post = {"phase": "post_release", "records": [{"sample_sequence": 1, "device_t_mono_us": 869354700, "uptime_us": 869354700, "received_monotonic_s": 2.0}], "record_count": 1, "connected": True, "schema_errors": 0, "malformed_json": 0, "binary_frames": 0, "errors": []}
        raw = {"ok": True, "reason": "ok", "stats": {"received_sample_count": 100000, "data_frames": 98, "sample_index_gaps": 0}}

        def fake_burst(host: str, port: int, timeout_s: float, *, on_start_resp=None):
            if callable(on_start_resp):
                on_start_resp({"start_resp_monotonic_s": 1.5})
            return raw

        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://telemetry"),
            mock.patch.object(runner, "telemetry_subscribe", return_value={"connected": True, "schema_errors": 0}),
            mock.patch.object(runner, "telemetry_read_until", side_effect=[baseline, post]),
            mock.patch.object(runner, "telemetry_read_during_overlap", return_value=overlap),
            mock.patch.object(runner, "sigrok_tcp_wide11_deep_burst_raw_capture", side_effect=fake_burst),
            mock.patch.object(runner, "adc_http_health", return_value={"ok": True, "schema_valid": True, "reading_count": 8, "schema_errors": []}),
        ):
            result = runner.sigrok_tcp_wide11_telemetry_isolation_case(args)
        self.assertFalse(result["pass"])
        self.assertIn("schema", result["reason"])

    def test_wide11_telemetry_isolation_case_accepts_reset_epoch_before_helper_return(self) -> None:
        args = runner.parse_args(["--matrix", "wide11-telemetry-isolation", "--telemetry-isolation-baseline-samples", "1", "--telemetry-isolation-post-release-samples", "2"])
        fake_ws = FakeJsonWsConnection([])

        class WsModule:
            @staticmethod
            def create_connection(url: str, timeout: float) -> FakeJsonWsConnection:
                return fake_ws

        baseline = {"phase": "baseline", "records": [{"sample_sequence": 12, "device_t_mono_us": 5000, "uptime_us": 5000, "received_monotonic_s": 1.0}], "record_count": 1, "connected": True, "malformed_json": 0, "binary_frames": 0, "errors": []}
        reset_epoch_records = [{"sample_sequence": seq, "device_t_mono_us": 6000 + seq, "uptime_us": 6000 + seq, "received_monotonic_s": 2.0 + seq / 100.0} for seq in range(1, 10)]
        overlap = {"phase": "overlap_pause", "connected": True, "expected_pause_observed": True, "pre_pause_delivery_grace_count": 13, "old_epoch_pause_record_count": 0, "pause_record_count": 0, "reset_epoch_records": reset_epoch_records, "reset_epoch_record_count": len(reset_epoch_records), "sequence_reset_observed": True, "inferred_release_monotonic_s": 2.01, "malformed_json": 0, "binary_frames": 0, "recv_timeouts": 0, "errors": []}
        post_after_helper = {"phase": "post_release", "records": [{"sample_sequence": 10, "device_t_mono_us": 6010, "uptime_us": 6010, "received_monotonic_s": 3.0}, {"sample_sequence": 11, "device_t_mono_us": 6011, "uptime_us": 6011, "received_monotonic_s": 3.1}], "record_count": 2, "connected": True, "malformed_json": 0, "binary_frames": 0, "errors": []}
        raw = {"ok": True, "reason": "ok", "stats": {"received_sample_count": 100000, "data_frames": 98, "sample_index_gaps": 0}}

        def fake_burst(host: str, port: int, timeout_s: float, *, on_start_resp=None):
            if callable(on_start_resp):
                on_start_resp({"start_resp_monotonic_s": 1.5})
            return raw

        with (
            mock.patch.object(runner, "load_websocket_module", return_value=WsModule),
            mock.patch.object(runner, "create_live_session_ws_url", return_value="ws://telemetry"),
            mock.patch.object(runner, "telemetry_subscribe", return_value={"connected": True}),
            mock.patch.object(runner, "telemetry_read_until", side_effect=[baseline, post_after_helper]),
            mock.patch.object(runner, "telemetry_read_during_overlap", return_value=overlap),
            mock.patch.object(runner, "sigrok_tcp_wide11_deep_burst_raw_capture", side_effect=fake_burst),
            mock.patch.object(runner, "adc_http_health", return_value={"ok": True, "schema_valid": True, "reading_count": 8, "schema_errors": []}),
        ):
            result = runner.sigrok_tcp_wide11_telemetry_isolation_case(args)
        self.assertTrue(result["pass"], result)
        self.assertEqual(result["inferred_release_monotonic_s"], 2.01)
        self.assertEqual(result["post_release"]["overlap_reset_epoch_record_count"], 9)
        self.assertEqual(result["post_release"]["after_helper_return_record_count"], 2)
        self.assertEqual(result["post_release"]["record_count"], 11)
        self.assertEqual(result["post_release"]["records"][0]["sample_sequence"], 1)
        self.assertEqual(result["post_release_last_sequence"], 11)

    def test_high_rate_matrix_run_dispatches_hello_and_capture_without_global_uart(self) -> None:
        args = runner.parse_args(["--matrix", "high-rate-packed-burst"])
        hello_calls: list[str] = []
        capture_calls: list[str] = []

        def fake_hello(_args: argparse.Namespace, transport: str) -> dict[str, object]:
            hello_calls.append(transport)
            return {"case": "sigrok_high_rate_hello_flags", "transport": transport, "pass": True}

        def fake_capture(_args: argparse.Namespace, descriptor: Mapping[str, object]) -> dict[str, object]:
            case = dict(descriptor)
            capture_calls.append(str(case["transport"]))
            return {"case": "sigrok_high_rate_packed_burst", "transport": case["transport"], "pass": True}

        with (
            mock.patch.object(runner, "high_rate_hello_flags_case", side_effect=fake_hello),
            mock.patch.object(runner, "sigrok_high_rate_packed_burst_capture_case", side_effect=fake_capture),
            mock.patch.object(runner, "perform_uart_stimulus", side_effect=AssertionError("global UART stimulus should be deferred")),
        ):
            result = runner.run(args)

        self.assertTrue(result["overall_pass"])
        self.assertEqual(hello_calls, ["tcp", "websocket"])
        self.assertGreater(len(capture_calls), 0)
        self.assertIsNone(result["uart_stimulus"])


if __name__ == "__main__":
    unittest.main()
