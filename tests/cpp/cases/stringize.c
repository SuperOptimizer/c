#define STR(x) #x
#define XSTR(x) STR(x)
#define VER 100
STR(a   b)
STR("quoted")
XSTR(VER)
