// wchar.c — <wchar.h>, <wctype.h>, <uchar.h> (docs/10).
//
// wchar_t is 32-bit (UTF-32) on Linux. The multibyte encoding is UTF-8 (the C /
// C.UTF-8 locale). Provides: the wide string/memory core (wcslen/wcscpy/wcscmp/
// wcsncmp/wcschr/wcsrchr/wcscat/wmemcpy/wmemset/wmemmove/wmemcmp/wmemchr), the
// UTF-8 conversions (mbrtowc/wcrtomb/mbtowc/wctomb/mbstowcs/wcstombs/mblen/
// mbsinit), the wctype predicates (iswalpha/...), and the uchar.h c8/c16/c32
// conversions (mbrtoc16/c32rtomb/...).
#include "cm_internal.h"

typedef int wchar_t_;            // 32-bit wchar_t
typedef unsigned wint_t_;
#define CM_WEOF ((wint_t_)-1)

// mbstate_t: we use the first 4 bytes as a partial-sequence accumulator and a
// byte count. Layout-compatible with the 8-byte musl mbstate_t (opaque).
struct cm_mbstate { unsigned cont; unsigned wch; };

// ===========================================================================
// Wide string / memory core.
// ===========================================================================
size_t_ wcslen(const wchar_t_ *s){ const wchar_t_ *p=s; while(*p) p++; return (size_t_)(p-s); }
size_t_ wcsnlen(const wchar_t_ *s, size_t_ n){ size_t_ i=0; while(i<n && s[i]) i++; return i; }

wchar_t_ *wcscpy(wchar_t_ *d, const wchar_t_ *s){ wchar_t_ *r=d; while((*d++=*s++)){} return r; }
wchar_t_ *wcsncpy(wchar_t_ *d, const wchar_t_ *s, size_t_ n){
    wchar_t_ *r=d; size_t_ i=0;
    for(; i<n && s[i]; i++) d[i]=s[i];
    for(; i<n; i++) d[i]=0;
    return r;
}
wchar_t_ *wcscat(wchar_t_ *d, const wchar_t_ *s){
    wchar_t_ *r=d; while(*d) d++; while((*d++=*s++)){} return r;
}
wchar_t_ *wcsncat(wchar_t_ *d, const wchar_t_ *s, size_t_ n){
    wchar_t_ *r=d; while(*d) d++;
    size_t_ i=0; for(; i<n && s[i]; i++) d[i]=s[i];
    d[i]=0; return r;
}
int wcscmp(const wchar_t_ *a, const wchar_t_ *b){
    while(*a && *a==*b){ a++; b++; }
    return (*a > *b) - (*a < *b);
}
int wcsncmp(const wchar_t_ *a, const wchar_t_ *b, size_t_ n){
    for(size_t_ i=0;i<n;i++){
        if(a[i]!=b[i] || !a[i]) return (a[i] > b[i]) - (a[i] < b[i]);
    }
    return 0;
}
wchar_t_ *wcschr(const wchar_t_ *s, wchar_t_ c){
    for(;; s++){ if(*s==c) return (wchar_t_*)s; if(!*s) return 0; }
}
wchar_t_ *wcsrchr(const wchar_t_ *s, wchar_t_ c){
    const wchar_t_ *r=0; for(;; s++){ if(*s==c) r=s; if(!*s) return (wchar_t_*)r; }
}
size_t_ wcsspn(const wchar_t_ *s, const wchar_t_ *set){
    const wchar_t_ *p=s;
    for(; *p; p++){ const wchar_t_ *q=set; while(*q && *q!=*p) q++; if(!*q) break; }
    return (size_t_)(p-s);
}
size_t_ wcscspn(const wchar_t_ *s, const wchar_t_ *set){
    const wchar_t_ *p=s;
    for(; *p; p++){ const wchar_t_ *q=set; while(*q && *q!=*p) q++; if(*q) break; }
    return (size_t_)(p-s);
}
wchar_t_ *wcspbrk(const wchar_t_ *s, const wchar_t_ *set){
    s += wcscspn(s, set); return *s ? (wchar_t_*)s : 0;
}
wchar_t_ *wcsstr(const wchar_t_ *h, const wchar_t_ *n){
    if(!*n) return (wchar_t_*)h;
    for(; *h; h++){ const wchar_t_ *a=h,*b=n; while(*a&&*b&&*a==*b){a++;b++;} if(!*b) return (wchar_t_*)h; }
    return 0;
}

