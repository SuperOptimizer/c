// _BitInt arithmetic (C23).
int main(void) {
    _BitInt(20) a = 100000;
    _BitInt(20) b = 23456;
    _BitInt(20) c = a + b;
    _BitInt(40) wide = (_BitInt(40))c * 2;
    return (int)(wide & 255);
}
