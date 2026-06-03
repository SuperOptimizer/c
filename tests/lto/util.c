// LTO suite — util TU. Reads the shared global, and has its OWN file-local
// `local_scale` with a DIFFERENT body than main.c's — the merge must keep them
// distinct (deterministic local renaming), or the result is wrong.
extern int g_counter;            // state.c

static int local_scale(int x) {  // collides by name with main.c's static
    return x * 100;              // different body on purpose
}

int accumulate(int extra) {
    // local_scale is intentionally unused-for-value here beyond proving it is
    // a separate symbol; reference it so it isn't dropped before merge.
    int sink = local_scale(0);   // 0
    return g_counter + extra + sink;
}
