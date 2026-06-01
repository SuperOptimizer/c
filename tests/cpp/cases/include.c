#include "inc/header.h"
#include "inc/header.h"
int v = HEADER_VALUE;
#if __has_include("inc/header.h")
has_it
#endif
#if __has_include(<nonexistent_xyz.h>)
should_not_appear
#else
no_sys_header
#endif