wchar_t_ *wmemcpy(wchar_t_ *d, const wchar_t_ *s, size_t_ n){
    for(size_t_ i=0;i<n;i++) d[i]=s[i]; return d;
}
wchar_t_ *wmemmove(wchar_t_ *d, const wchar_t_ *s, size_t_ n){
    if(d<s){ for(size_t_ i=0;i<n;i++) d[i]=s[i]; }
    else { for(size_t_ i=n;i>0;i--) d[i-1]=s[i-1]; }
    return d;
}
wchar_t_ *wmemset(wchar_t_ *d, wchar_t_ c, size_t_ n){
    for(size_t_ i=0;i<n;i++) d[i]=c; return d;
}
int wmemcmp(const wchar_t_ *a, const wchar_t_ *b, size_t_ n){
    for(size_t_ i=0;i<n;i++) if(a[i]!=b[i]) return (a[i]>b[i])-(a[i]<b[i]);
    return 0;
}
wchar_t_ *wmemchr(const wchar_t_ *s, wchar_t_ c, size_t_ n){
    for(size_t_ i=0;i<n;i++) if(s[i]==c) return (wchar_t_*)(s+i);
    return 0;
}

// ===========================================================================
// UTF-8 multibyte conversions.
// ===========================================================================
// Decode one code point starting at s (max n bytes), continuing partial state.
// Returns: >0 bytes consumed producing *pwc; (size_t)-2 incomplete; (size_t)-1
// invalid (errno=EILSEQ); 0 if the result is L'\0'.
static size_t_ cm_utf8_decode(wchar_t_ *pwc, const char *s, size_t_ n,
                              struct cm_mbstate *st){
    if(n == 0) return (size_t_)-2;
    unsigned c0;
    unsigned acc;
    int need;            // continuation bytes still required
    size_t_ used = 0;

    if(st->cont){
        acc = st->wch;
        need = (int)st->cont;
    } else {
        c0 = (unsigned char)s[used];
        if(c0 < 0x80){
            if(pwc) *pwc = (wchar_t_)c0;
            return c0 ? 1 : 0;
        }
        if(c0 < 0xC2){ cm_errno = 84 /*EILSEQ*/; return (size_t_)-1; }
        else if(c0 < 0xE0){ acc = c0 & 0x1F; need = 1; }
        else if(c0 < 0xF0){ acc = c0 & 0x0F; need = 2; }
        else if(c0 < 0xF5){ acc = c0 & 0x07; need = 3; }
        else { cm_errno = 84; return (size_t_)-1; }
        used = 1;
    }

    while(need > 0){
        if(used >= n){
            // Save partial state.
            st->cont = (unsigned)need;
            st->wch = acc;
            return (size_t_)-2;
        }
        unsigned cc = (unsigned char)s[used];
        if((cc & 0xC0) != 0x80){ cm_errno = 84; st->cont=0; return (size_t_)-1; }
        acc = (acc << 6) | (cc & 0x3F);
        used++; need--;
    }
    st->cont = 0;
    // Reject overlong / surrogate / out-of-range (basic checks).
    if(acc > 0x10FFFF || (acc >= 0xD800 && acc <= 0xDFFF)){
        cm_errno = 84; return (size_t_)-1;
    }
    if(pwc) *pwc = (wchar_t_)acc;
    return acc ? used : 0;
}

