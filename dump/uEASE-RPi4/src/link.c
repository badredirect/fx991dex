#define _POSIX_C_SOURCE 200809L
#include "link.h"

#include <errno.h>
#include <time.h>

uint64_t mono_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t mono_now_us(void)
{
	return mono_now_ns() / 1000u;
}

void mono_sleep_us(unsigned us)
{
	struct timespec ts = { .tv_sec = us / 1000000u, .tv_nsec = (long)(us % 1000000u) * 1000L };
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

void mono_spin_ns(uint64_t ns)
{
	if (!ns)
		return;
	uint64_t end = mono_now_ns() + ns;
	while (mono_now_ns() < end)
		;
}

uint64_t ssio_now_us(ssio_link *l)
{
	if (l->ops->now_us)
		return l->ops->now_us(l);
	return mono_now_us();
}

void ssio_sleep_us(ssio_link *l, unsigned us)
{
	if (l->ops->sleep_us)
		l->ops->sleep_us(l, us);
	else
		mono_sleep_us(us);
}

void ssio_close(ssio_link *l)
{
	if (l && l->ops->close)
		l->ops->close(l);
}
