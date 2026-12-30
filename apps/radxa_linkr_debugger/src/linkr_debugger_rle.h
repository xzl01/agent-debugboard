/* SPDX-License-Identifier: LGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* AMP snapshots are private and stable. Test four words per iteration
 * so an idle FAST8 chunk can finish before CPU0's range check. No padding
 * or alignment is required, including the last short DMA block.
 */
static inline bool linkr_amp_uniform_bytes(const uint8_t *data, uint16_t len)
{
	uint32_t same = data[0] * 0x01010101U;

	while (len >= 16U) {
		uint32_t words[4];

		memcpy(words, data, sizeof(words));
		if (words[0] != same || words[1] != same ||
		    words[2] != same || words[3] != same) {
			return false;
		}
		data += sizeof(words);
		len -= sizeof(words);
	}
	while (len > 0U) {
		if (*data++ != (uint8_t)same) {
			return false;
		}
		len--;
	}
	return true;
}

/* The mailbox holds at most 4096 bytes. For one-byte samples, a new
 * record starts exactly at each transition; no run counter is required.
 * Check the completed prefix before charging the next three-byte record.
 */
static inline size_t linkr_amp_byte_rle_size(const uint8_t *data, uint16_t count,
	bool in_place)
{
	size_t bytes = 3U;

	if (count <= bytes) {
		return 0U;
	}
	if (linkr_amp_uniform_bytes(data, count)) {
		return bytes;
	}
	for (uint16_t i = 1U; i < count; i++) {
		if (data[i] != data[i - 1U]) {
			if ((in_place && bytes > i) || bytes + 3U >= count) {
				return 0U;
			}
			bytes += 3U;
		}
	}
	return bytes;
}

/* Count the compact short-run records while the worker already owns a safe
 * snapshot. This is deliberately a size-only pass; CPU0 performs the final
 * write after the winning codec is known. */
static inline size_t linkr_amp_short_runs_size(const uint8_t *data, size_t len,
	unsigned k)
{
	const size_t max_run = 256U >> k;
	size_t pos = 0U;
	size_t records = 0U;

	if (data == NULL || len < 128U || k < 2U || k >= 8U) {
		return 0U;
	}
	while (pos < len) {
		uint8_t value = data[pos];
		size_t end = pos + max_run < len ? pos + max_run : len;

		pos++;
		while (pos < end && data[pos] == value) {
			pos++;
		}
		records++;
	}
	return records;
}

static inline size_t linkr_amp_periodic_size(const uint8_t *data, size_t len)
{
	if (data == NULL || len < 128U) {
		return 0U;
	}
	for (size_t period = 2U; period <= 64U && period < len; period++) {
		if (data[0] != data[period] || memcmp(data, data + period, 8U) != 0) {
			continue;
		}
		/* Keep this byte-for-byte identical to the CPU0 periodic probe. */
		if (memcmp(data, data + period, len - period) == 0) {
			return period;
		}
	}
	return 0U;
}

static inline size_t sigrok_linkr_rle_size_if_smaller(
	const uint8_t *samples,
	uint32_t count,
	uint8_t bytes_per_sample,
	bool in_place)
{
	size_t normal_len = (size_t)count * bytes_per_sample;
	size_t out_pos = 0U;
	uint32_t i = 0U;

	if (samples == NULL || count == 0U || bytes_per_sample == 0U || bytes_per_sample > 2U) {
		return 0U;
	}
	while (i < count) {
		const uint8_t *current = &samples[(size_t)i * bytes_per_sample];
		uint16_t run_count = 1U;
		size_t needed = (size_t)bytes_per_sample + 2U;

		/* Avoid a libc call per sample on long idle stretches. */
		const uint8_t *next = current + bytes_per_sample;

		while (i + run_count < count && run_count < UINT16_MAX &&
		       current[0] == next[0] &&
		       (bytes_per_sample == 1U || current[1] == next[1])) {
			run_count++;
			next += bytes_per_sample;
		}
		if (out_pos + needed >= normal_len ||
		    (in_place && out_pos + needed > (size_t)(i + run_count) * bytes_per_sample)) {
			return 0U;
		}
		out_pos += needed;
		i += run_count;
	}

	return out_pos;
}
