/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "linkr_debugger_amp.h"
#include "linkr_debugger_rle.h"
#include <hardware/structs/sio.h>

BUILD_ASSERT(!IS_ENABLED(CONFIG_XIP));
BUILD_ASSERT(CONFIG_SRAM_BASE_ADDRESS == DT_REG_ADDR(DT_NODELABEL(linkr_cpu1)));

int main(void)
{
	struct linkr_amp_job *job = AMP_JOB;

	if (sio_hw->cpuid != 1U) {
		return 1;
	}
	amp_publish(AMP_READY);
	for (;;) {
		while (amp_state() != AMP_PENDING) {
			__asm__ volatile("wfe" ::: "memory");
		}
		if (job->width == 1U && job->count > 3U &&
		    linkr_amp_uniform_bytes(job->data, job->count)) {
			job->result = 3U;
		} else {
			job->result = sigrok_linkr_rle_size_if_smaller(job->data, job->count,
								      job->width, job->in_place);
		}
		__atomic_fetch_add(&job->completed, 1U, __ATOMIC_RELAXED);
		amp_publish(AMP_DONE);
	}
}
