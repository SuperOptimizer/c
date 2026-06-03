// ctype.c driver — tally all predicates + toupper/tolower over 0..255 (C locale).
#include <stdio.h>
#include <ctype.h>
int main(void){
    int a=0,d=0,an=0,sp=0,up=0,lo=0,pu=0,cn=0,xd=0,pr=0,gr=0,bl=0;
    long su=0,sl=0;
    for(int c=0;c<256;c++){
        a+=!!isalpha(c); d+=!!isdigit(c); an+=!!isalnum(c); sp+=!!isspace(c);
        up+=!!isupper(c); lo+=!!islower(c); pu+=!!ispunct(c); cn+=!!iscntrl(c);
        xd+=!!isxdigit(c); pr+=!!isprint(c); gr+=!!isgraph(c); bl+=!!isblank(c);
        su+=toupper(c); sl+=tolower(c);
    }
    printf("alpha=%d digit=%d alnum=%d space=%d upper=%d lower=%d\n",a,d,an,sp,up,lo);
    printf("punct=%d cntrl=%d xdigit=%d print=%d graph=%d blank=%d\n",pu,cn,xd,pr,gr,bl);
    printf("sum-toupper=%ld sum-tolower=%ld\n", su, sl);
    // EOF handling
    printf("toupper(EOF)=%d tolower(EOF)=%d\n", toupper(-1), tolower(-1));
    return 0;
}
