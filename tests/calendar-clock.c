// clock_get_time() on the host's clocks: the system clock counts, and the calendar clock gives the time of day, the same
// as time(). Prints one PASS or FAIL line.
#include <mach/clock.h>
#include <mach/mach.h>
#include <stdio.h>
#include <time.h>

static kern_return_t read_clock(clock_id_t id, mach_timespec_t* time)
{
	clock_serv_t clock = MACH_PORT_NULL;
	kern_return_t kr = host_get_clock_service(mach_host_self(), id, &clock);
	if (kr == KERN_SUCCESS) {
		kr = clock_get_time(clock, time);
		mach_port_deallocate(mach_task_self(), clock);
	}
	return kr;
}

int main(void)
{
	mach_timespec_t system = { 0 }, calendar = { 0 };
	kern_return_t kr = read_clock(SYSTEM_CLOCK, &system);
	if (kr != KERN_SUCCESS || (system.tv_sec == 0 && system.tv_nsec == 0)) {
		printf("FAIL: the system clock gives %u.%09d (0x%x)\n", system.tv_sec, system.tv_nsec, kr);
		return 1;
	}
	time_t before = time(NULL);
	kr = read_clock(CALENDAR_CLOCK, &calendar);
	time_t after = time(NULL);
	// time() may read a coarser clock, up to a tick behind
	if (kr != KERN_SUCCESS || (time_t)calendar.tv_sec < before || (time_t)calendar.tv_sec > after + 1 ||
	    calendar.tv_nsec < 0 || calendar.tv_nsec >= (clock_res_t)NSEC_PER_SEC) {
		printf("FAIL: the calendar clock gives %u.%09d (0x%x), not %ld\n", calendar.tv_sec, calendar.tv_nsec, kr, (long)before);
		return 1;
	}
	printf("PASS: the calendar clock gives the time of day (%u.%09d)\n", calendar.tv_sec, calendar.tv_nsec);
	return 0;
}
