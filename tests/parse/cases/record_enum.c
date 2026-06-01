struct S {
    int a : 3;
    unsigned b : 5;
    struct { int inner; };
    char *name;
};
union U { int i; float f; };
enum Color { RED, GREEN = 5, BLUE };
enum E : unsigned char { A, B };
