#define LOG(fmt, ...) printf(fmt __VA_OPT__(,) __VA_ARGS__)
LOG("a")
LOG("a", 1)
LOG("a", 1, 2)
