/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "linkr_debugger_amp.h"
#include "linkr_debugger_rle.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct linkr_amp_job test_job;

static void finish_job(void)
{
	assert(amp_state() == AMP_PENDING);
	test_job.result = sigrok_linkr_rle_size_if_smaller(test_job.data, test_job.count,
							 test_job.width, test_job.in_place);
	amp_publish(AMP_DONE);
}

static void test_byte_estimator(void)
{
	uint8_t samples[4096];
	uint32_t state = 0x2350U;

	for (unsigned interval = 1U; interval <= 256U; interval *= 2U) {
		for (size_t i = 0; i < sizeof(samples); i++) {
			state = state * 1664525U + 1013904223U;
			samples[i] = i == 0U || (state >> 24U) < interval ?
				(uint8_t)(state >> 16U) : samples[i - 1U];
		}
		for (unsigned alias = 0U; alias < 2U; alias++) {
			for (uint16_t n = 1U; n <= sizeof(samples); n += n < 32U ? 1U : 32U) {
				assert(linkr_amp_byte_rle_size(samples, n, alias) ==
					sigrok_linkr_rle_size_if_smaller(samples, n, 1U, alias));
			}
		}
	}
	memset(samples, 1, sizeof(samples));
	assert(linkr_amp_byte_rle_size(samples, 4096, true) == 3U);
	samples[0] = 2;
	assert(linkr_amp_byte_rle_size(samples, 4096, true) == 0U);
	assert(linkr_amp_byte_rle_size(samples, 4096, false) == 6U);
}

int main(void)
{
	uint8_t data[4096] = {0};
	size_t result = 99;

	test_byte_estimator();
	assert(!linkr_amp_submit(data, 256, 1, false, 2, LINKR_AMP_WORK_RLE));
	amp_publish(AMP_READY);
	assert(!linkr_amp_submit(data, 255, 1, false, 2, LINKR_AMP_WORK_RLE));
	assert(!linkr_amp_submit(data, 2049, 2, false, 2, LINKR_AMP_WORK_RLE));
	assert(linkr_amp_submit(data, 2048, 2, true, 2, LINKR_AMP_WORK_RLE));
	data[1] = 1;
	assert(!linkr_amp_collect(&result, NULL, NULL) && result == 99);
	assert(!linkr_amp_submit(data, 2048, 2, true, 2, LINKR_AMP_WORK_RLE));
	finish_job();
	assert(test_job.result == 4); /* Late worker used the snapshot. */
	assert(linkr_amp_submit(data, 2048, 2, true, 2, LINKR_AMP_WORK_RLE));
	finish_job();
	assert(!linkr_amp_submit(data, 2048, 2, false, 2, LINKR_AMP_WORK_RLE)); /* Still owned. */
	assert(linkr_amp_collect(&result, NULL, NULL) && result == 0); /* Unsafe in-place prefix. */
	assert(linkr_amp_submit(data, 2048, 2, false, 2, LINKR_AMP_WORK_RLE));
	finish_job();
	assert(linkr_amp_collect(&result, NULL, NULL) && result == 8);
	assert(linkr_amp_submit(data, 4096, 1, false, 2, LINKR_AMP_WORK_RLE));
	finish_job();
	assert(linkr_amp_collect(&result, NULL, NULL) && result == 9);
	memset(data, 0xa5, sizeof(data));
	assert(linkr_amp_uniform_bytes(data, sizeof(data)));
	for (uint16_t len = 256U; len < 288U; len++) {
		assert(linkr_amp_uniform_bytes(data + 1U, len));
		data[len] ^= 1U;
		assert(!linkr_amp_uniform_bytes(data + 1U, len));
		assert(linkr_amp_uniform_bytes(data + 1U, len - 1U));
		data[len] ^= 1U;
	}
	puts("AMP mailbox tests passed");
	return 0;
}
