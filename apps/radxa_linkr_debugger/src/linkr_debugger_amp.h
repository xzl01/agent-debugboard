/* SPDX-License-Identifier: LGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef LINKR_AMP_HOST_TEST
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#endif

/* Single outstanding job. Neither core ever borrows a capture/DMA pointer. */
enum linkr_amp_state { AMP_BOOT, AMP_READY, AMP_PENDING, AMP_DONE };
enum linkr_amp_work {
	LINKR_AMP_WORK_RLE = 1U << 0,
	LINKR_AMP_WORK_SHORT = 1U << 1,
	LINKR_AMP_WORK_PERIODIC = 1U << 2,
};

struct linkr_amp_job {
	uint32_t state;
	uint32_t completed;
	uint32_t result;
	uint16_t count;
	uint8_t width;
	uint8_t in_place;
	uint8_t short_k;
	uint8_t work_flags;
	uint32_t short_result;
	uint32_t periodic_result;
	uint8_t data[4096];
};

#ifdef LINKR_AMP_HOST_TEST
extern struct linkr_amp_job test_job;
#define AMP_JOB (&test_job)
#else
#define AMP_JOB ((struct linkr_amp_job *)DT_REG_ADDR(DT_NODELABEL(linkr_mailbox)))
BUILD_ASSERT(sizeof(struct linkr_amp_job) <= DT_REG_SIZE(DT_NODELABEL(linkr_mailbox)));
BUILD_ASSERT(__atomic_always_lock_free(sizeof(uint32_t), 0));
#endif

static inline uint32_t amp_state(void)
{
	return __atomic_load_n(&AMP_JOB->state, __ATOMIC_ACQUIRE);
}

static inline void amp_publish(uint32_t state)
{
	__atomic_store_n(&AMP_JOB->state, state, __ATOMIC_RELEASE);
#ifndef LINKR_AMP_HOST_TEST
	__asm__ volatile("dsb sy\nsev" ::: "memory");
#endif
}

bool linkr_amp_submit(const uint8_t *data, uint16_t count, uint8_t width,
	bool in_place, uint8_t short_k, uint8_t work_flags);
bool linkr_amp_collect(size_t *result, size_t *short_result, size_t *periodic_result);
void linkr_amp_note_used(void);
