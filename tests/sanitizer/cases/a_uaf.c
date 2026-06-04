void *malloc(unsigned long); void free(void*);
int main(void){ int *p = malloc(4*8); free(p); return p[2]; }
