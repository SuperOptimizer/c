// Usual arithmetic conversions across mixed integer/floating types.
int main(void) {
    long  a = 1;
    int   b = 2;
    unsigned u = 3u;
    double d = 1.5;
    long   r1 = a + b;          // int -> long
    unsigned long r2 = a + u;   // long vs unsigned
    double r3 = d + b;          // int -> double
    int    r4 = b << 2;         // shift: left operand type
    int    r5 = (a > b) ? 1 : 0;
    return (int)(r1 + (long)r2 + (long)r3 + r4 + r5);
}
