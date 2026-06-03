// LTO suite — shared mutable global, cross-module def.
int g_counter = 0;

void bump(int n) { g_counter += n; }
