void *malloc(unsigned long); void free(void*);
int main(void){ int *p=malloc(4*8); int s=0; for(int i=0;i<8;i++){ p[i]=i; s+=p[i]; } free(p); int a[4]={1,2,3,4}; for(int i=0;i<4;i++) s+=a[i]; return s-(28+10); }
