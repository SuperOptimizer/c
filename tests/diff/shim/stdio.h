#ifndef _CM_DIFF_STDIO_H
#define _CM_DIFF_STDIO_H
/* Minimal <stdio.h> shim for the differential harness.  yarpgen's driver only
 * needs printf + size_t; csmith's platform_main uses printf as well.  The real
 * symbols are resolved at link time (cmlibc for cm; host libc for the oracles),
 * so we only need correct declarations here. */
typedef unsigned long size_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
int printf(const char *, ...);
int puts(const char *);
int putchar(int);
#endif