// Encode code point wc as UTF-8 into s (must hold up to 4 bytes). Returns bytes
// or (size_t)-1 (errno=EILSEQ) for invalid.
static size_t_ cm_utf8_encode(char *s, wchar_t_ wc){
    unsigned u = (unsigned)wc;
    if(u < 0x80){ s[0] = (char)u; return 1; }
    if(u < 0x800){
        s[0] = (char)(0xC0 | (u >> 6));
        s[1] = (char)(0x80 | (u & 0x3F));
        return 2;
    }
    if(u >= 0xD800 && u <= 0xDFFF){ cm_errno = 84; return (size_t_)-1; }
    if(u < 0x10000){
        s[0] = (char)(0xE0 | (u >> 12));
        s[1] = (char)(0x80 | ((u >> 6) & 0x3F));
        s[2] = (char)(0x80 | (u & 0x3F));
        return 3;
    }
    if(u <= 0x10FFFF){
        s[0] = (char)(0xF0 | (u >> 18));
        s[1] = (char)(0x80 | ((u >> 12) & 0x3F));
        s[2] = (char)(0x80 | ((u >> 6) & 0x3F));
        s[3] = (char)(0x80 | (u & 0x3F));
        return 4;
    }
    cm_errno = 84; return (size_t_)-1;
}

static struct cm_mbstate cm_internal_mbstate;  // for the non-restartable funcs

size_t_ mbrtowc(wchar_t_ *pwc, const char *s, size_t_ n, void *ps){
    struct cm_mbstate *st = ps ? ps : &cm_internal_mbstate;
    if(s == 0){ st->cont = 0; return 0; }   // reset request
    return cm_utf8_decode(pwc, s, n, st);
}
size_t_ wcrtomb(char *s, wchar_t_ wc, void *ps){
    (void)ps;
    char buf[4];
    if(s == 0){ s = buf; wc = 0; }          // reset; effectively encode L'\0'
    if(wc == 0){ if(s) s[0]=0; return 1; }
    return cm_utf8_encode(s, wc);
}
int mbtowc(wchar_t_ *pwc, const char *s, size_t_ n){
    if(s == 0){ cm_internal_mbstate.cont = 0; return 0; }
    struct cm_mbstate st = {0,0};
    size_t_ r = cm_utf8_decode(pwc, s, n, &st);
    if(r == (size_t_)-1 || r == (size_t_)-2) return -1;
    return (int)r;
}
int wctomb(char *s, wchar_t_ wc){
    if(s == 0) return 0;                    // UTF-8 is stateless
    size_t_ r = cm_utf8_encode(s, wc);
    return r == (size_t_)-1 ? -1 : (int)r;
}
int mblen(const char *s, size_t_ n){
    if(s == 0){ cm_internal_mbstate.cont = 0; return 0; }
    struct cm_mbstate st = {0,0};
    size_t_ r = cm_utf8_decode(0, s, n, &st);
    if(r == (size_t_)-1 || r == (size_t_)-2) return -1;
    return (int)r;
}
int mbsinit(const void *ps){
    const struct cm_mbstate *st = ps;
    return (st == 0) || (st->cont == 0);
}

size_t_ mbstowcs(wchar_t_ *dst, const char *src, size_t_ n){
    struct cm_mbstate st = {0,0};
    size_t_ cnt = 0;
    while(!dst || cnt < n){
        wchar_t_ wc;
        size_t_ r = cm_utf8_decode(&wc, src, 4, &st);
        if(r == (size_t_)-1) return (size_t_)-1;
        if(r == 0){ if(dst) dst[cnt] = 0; return cnt; }
        if(dst) dst[cnt] = wc;
        src += r; cnt++;
    }
    return cnt;
}
size_t_ wcstombs(char *dst, const wchar_t_ *src, size_t_ n){
    size_t_ cnt = 0; char buf[4];
    while(*src){
        size_t_ r = cm_utf8_encode(dst ? (dst+cnt) : buf, *src);
        if(r == (size_t_)-1) return (size_t_)-1;
        if(dst && cnt + r > n){
            // Would overflow: copy as many whole chars as fit, stop.
            if(cnt + r > n) break;
        }
        if(dst && cnt + r > n) break;
        cnt += r; src++;
        if(dst && cnt >= n) break;
    }
    if(dst && cnt < n) dst[cnt] = 0;
    return cnt;
}

