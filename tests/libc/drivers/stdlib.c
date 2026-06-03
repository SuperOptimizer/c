// stdlib.c driver — strtol family, atoi/atol, abs/div, qsort/bsearch, rand,
// allocator stress; all byte-identical vs musl.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

static int icmp(const void*a,const void*b){ int x=*(const int*)a,y=*(const int*)b; return (x>y)-(x<y); }

int main(void){
    char *e;
    struct { const char*s; int base; } cases[] = {
        {"123",10},{"-456",10},{"  +789",10},{"0x1F",16},{"0X1f",0},{"077",0},
        {"0b101",2},{"zz",36},{"  -0xFFx",0},{"99999999999999999999999",10},
        {"-99999999999999999999999",10},{"2147483647",10},{"2147483648",10},
        {"7fffffffffffffff",16},{"deadbeef",16},{"",10},{"+",10},{"  \t12ab",10},
    };
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++){
        errno=0; long v=strtol(cases[i].s,&e,cases[i].base);
        printf("strtol(%s,%d)=%ld end=+%ld errno=%d\n", cases[i].s, cases[i].base, v, (long)(e-cases[i].s), errno);
        errno=0; unsigned long uv=strtoul(cases[i].s,&e,cases[i].base);
        printf("strtoul(%s,%d)=%lu errno=%d\n", cases[i].s, cases[i].base, uv, errno);
        errno=0; long long llv=strtoll(cases[i].s,&e,cases[i].base);
        printf("strtoll(%s,%d)=%lld errno=%d\n", cases[i].s, cases[i].base, llv, errno);
        errno=0; unsigned long long ullv=strtoull(cases[i].s,&e,cases[i].base);
        printf("strtoull(%s,%d)=%llu errno=%d\n", cases[i].s, cases[i].base, ullv, errno);
    }
    printf("atoi=%d atol=%ld atoll=%lld\n", atoi("  -42xyz"), atol("987654321"), atoll("-12345678901"));
    printf("abs=%d labs=%ld llabs=%lld\n", abs(-7), labs(-100000L), llabs(-9000000000LL));
    div_t dv=div(17,5); printf("div %d %d\n", dv.quot, dv.rem);
    div_t dn=div(-17,5); printf("div-neg %d %d\n", dn.quot, dn.rem);
    ldiv_t lv=ldiv(-17L,5L); printf("ldiv %ld %ld\n", lv.quot, lv.rem);

    // qsort + bsearch (deterministic)
    int arr[]={5,3,8,1,9,2,7,4,6,0,5,3,3,9,1};
    int n=sizeof(arr)/sizeof(arr[0]);
    qsort(arr,n,sizeof(int),icmp);
    printf("sorted:"); for(int i=0;i<n;i++) printf(" %d",arr[i]); printf("\n");
    int key=7; int *f=bsearch(&key,arr,n,sizeof(int),icmp);
    printf("bsearch7=%d\n", f? *f : -999);
    key=100; printf("bsearch-miss=%d\n", bsearch(&key,arr,n,sizeof(int),icmp)==NULL);

    // rand determinism (cm has its own PRNG; just verify srand resets sequence)
    srand(12345); int r1=rand(), r2=rand();
    srand(12345); int r3=rand(), r4=rand();
    printf("rand-deterministic=%d in-range=%d\n", (r1==r3 && r2==r4), (r1>=0 && r1<=RAND_MAX));

    // allocator: alloc, write, realloc-grow, content preserved, free
    char *p=malloc(32); memset(p,'A',32);
    p=realloc(p,128);
    int ok=1; for(int i=0;i<32;i++) if(p[i]!='A') ok=0;
    printf("realloc-preserve=%d\n", ok);
    free(p);
    char *cz=calloc(16,4); int zero=1; for(int i=0;i<64;i++) if(cz[i]) zero=0;
    printf("calloc-zero=%d\n", zero); free(cz);
    void *ap=aligned_alloc(64,256); printf("aligned64=%d\n", ((unsigned long)ap & 63)==0); free(ap);
    return 0;
}
