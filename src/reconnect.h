#ifndef RECONNECT_H_
#define RECONNECT_H_

#include <stdbool.h>
#include <stdint.h>

#define HOST_CHECK_MS 3000U
#define RETRY_QUIET_MS 15000U

struct host_check {
	bool high_latency;
	bool watching;
	uint32_t started_ms;
	uint32_t first_adv_ms;
	bool saw_adv;
};

static inline bool host_check_start(struct host_check *check, uint32_t now, bool hid_ready,
				    bool input_seen)
{
	if (!check->high_latency || !hid_ready || input_seen) {
		check->watching = false;
		return false;
	}
	if (check->watching) {
		return false;
	}
	check->watching = true;
	check->started_ms = now;
	check->saw_adv = false;
	return true;
}

static inline bool host_check_active(const struct host_check *check, uint32_t now)
{
	return check->watching && check->high_latency && now - check->started_ms < HOST_CHECK_MS;
}

/* Require continued connectable advertising, not just a quiet HID link. */
static inline bool host_check_adv(struct host_check *check, uint32_t now)
{
	if (!host_check_active(check, now)) {
		return false;
	}
	if (!check->saw_adv) {
		check->first_adv_ms = now;
		check->saw_adv = true;
		return false;
	}
	/* 600 ms of advertising plus 500 ms for the first notification. */
	return now - check->first_adv_ms >= 1100U;
}

struct reconnect_retry {
	uint32_t last_seen_ms;
	uint8_t failures;
	bool pair_override_used;
};

static inline void reconnect_failed(struct reconnect_retry *retry, uint32_t now)
{
	retry->last_seen_ms = now;
	if (retry->failures < 2U) {
		retry->failures++;
	}
}

static inline bool reconnect_allowed(struct reconnect_retry *retry, uint32_t now, bool hids)
{
	if (now - retry->last_seen_ms >= RETRY_QUIET_MS) {
		*retry = (struct reconnect_retry){0};
	}
	retry->last_seen_ms = now;
	if (retry->failures < 2U) {
		retry->pair_override_used = hids;
		return true;
	}
	/* A repeated HIDS scan response must not cause an endless reconnect loop. */
	if (hids && !retry->pair_override_used) {
		retry->pair_override_used = true;
		return true;
	}
	return false;
}

#endif /* RECONNECT_H_ */