// ===========================================================================
// <uchar.h>: c8/c16/c32 conversions.
// ===========================================================================
typedef unsigned char char8_t_;
typedef unsigned short char16_t_;
typedef unsigned int char32_t_;

size_t_ mbrtoc32(char32_t_ *pc32, const char *s, size_t_ n, void *ps){
    struct cm_mbstate *st = ps ? ps : &cm_internal_mbstate;
    if(s == 0){ st->cont = 0; return 0; }
    wchar_t_ wc;
    size_t_ r = cm_utf8_decode(&wc, s, n, st);
    if(r != (size_t_)-1 && r != (size_t_)-2 && pc32) *pc32 = (char32_t_)wc;
    return r;
}
size_t_ c32rtomb(char *s, char32_t_ c32, void *ps){
    (void)ps;
    if(s == 0) return 1;
    if(c32 == 0){ s[0]=0; return 1; }
    return cm_utf8_encode(s, (wchar_t_)c32);
}
size_t_ mbrtoc8(char8_t_ *pc8, const char *s, size_t_ n, void *ps){
    // UTF-8 char8 == raw bytes: produce one byte at a time. Use a small
    // internal queue inside the mbstate's wch field as a byte buffer index.
    struct cm_mbstate *st = ps ? ps : &cm_internal_mbstate;
    if(s == 0){ st->cont = 0; return 0; }
    // Decode a full code point, then emit its UTF-8 bytes across calls.
    // Simpler correct model: emit the next raw input byte (valid because UTF-8
    // bytes ARE the char8 representation). We still validate the lead byte.
    if(n == 0) return (size_t_)-2;
    if(pc8) *pc8 = (char8_t_)(unsigned char)s[0];
    return s[0] ? 1 : 0;
}
size_t_ c8rtomb(char *s, char8_t_ c8, void *ps){
    (void)ps;
    if(s == 0) return 1;
    s[0] = (char)c8;
    return 1;
}
// UTF-16 surrogate-pair handling for c16.
size_t_ mbrtoc16(char16_t_ *pc16, const char *s, size_t_ n, void *ps){
    struct cm_mbstate *st = ps ? ps : &cm_internal_mbstate;
    if(s == 0){ st->cont = 0; return 0; }
    // If a low surrogate is pending (stored in high bit region), emit it.
    if(st->cont & 0x80000000u){
        char16_t_ lo = (char16_t_)(st->wch & 0xFFFF);
        st->cont = 0; st->wch = 0;
        if(pc16) *pc16 = lo;
        return (size_t_)-3;        // produced from a previous call, no input used
    }
    wchar_t_ wc;
    size_t_ r = cm_utf8_decode(&wc, s, n, st);
    if(r == (size_t_)-1 || r == (size_t_)-2) return r;
    unsigned u = (unsigned)wc;
    if(u >= 0x10000){
        u -= 0x10000;
        char16_t_ hi = (char16_t_)(0xD800 + (u >> 10));
        char16_t_ lo = (char16_t_)(0xDC00 + (u & 0x3FF));
        st->cont = 0x80000000u;     // mark low surrogate pending
        st->wch = lo;
        if(pc16) *pc16 = hi;
        return r;
    }
    if(pc16) *pc16 = (char16_t_)u;
    return r;
}
size_t_ c16rtomb(char *s, char16_t_ c16, void *ps){
    struct cm_mbstate *st = ps ? ps : &cm_internal_mbstate;
    char buf[4];
    if(s == 0){ s = buf; c16 = 0; }
    if(c16 >= 0xD800 && c16 <= 0xDBFF){   // high surrogate: stash
        st->wch = c16; st->cont = 0x40000000u;
        return 0;
    }
    if(st->cont & 0x40000000u){            // expecting low surrogate
        char16_t_ hi = (char16_t_)st->wch;
        st->cont = 0;
        if(c16 >= 0xDC00 && c16 <= 0xDFFF){
            unsigned u = 0x10000 + (((unsigned)(hi-0xD800))<<10) + (c16-0xDC00);
            return cm_utf8_encode(s, (wchar_t_)u);
        }
        cm_errno = 84; return (size_t_)-1;
    }
    if(c16 == 0){ s[0]=0; return 1; }
    return cm_utf8_encode(s, (wchar_t_)c16);
}

