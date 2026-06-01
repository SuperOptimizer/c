int f(int c) {
    switch (c) {
        case 0 ... 9: return 1;
        case 'a' ... 'z': return 2;
        default: return 0;
    }
}
