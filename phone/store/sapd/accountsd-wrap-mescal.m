/*
 * accountsd-wrap-mescal.m: persistent DYLD wrapper for accountsd.
 * Injects /var/local/sapd/libmescal.dylib alongside /var/local/fix_cansave.dylib
 * whenever /var/local/sapd/libmescal.dylib is present on disk.
 */
#include <stdlib.h>
#include <unistd.h>

extern char **environ;

static const char *DYLIB_BASE   = "/var/local/fix_cansave.dylib";
static const char *DYLIB_MESCAL = "/var/local/sapd/libmescal.dylib";
static const char *DYLIB_BOTH   = "/var/local/fix_cansave.dylib:/var/local/sapd/libmescal.dylib";
static const char *REAL_BIN     = "/System/Library/Frameworks/Accounts.framework/accountsd";

int main(int argc, char *argv[]) {
    (void)argc;
    if (access(DYLIB_MESCAL, R_OK) == 0) {
        setenv("DYLD_INSERT_LIBRARIES", DYLIB_BOTH, 1);
    } else {
        setenv("DYLD_INSERT_LIBRARIES", DYLIB_BASE, 1);
    }
    argv[0] = (char *)REAL_BIN;
    execve(REAL_BIN, argv, environ);
    _exit(127);
}
