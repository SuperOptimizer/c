// C23 constexpr objects + auto type inference.
int main(void) {
    constexpr int N = 4 * 3;
    constexpr double K = 2.5 + 0.5;
    auto x = N + 1;
    auto y = K * 2;
    return (int)(x + (int)y);
}
