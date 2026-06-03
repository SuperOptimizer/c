// stdio.c driver — printf conversions, snprintf truncation, float formatting,
// sscanf, file I/O+fseek/ftell; byte-identical vs musl.
#include <stdio.h>
#include <string.h>
#include <limits.h>

int main(void){
    char b[256];
    // integer conversions + flags/width/precision
    printf("[%d|%i|%u|%x|%X|%o]\n", -5, 42, 42u, 255, 255, 8);
    printf("[%5d|%-5d|%05d|%+d|% d|%#x|%#o]\n", 7, 7, 7, 7, 7, 255, 8);
    printf("[%ld|%lld|%zu|%zd|%p]\n", -100000L, -9000000000LL, (size_t)123, (ssize_t)-1, (void*)0);
    printf("[%c|%s|%.3s|%10.3s|%-10.3s|]\n", 'Q', "hello", "hello", "hello", "hello");
    printf("[%*d|%.*f]\n", 6, 3, 2, 3.14159);
    printf("[%d|%d|%d]\n", INT_MIN, INT_MAX, 0);
    printf("[%lld]\n", LLONG_MIN);
    printf("[%u]\n", UINT_MAX);

    // floats
    printf("[%f|%e|%g]\n", 3.14159, 3.14159, 3.14159);
    printf("[%.17g|%.17g|%.17g]\n", 0.1, 1.0/3.0, 2.0);
    printf("[%f|%g]\n", -0.0, 100000.0);
    printf("[%.0f|%.0f|%.0f|%.0f]\n", 0.5, 1.5, 2.5, 3.5);  // round-half-even
    printf("[%e|%E]\n", 12345.678, 0.0001234);
    printf("[%g|%g|%g]\n", 0.0001, 1000000.0, 0.000001);
    printf("[%#g|%#.3g]\n", 1.0, 2.0);
    printf("[%f|%e|%g]\n", 1.0/0.0, -1.0/0.0, 0.0/0.0);

    // snprintf truncation + return value
    int r=snprintf(b,10,"%s","abcdefghijklmnop");
    printf("snprintf ret=%d buf=[%s]\n", r, b);
    r=snprintf(b,sizeof b,"%d-%d",1,2); printf("snprintf2 ret=%d buf=[%s]\n", r, b);
    r=snprintf(NULL,0,"%d",12345); printf("snprintf-null ret=%d\n", r);

    // sprintf
    sprintf(b,"%05.2f",3.14159); printf("sprintf=[%s]\n", b);

    // sscanf
    int a1,a2; double f1; char s1[32];
    int c=sscanf("10 20 hello","%d %d %s",&a1,&a2,s1);
    printf("sscanf c=%d a=%d b=%d s=%s\n", c, a1, a2, s1);
    c=sscanf("3.14 0xff","%lf %x",&f1,&a1);
    printf("sscanf2 c=%d f=%g x=%d\n", c, f1, a1);
    c=sscanf("99","%*d%d",&a1); printf("sscanf-suppress c=%d\n", c);
    c=sscanf("  42","%d",&a1); printf("sscanf-ws c=%d v=%d\n", c, a1);

    // file I/O round trip in a temp file
    FILE *fp=fopen("/tmp/cm_stdio_test","w+");
    if(!fp){ printf("fopen FAIL\n"); return 1; }
    fputs("line one\n", fp);
    fprintf(fp, "num=%d\n", 77);
    fwrite("abcdef",1,6,fp);
    long pos=ftell(fp); printf("ftell=%ld\n", pos);
    fseek(fp,0,SEEK_SET);
    char ln[64]; fgets(ln,sizeof ln,fp); printf("read1=[%s]", ln);
    int ch=fgetc(fp); printf("fgetc=%c\n", ch); ungetc(ch,fp);
    fgets(ln,sizeof ln,fp); printf("read2=[%s]\n", ln);
    fseek(fp,-6,SEEK_END);
    fread(ln,1,6,fp); ln[6]=0; printf("tail=[%s]\n", ln);
    printf("feof=%d ferror=%d\n", feof(fp), ferror(fp));
    fclose(fp);

    // ===== Phase 3: EXACT huge-magnitude %f (bignum dtoa) =====
    printf("hf1[%f]\n", 1e300);
    printf("hf2[%f]\n", 1.7976931348623157e308);   // DBL_MAX
    printf("hf3[%.0f]\n", 1e308);
    printf("hf4[%f]\n", 123456789012345.6789);
    printf("hf5[%.20f]\n", 0.1);                     // exact binary expansion
    printf("hf6[%.30f]\n", 1.0/3.0);
    printf("hf7[%f]\n", 9007199254740993.0);         // 2^53+1 region
    printf("hf8[%.10f]\n", 2.2250738585072014e-308); // smallest normal
    printf("hf9[%.5f]\n", 4.9e-324);                  // smallest subnormal
    printf("hfA[%.2f %.2f %.2f]\n", 0.005, 0.015, 0.025); // round-half-even
    printf("hfB[%f]\n", -1e300);
    printf("hfC[%.0f]\n", 0.5);
    printf("hfD[%.0f]\n", 1.5);
    printf("hfE[%.0f]\n", 2.5);
    return 0;
}
