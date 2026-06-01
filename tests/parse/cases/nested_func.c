int outer(int x) {
    int inner(int y) {
        return y * 2;
    }
    return inner(x) + 1;
}
