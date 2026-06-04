int main(void){ volatile int a[4]; volatile int i=6; a[i]=3; return a[i]; }
