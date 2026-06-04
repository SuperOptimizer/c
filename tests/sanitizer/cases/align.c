int main(void){ char buf[16]; volatile char *cp = buf+1; int *ip = (int*)cp; return *ip; }
