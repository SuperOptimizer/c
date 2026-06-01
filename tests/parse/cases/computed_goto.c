int f(int n) {
    void *targets[2] = { &&one, &&two };
    goto *targets[n];
one:
    return 1;
two:
    return 2;
}
