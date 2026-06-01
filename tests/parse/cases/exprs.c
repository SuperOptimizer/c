int f(int a, int b, int c) {
    int r = a + b * c - (a << 2);
    r = a ? b : c;
    r = (a == b) && (b != c) || !a;
    r = a, b, c;
    int d = (int)(a + b);
    return r + d;
}
