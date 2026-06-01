int f(int n) {
    int s = 0;
    for (int i = 0; i < n; i++) s += i;
    while (s > 0) { s--; if (s == 3) break; else continue; }
    do { s++; } while (s < 5);
    switch (n) { case 1: s = 1; break; default: s = 0; }
    goto done;
done:
    return s;
}
