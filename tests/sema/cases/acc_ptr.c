// Pointer arithmetic: ptr+int, int+ptr, ptr-int, ptr-ptr, subscript.
int main(void) {
    int arr[8];
    int *p = arr;
    p = p + 3;
    p = 1 + p;
    p = p - 2;
    long n = p - arr;
    arr[2] = 7;
    int v = 2[arr];
    return (int)n + v + *p;
}
