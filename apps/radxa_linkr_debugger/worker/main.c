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
		if ((job->work_flags & LINKR_AMP_WORK_RLE) == 0U) {
			job->result = 0U;
		} else if (job->width == 1U) {
			job->result = linkr_amp_byte_rle_size(job->data, job->count, job->in_place);
		} else {
			job->result = sigrok_linkr_rle_size_if_smaller(job->data, job->count,
								      job->width, job->in_place);
		}
		job->short_result = (job->work_flags & LINKR_AMP_WORK_SHORT) != 0U ?
			linkr_amp_short_runs_size(job->data, (size_t)job->count * job->width,
				job->short_k) : 0U;
		job->periodic_result = (job->work_flags & LINKR_AMP_WORK_PERIODIC) != 0U ?
			linkr_amp_periodic_size(job->data, (size_t)job->count * job->width) : 0U;
		__atomic_fetch_add(&job->completed, 1U, __ATOMIC_RELAXED);
		amp_publish(AMP_DONE);
	}
}
