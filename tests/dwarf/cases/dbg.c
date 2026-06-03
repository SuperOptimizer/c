// dbg.c — M8e DWARF gate fixture: params + locals + a loop.
// Exit code = add(7,35) + loopsum(10) = 42 + 45 = 87.
int add(int a, int b) {
    int sum = a + b;
    return sum;
}

int loopsum(int n) {
    int total = 0;
    for (int i = 0; i < n; i++) {
        total = total + i;
    }
    return total;
}

int main(void) {
    int x = add(7, 35);
    int y = loopsum(10);
    return x + y;
}
