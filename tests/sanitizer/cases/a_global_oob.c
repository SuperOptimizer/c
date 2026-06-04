int g[4];
int main(void){ volatile int i=7; g[i]=5; return g[i]; }
