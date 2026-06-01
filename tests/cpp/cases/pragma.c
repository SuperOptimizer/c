#define DO_PRAGMA(x) _Pragma(#x)
_Pragma("message \"hello\"")
DO_PRAGMA(GCC diagnostic push)
#pragma GCC unknown thing
