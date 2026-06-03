// errno.c — <errno.h> support.
//
// A single errno cell, exposed via __errno_location() (the musl/glibc ABI that
// the <errno.h> macro `errno` expands to). cmlibc is currently single-threaded
// for the self-host toolchain; when threads land this becomes __thread.
#include "cm_internal.h"

static int cm_errno_cell;

int *__errno_location(void){ return &cm_errno_cell; }

// Translate a raw kernel syscall return into the POSIX convention: kernel
// returns -errno in the range [-4095,-1] on failure.
long __cm_set_errno(long r){
    if(r < 0 && r > -4096){ *__errno_location() = (int)-r; return -1; }
    return r;
}
