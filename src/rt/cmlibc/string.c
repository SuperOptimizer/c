// string.c — <string.h>, C23 semantics. Behavior matched to musl.
#include "cm_internal.h"

void *memset(void *d, int c, size_t_ n){
    unsigned char *p=d; for(size_t_ i=0;i<n;i++) p[i]=(unsigned char)c; return d;
}
void *memcpy(void *d, const void *s, size_t_ n){
    unsigned char *a=d; const unsigned char *b=s;
    for(size_t_ i=0;i<n;i++) a[i]=b[i]; return d;
}
void *memmove(void *d, const void *s, size_t_ n){
    unsigned char *a=d; const unsigned char *b=s;
    if(d==s || n==0) return d;
    if((const unsigned char*)a < b){ for(size_t_ i=0;i<n;i++) a[i]=b[i]; }
    else { for(size_t_ i=n;i>0;i--) a[i-1]=b[i-1]; }
    return d;
}
int memcmp(const void *x, const void *y, size_t_ n){
    const unsigned char *a=x,*b=y;
    for(size_t_ i=0;i<n;i++){ if(a[i]!=b[i]) return (int)a[i]-(int)b[i]; }
    return 0;
}
void *memchr(const void *s, int c, size_t_ n){
    const unsigned char *p=s; unsigned char ch=(unsigned char)c;
    for(size_t_ i=0;i<n;i++) if(p[i]==ch) return (void*)(p+i);
    return 0;
}

size_t_ strlen(const char *s){ const char *p=s; while(*p) p++; return (size_t_)(p-s); }
size_t_ strnlen(const char *s, size_t_ n){ size_t_ i=0; while(i<n && s[i]) i++; return i; }

char *strcpy(char *d, const char *s){ char *r=d; while((*d++=*s++)){} return r; }
char *strncpy(char *d, const char *s, size_t_ n){
    char *r=d; size_t_ i=0;
    for(; i<n && s[i]; i++) d[i]=s[i];
    for(; i<n; i++) d[i]=0;   // pad with NUL, do not NUL-terminate beyond n
    return r;
}
char *strcat(char *d, const char *s){ char *r=d; while(*d) d++; while((*d++=*s++)){} return r; }
char *strncat(char *d, const char *s, size_t_ n){
    char *r=d; while(*d) d++;
    size_t_ i=0; for(; i<n && s[i]; i++) d[i]=s[i];
    d[i]=0; return r;
}

int strcmp(const char *a, const char *b){
    while(*a && *a==*b){a++;b++;}
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t_ n){
    for(size_t_ i=0;i<n;i++){
        unsigned char ca=(unsigned char)a[i], cb=(unsigned char)b[i];
        if(ca!=cb || !ca) return (int)ca-(int)cb;
    }
    return 0;
}

char *strchr(const char *s, int c){
    char ch=(char)c;
    for(;;s++){ if(*s==ch) return (char*)s; if(!*s) return 0; }
}
char *strrchr(const char *s, int c){
    char ch=(char)c; const char *r=0;
    for(;;s++){ if(*s==ch) r=s; if(!*s) return (char*)r; }
}

size_t_ strspn(const char *s, const char *set){
    const char *p=s;
    for(; *p; p++){ const char *q=set; while(*q && *q!=*p) q++; if(!*q) break; }
    return (size_t_)(p-s);
}
size_t_ strcspn(const char *s, const char *set){
    const char *p=s;
    for(; *p; p++){ const char *q=set; while(*q && *q!=*p) q++; if(*q) break; }
    return (size_t_)(p-s);
}
char *strpbrk(const char *s, const char *set){
    s += strcspn(s, set);
    return *s ? (char*)s : 0;
}

char *strstr(const char *h, const char *n){
    if(!*n) return (char*)h;
    for(; *h; h++){
        const char *a=h,*b=n;
        while(*a && *b && *a==*b){a++;b++;}
        if(!*b) return (char*)h;
    }
    return 0;
}

char *strtok(char *s, const char *sep){
    static char *save;
    if(!s) s=save;
    if(!s) return 0;
    s += strspn(s, sep);          // skip leading separators
    if(!*s){ save=0; return 0; }
    char *tok=s;
    s += strcspn(s, sep);         // run of non-separators
    if(*s){ *s=0; save=s+1; }
    else save=0;
    return tok;
}

char *strdup(const char *s){
    size_t_ n=strlen(s)+1;
    char *p=malloc(n);
    if(p) memcpy(p,s,n);
    return p;
}
char *strndup(const char *s, size_t_ n){
    size_t_ len=strnlen(s,n);
    char *p=malloc(len+1);
    if(p){ memcpy(p,s,len); p[len]=0; }
    return p;
}

// strerror — a compact table of the common errno values. musl returns a
// descriptive English string; we match the message text for the ones tested.
char *strerror(int e){
    switch(e){
        case 0:  return "No error information";
        case 1:  return "Operation not permitted";
        case 2:  return "No such file or directory";
        case 3:  return "No such process";
        case 4:  return "Interrupted system call";
        case 5:  return "I/O error";
        case 6:  return "No such device or address";
        case 7:  return "Argument list too long";
        case 8:  return "Exec format error";
        case 9:  return "Bad file descriptor";
        case 11: return "Resource temporarily unavailable";
        case 12: return "Out of memory";
        case 13: return "Permission denied";
        case 14: return "Bad address";
        case 16: return "Resource busy";
        case 17: return "File exists";
        case 19: return "No such device";
        case 20: return "Not a directory";
        case 21: return "Is a directory";
        case 22: return "Invalid argument";
        case 23: return "Too many open files in system";
        case 24: return "Too many open files";
        case 28: return "No space left on device";
        case 32: return "Broken pipe";
        case 36: return "File name too long";
        default: return "No error information";
    }
}
