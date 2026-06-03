// LTO suite — math TU. Small leaf functions that SHOULD be cross-module
// inlined into main() under -flto, then internalized + dead-stripped.
int square(int x) { return x * x; }
int cube(int x)   { return x * x * x; }
