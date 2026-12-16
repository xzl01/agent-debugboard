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

int main(void)
{
	uint8_t data[4096] = {0};
	size_t result = 99;

	assert(!linkr_amp_submit(data, 256, 1, false));
	amp_publish(AMP_READY);
	assert(!linkr_amp_submit(data, 255, 1, false));
	assert(!linkr_amp_submit(data, 2049, 2, false));
	assert(linkr_amp_submit(data, 2048, 2, true));
	data[1] = 1;
	assert(!linkr_amp_collect(&result) && result == 99);
	assert(!linkr_amp_submit(data, 2048, 2, true));
	finish_job();
	assert(test_job.result == 4); /* Late worker used the snapshot. */
	assert(linkr_amp_submit(data, 2048, 2, true));
	finish_job();
	assert(!linkr_amp_submit(data, 2048, 2, false)); /* Still owned. */
	assert(linkr_amp_collect(&result) && result == 0); /* Unsafe in-place prefix. */
	assert(linkr_amp_submit(data, 2048, 2, false));
	finish_job();
	assert(linkr_amp_collect(&result) && result == 8);
	assert(linkr_amp_submit(data, 4096, 1, false));
	finish_job();
	assert(linkr_amp_collect(&result) && result == 9);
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
