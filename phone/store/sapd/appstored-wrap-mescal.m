/*
 * appstored-wrap-mescal (STR-13): DYLD wrapper for appstored.
 * Injects libmescal.dylib when present, otherwise execs appstored.real stock.
 */
#include <stdlib.h>
#include <unistd.h>

#define REAL_BIN "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored.real"
#define MESCAL_DYLIB "/var/local/sapd/libmescal.dylib"

int main(int argc, char **argv) {
    (void)argc;
    if (access(MESCAL_DYLIB, F_OK) == 0) {
        setenv("DYLD_INSERT_LIBRARIES", MESCAL_DYLIB, 1);
    }
    execv(REAL_BIN, argv);
    _exit(127);
}
