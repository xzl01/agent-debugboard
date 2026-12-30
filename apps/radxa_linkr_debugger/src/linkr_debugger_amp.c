/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "linkr_debugger_amp.h"
#include <string.h>
#ifndef LINKR_AMP_HOST_TEST
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

static const uint8_t worker_image[] = {
#include <linkr_worker.inc>
};

#define WORKER DT_NODELABEL(linkr_cpu1)
BUILD_ASSERT(sizeof(worker_image) <= DT_REG_SIZE(WORKER));
BUILD_ASSERT(DT_REG_ADDR(WORKER) == DT_REG_ADDR(DT_NODELABEL(linkr_mailbox)) +
	     DT_REG_SIZE(DT_NODELABEL(linkr_mailbox)));
BUILD_ASSERT(CONFIG_SRAM_BASE_ADDRESS + CONFIG_SRAM_SIZE * 1024U ==
	     DT_REG_ADDR(DT_NODELABEL(linkr_mailbox)));
BUILD_ASSERT(DT_REG_SIZE(WORKER) + DT_REG_SIZE(DT_NODELABEL(linkr_mailbox)) == 10240U);

/* The upstream PCBS launcher reads the vectors in PRE_KERNEL_2. Keep the
 * worker inside the application so MCUboot swaps/rolls back both together.
 */
static int prepare_worker(void)
{
	memset(AMP_JOB, 0, sizeof(*AMP_JOB));
	memcpy((void *)DT_REG_ADDR(WORKER), worker_image, sizeof(worker_image));
	__asm__ volatile("dsb sy" ::: "memory");
	return 0;
}
SYS_INIT(prepare_worker, PRE_KERNEL_1, 99);
#endif

static bool busy;
static bool late_pending;
static uint32_t submitted;
static uint32_t fallbacks;
static uint32_t used;

bool linkr_amp_submit(const uint8_t *data, uint16_t count, uint8_t width,
	bool in_place, uint8_t short_k, uint8_t work_flags)
{
	struct linkr_amp_job *job = AMP_JOB;
	size_t len = (size_t)count * width;

	if (!data || width > 2U || len < 256U || len > sizeof(job->data)) {
		return false;
	}
	/* A late worker still owns the snapshot. Reclaim only after it publishes
	 * DONE; never overwrite a pending job from the next capture frame. */
	if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) {
		if (!late_pending || amp_state() != AMP_DONE) {
			return false;
		}
		__atomic_clear(&busy, __ATOMIC_RELEASE);
		late_pending = false;
		if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) {
			return false;
		}
	}
	uint32_t state = amp_state();

	if (state != AMP_READY && state != AMP_DONE) {
		__atomic_clear(&busy, __ATOMIC_RELEASE);
		return false;
	}
	/* Copy in words where possible. The source may be unaligned (DMA ring),
	 * therefore use memcpy for the individual words rather than dereferencing
	 * a cast pointer. */
	uint8_t *dst = job->data;
	while (len >= sizeof(uint32_t)) {
		memcpy(dst, data, sizeof(uint32_t));
		dst += sizeof(uint32_t);
		data += sizeof(uint32_t);
		len -= sizeof(uint32_t);
	}
	if (len != 0U) {
		memcpy(dst, data, len);
	}
	job->count = count;
	job->width = width;
	job->in_place = in_place;
	job->short_k = short_k;
	job->work_flags = work_flags;
	job->short_result = 0U;
	job->periodic_result = 0U;
	__atomic_fetch_add(&submitted, 1U, __ATOMIC_RELAXED);
	amp_publish(AMP_PENDING);
	return true;
}

bool linkr_amp_collect(size_t *result, size_t *short_result, size_t *periodic_result)
{
	/* Never spin waiting for CPU1. Late completions only touch its private
	 * copy and the next submission cannot overwrite a pending job.
	 */
	bool done = amp_state() == AMP_DONE;

	if (done) {
		*result = AMP_JOB->result;
		if (short_result != NULL) {
			*short_result = AMP_JOB->short_result;
		}
		if (periodic_result != NULL) {
			*periodic_result = AMP_JOB->periodic_result;
		}
	} else {
		__atomic_fetch_add(&fallbacks, 1U, __ATOMIC_RELAXED);
		late_pending = true;
		/* Keep ownership until CPU1 reaches AMP_DONE. The next submit call
		 * will reclaim that completed job before taking a new snapshot. */
		return false;
	}
	__atomic_clear(&busy, __ATOMIC_RELEASE);
	return done;
}

void linkr_amp_note_used(void)
{
	__atomic_fetch_add(&used, 1U, __ATOMIC_RELAXED);
}

#ifndef LINKR_AMP_HOST_TEST
static int cmd_amp(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
		shell_print(sh, "m33_1 state=%u submitted=%u completed=%u used=%u late=%u period=%u short=%u", amp_state(),
		    __atomic_load_n(&submitted, __ATOMIC_RELAXED),
		    __atomic_load_n(&AMP_JOB->completed, __ATOMIC_RELAXED),
		    __atomic_load_n(&used, __ATOMIC_RELAXED),
		    __atomic_load_n(&fallbacks, __ATOMIC_RELAXED), AMP_JOB->periodic_result,
		    AMP_JOB->short_result);
	return 0;
}
SHELL_CMD_REGISTER(amp, NULL, "Show Sigrok worker status.", cmd_amp);
#endif
