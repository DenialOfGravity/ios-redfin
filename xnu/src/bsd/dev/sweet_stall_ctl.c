/*
 * redfin 1311: sysctls of the kernel stall detector (core and description: osfmk/arm64/sweet_stall.c).
 *   kern.sweet_stall        RW int, default 1 (boot-arg sweetstall): 1 detect + print "SWEET STALL:" dumps, 0 off
 *   kern.sweet_stall_test   WR int N (1-60): the test heartbeat stops for N s (overdue after 3 s: up to 4 test dumps)
 *   kern.sweet_stall_stats  RD string: timers, checks, episodes, dumps, pings, max overdue, watched heartbeat ages (ms)
 *   kern.sweet_stall_dump   WR int 1: one full dump (every watched heartbeat with its age) at the next 1 s check;
 *                           2: the same as a WDT bark dump (50 ms ping wait), a rehearsal of the bark path
 *   kern.sweet_stall_dbg    RW int mask, default 0xf: dump parts (1 per-CPU lines, 2 pings, 4 names, 8 UFS log kick)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern int sweet_stall_on;
extern int sweet_stall_cpu;
extern int sweet_stall_dbg;
extern int sweet_stall_set(int on);
extern int sweet_stall_test(int secs);
extern int sweet_stall_stats(char *buf, size_t len);
extern int sweet_stall_dump_req(int how);

static int
sysctl_sweet_stall SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, sweet_stall_on, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	return sweet_stall_set(value) == 0 ? 0 : ENXIO;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_stall, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_stall,
    "I", "redfin 1311: kernel stall detector, 1 = detect + print (default), 0 = off");

static int
sysctl_sweet_stall_test SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 1 || value > 60) {
		return EINVAL;
	}
	return sweet_stall_test(value) == 0 ? 0 : ENXIO;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_stall_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_stall_test,
    "I", "redfin 1311: write N = the test heartbeat goes stale for N s (checks the SWEET STALL print path)");

static int
sysctl_sweet_stall_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[600];
	int n = sweet_stall_stats(s, sizeof(s));
	if (n < 0) {
		n = 0;
	}
	if (n > (int)sizeof(s) - 1) {
		n = (int)sizeof(s) - 1;
	}
	return SYSCTL_OUT(req, s, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_stall_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_stall_stats, "A", "redfin 1311: stall detector counters");

SYSCTL_INT(_kern, OID_AUTO, sweet_stall_cpu, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_stall_cpu, 0,
    "SYS-12: stuck-core IPI probe detector (default 1 = on, 0 = off)");

SYSCTL_INT(_kern, OID_AUTO, sweet_stall_dbg, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_stall_dbg, 0,
    "redfin 1311: parts of a stall dump (default 0xf): 1 per-CPU lines, 2 pings, 4 thread/process names, 8 UFS log kick");

static int
sysctl_sweet_stall_dump SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 1 && value != 2) {
		return EINVAL;
	}
	return sweet_stall_dump_req(value) == 0 ? 0 : ENXIO;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_stall_dump, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_stall_dump,
    "I", "redfin 1311: write 1 = one full SWEET STALL dump (every watched heartbeat) at the next check, 2 = the same as a WDT bark dump");
