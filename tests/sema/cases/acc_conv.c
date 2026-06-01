// Implicit conversions inserted by sema: arg promotion, assignment, return.
double sum(double a, double b) { return a + b; }
long use(int x) {
    long r = x;          // int -> long (assignment)
    double d = sum(x, 2);// int -> double args
    return r + (long)d;  // return conversion
}
int main(void) { return (int)use(5); }
