// Attribute semantics: recognized attributes apply cleanly (gnu23).
[[deprecated]] int old_fn(void) { return 1; }
[[maybe_unused]] static int helper(int x) { return x; }
[[nodiscard]] int important(void) { return 42; }
int main(void) {
    int v = important();
    return v + helper(3);
}
