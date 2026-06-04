void *malloc(unsigned long);
int main(void){ char *p = malloc(16); p[20] = 1; return p[20]; }
