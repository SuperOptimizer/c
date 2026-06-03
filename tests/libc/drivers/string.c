// string.c driver — full <string.h> battery, byte-identical vs musl.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static void dump(const char *tag, const void *p, size_t n){
    const unsigned char *b=p; printf("%s[", tag);
    for(size_t i=0;i<n;i++) printf("%02x", b[i]);
    printf("]\n");
}
int main(void){
    char buf[64];
    // memcpy / memmove (incl overlap both directions)
    char src[]="ABCDEFGHIJKLMNOP";
    memcpy(buf,src,17); dump("memcpy",buf,17);
    memmove(buf+2,buf,10); dump("memmove-fwd",buf,17);
    memcpy(buf,src,17); memmove(buf,buf+3,10); dump("memmove-bwd",buf,17);
    memset(buf,'x',8); dump("memset",buf,10);
    memset(buf,0,sizeof buf);

    printf("memcmp %d %d %d\n", memcmp("abc","abd",3)<0, memcmp("abc","abc",3), memcmp("abd","abc",3)>0);
    printf("memchr %ld\n", (long)((char*)memchr("hello",'l',5)-"hello"));
    printf("memchr-miss %d\n", memchr("hello",'z',5)==NULL);

    printf("strlen %zu %zu\n", strlen(""), strlen("hello world"));
    printf("strnlen %zu %zu\n", strnlen("hello",3), strnlen("hi",10));

    strcpy(buf,"copyme"); printf("strcpy %s\n", buf);
    memset(buf,'#',sizeof buf); strncpy(buf,"ab",6); dump("strncpy-pad",buf,8);
    strcpy(buf,"foo"); strcat(buf,"bar"); printf("strcat %s\n", buf);
    strcpy(buf,"foo"); strncat(buf,"barbaz",3); printf("strncat %s\n", buf);

    printf("strcmp %d %d %d\n", strcmp("a","b")<0, strcmp("a","a"), strcmp("b","a")>0);
    printf("strncmp %d %d\n", strncmp("abcX","abcY",3), strncmp("abc","abd",3)<0);

    printf("strchr %ld %d\n", (long)(strchr("hello",'l')-"hello"), strchr("hello",0)==strchr("hello",0));
    printf("strchr-nul %d\n", strchr("ab",0)==(char*)("ab")+2);
    printf("strrchr %ld\n", (long)(strrchr("hello",'l')-"hello"));
    printf("strstr %ld %d\n", (long)(strstr("abcdef","cd")-"abcdef"), strstr("abc","xy")==NULL);

    printf("strspn %zu strcspn %zu\n", strspn("aabbcc","ab"), strcspn("hello","lo"));
    printf("strpbrk %ld\n", (long)(strpbrk("hello","xl")-"hello"));

    // strtok (multiple empty fields)
    char t[]="a,,b,c,";
    char *save=t; char *tok;
    tok=strtok(t,","); while(tok){ printf("tok[%s]\n",tok); tok=strtok(NULL,","); }
    (void)save;

    char *d=strdup("duped"); printf("strdup %s\n", d); free(d);
    char *e=strndup("hello world",5); printf("strndup %s\n", e); free(e);

    // strerror for a few errnos
    for(int en=0;en<5;en++) printf("strerror(%d) nonnull=%d\n", en, strerror(en)!=NULL);

    // zero-length mem ops must be NOPs and return dst
    char z[4]="QQQ";
    printf("memcpy0 %d\n", memcpy(z,"X",0)==z);
    printf("memset0 %d\n", memset(z,'!',0)==z);
    printf("memmove0 %d\n", memmove(z,"X",0)==z);
    dump("z-untouched", z, 4);
    return 0;
}
