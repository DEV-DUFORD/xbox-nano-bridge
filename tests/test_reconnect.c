#include <assert.h>
#include <stdio.h>

#include "reconnect.h"

static void test_inactive_host(void)
{
	struct host_check check = {0};

	assert(!host_check_start(&check, 0, true, false));
	check.high_latency = true;
	assert(!host_check_start(&check, 100, false, false));
	assert(host_check_start(&check, 200, true, false));
	assert(!host_check_adv(&check, 250));
	assert(!host_check_adv(&check, 1349));
	assert(host_check_adv(&check, 1350));

	/* Input or a return to normal latency cancels even a partial check. */
	assert(!host_check_start(&check, 1400, true, true));
	assert(!host_check_adv(&check, 1500));
	assert(!host_check_start(&check, 1600, true, true));
	assert(host_check_start(&check, 1700, true, false));
	assert(!host_check_adv(&check, 1750));
	check.high_latency = false;
	assert(!host_check_start(&check, 1800, true, false));
	assert(!host_check_adv(&check, 2900));
}

static void test_idle_and_wraparound(void)
{
	struct host_check check = { .high_latency = true };
	uint32_t start = UINT32_MAX - 800U;

	assert(host_check_start(&check, start, true, false));
	assert(!host_check_adv(&check, start + 50U));
	/* Duplicate parameter requests must not extend the observation window. */
	assert(!host_check_start(&check, start + 2000U, true, false));
	assert(!host_check_adv(&check, start + 3000U));
	assert(!host_check_adv(&check, start + 5000U));
}

static void test_retry_burst(void)
{
	struct reconnect_retry a = {0};
	struct reconnect_retry b = {0};

	reconnect_failed(&a, 100);
	assert(reconnect_allowed(&a, 500, false));
	reconnect_failed(&a, 2000);
	assert(!reconnect_allowed(&a, 2500, false));
	assert(reconnect_allowed(&b, 3000, false));
	assert(!reconnect_allowed(&a, 3500, false));

	assert(reconnect_allowed(&a, 4000, true));
	reconnect_failed(&a, 5500);
	assert(!reconnect_allowed(&a, 6000, true));
	assert(!reconnect_allowed(&a, 20999, false));
	assert(reconnect_allowed(&a, 35999, false));
	reconnect_failed(&a, 37000);
	assert(reconnect_allowed(&a, 37500, true));
	reconnect_failed(&a, 39000);
	assert(!reconnect_allowed(&a, 39500, true));
}

int main(void)
{
	test_inactive_host();
	test_idle_and_wraparound();
	test_retry_burst();
	puts("Reconnect tests passed");
	return 0;
}
