/*
 * sapd-wrap.c: lightweight root wrapper for /var/local/sapd/sapd-ios.real.
 * Raises own active/inactive jetsam memory limit to 256 MB (iOS launchd
 * defaults unlabeled daemons to InactiveHard 6 MB, which kills Unicorn
 * CoreFP emulation during startup) before execing sapd-ios.real.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
#define MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES 7
#define MEMORYSTATUS_MEMLIMIT_ATTR_FATAL         0x1

typedef struct {
    int32_t  memlimit_active;
    uint32_t memlimit_active_attr;
    int32_t  memlimit_inactive;
    uint32_t memlimit_inactive_attr;
} sweet_memlimit_props_t;

#define SAPD_MEMLIMIT_MB 256
#define SAPD_REAL_BIN    "/var/local/sapd/sapd-ios.real"

int main(int argc, char **argv) {
    (void)argc;
    sweet_memlimit_props_t p = {
        SAPD_MEMLIMIT_MB, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL,
        SAPD_MEMLIMIT_MB, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL
    };
    (void)memorystatus_control(MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES, getpid(), 0, &p, sizeof(p));
    if (getenv("SAPD_HOME") == NULL) {
        setenv("SAPD_HOME", "/var/local/sapd/sapd-home", 1);
    }
    execv(SAPD_REAL_BIN, argv);
    _exit(127);
}
