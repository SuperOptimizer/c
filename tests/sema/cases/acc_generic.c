// _Generic selection by controlling-expression type.
#define type_name(x) _Generic((x), \
    int: 1, double: 2, char: 3, default: 0)
int main(void) {
    int i = 0; double d = 0.0; char c = 0;
    return type_name(i) + type_name(d) + type_name(c);
}
