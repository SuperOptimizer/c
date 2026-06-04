void *malloc(unsigned long); void free(void*);
int main(void){ int *p = malloc(16); free(p); free(p); return 0; }