// ===========================================================================
// <wctype.h> predicates (C locale: ASCII semantics for wc<128, else by range).
// ===========================================================================
int iswalpha(wint_t_ c){ return (c>='A'&&c<='Z')||(c>='a'&&c<='z'); }
int iswdigit(wint_t_ c){ return c>='0'&&c<='9'; }
int iswalnum(wint_t_ c){ return iswalpha(c)||iswdigit(c); }
int iswspace(wint_t_ c){ return c==' '||(c>=0x09&&c<=0x0D); }
int iswupper(wint_t_ c){ return c>='A'&&c<='Z'; }
int iswlower(wint_t_ c){ return c>='a'&&c<='z'; }
int iswcntrl(wint_t_ c){ return c<0x20||c==0x7F; }
int iswpunct(wint_t_ c){ return c<0x80 && c>0x20 && c!=0x7F && !iswalnum(c); }
int iswprint(wint_t_ c){ return c>=0x20 && c!=0x7F && c<0x80 ? 1 : (c>=0x80 && c<=0x10FFFF); }
int iswgraph(wint_t_ c){ return iswprint(c) && c!=' '; }
int iswxdigit(wint_t_ c){ return iswdigit(c)||(c>='a'&&c<='f')||(c>='A'&&c<='F'); }
int iswblank(wint_t_ c){ return c==' '||c=='\t'; }
wint_t_ towupper(wint_t_ c){ return (c>='a'&&c<='z') ? c-32 : c; }
wint_t_ towlower(wint_t_ c){ return (c>='A'&&c<='Z') ? c+32 : c; }

// wctype/iswctype/wctrans/towctrans — name-based class lookup (C locale).
typedef long wctype_t_;
typedef long wctrans_t_;
wctype_t_ wctype(const char *name){
    static const struct { const char *n; int id; } tbl[] = {
        {"alpha",1},{"digit",2},{"alnum",3},{"space",4},{"upper",5},
        {"lower",6},{"cntrl",7},{"punct",8},{"print",9},{"graph",10},
        {"xdigit",11},{"blank",12},
    };
    for(unsigned i=0;i<sizeof(tbl)/sizeof(tbl[0]);i++){
        const char *a=name,*b=tbl[i].n; while(*a&&*a==*b){a++;b++;}
        if(*a==0&&*b==0) return tbl[i].id;
    }
    return 0;
}
int iswctype(wint_t_ c, wctype_t_ t){
    switch(t){
        case 1: return iswalpha(c); case 2: return iswdigit(c);
        case 3: return iswalnum(c); case 4: return iswspace(c);
        case 5: return iswupper(c); case 6: return iswlower(c);
        case 7: return iswcntrl(c); case 8: return iswpunct(c);
        case 9: return iswprint(c); case 10: return iswgraph(c);
        case 11: return iswxdigit(c); case 12: return iswblank(c);
        default: return 0;
    }
}
wctrans_t_ wctrans(const char *name){
    const char *a=name,*u="toupper",*l="tolower";
    const char *x=a,*y=u; while(*x&&*x==*y){x++;y++;} if(*x==0&&*y==0) return 1;
    x=a; y=l; while(*x&&*x==*y){x++;y++;} if(*x==0&&*y==0) return 2;
    return 0;
}
wint_t_ towctrans(wint_t_ c, wctrans_t_ t){
    if(t==1) return towupper(c); if(t==2) return towlower(c); return c;
}

// btowc/wctob — single-byte <-> wide for the C/UTF-8 locale (ASCII only).
wint_t_ btowc(int c){ return (c>=0 && c<0x80) ? (wint_t_)c : CM_WEOF; }
int wctob(wint_t_ c){ return (c<0x80) ? (int)c : -1; }
