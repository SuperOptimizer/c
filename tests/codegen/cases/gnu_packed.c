struct __attribute__((packed)) S { char c; int i; };
int main(void){ struct S s; s.i = 0x41424344; return sizeof(struct S)==5 && s.i==0x41424344 ? 42 : 0; }
