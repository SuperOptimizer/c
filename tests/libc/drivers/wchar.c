// wchar.c driver — cm-vs-musl differential for <wchar.h>/<wctype.h>/<uchar.h>.
// Byte-identical expected (C locale, UTF-8). musl is the oracle.
#include <wchar.h>
#include <wctype.h>
#include <uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <locale.h>
#include <sys/types.h>

int main(void){
    // UTF-8 multibyte encoding (cm always uses UTF-8; musl decodes UTF-8 only in
    // a UTF-8 locale — its default C locale is byte/Latin-1).
    setlocale(LC_ALL, "C.UTF-8");
    // --- wide string core ---
    wchar_t a[64], b[64];
    wcscpy(a, L"hello");
    printf("wcslen=%zu\n", wcslen(a));
    wcscat(a, L" world");
    printf("wcscat=[%ls] len=%zu\n", a, wcslen(a));
    printf("wcscmp(eq)=%d\n", wcscmp(L"abc", L"abc"));
    printf("wcscmp(lt)=%d\n", wcscmp(L"abc", L"abd")<0);
    printf("wcscmp(gt)=%d\n", wcscmp(L"abd", L"abc")>0);
    printf("wcsncmp=%d\n", wcsncmp(L"abcXX", L"abcYY", 3));
    wcsncpy(b, L"abcdef", 4); b[4]=0;
    printf("wcsncpy=[%ls]\n", b);
    printf("wcschr=%ld\n", (long)(wcschr(a, L'w') - a));
    printf("wcsrchr=%ld\n", (long)(wcsrchr(a, L'o') - a));
    printf("wcsstr=%ld\n", (long)(wcsstr(a, L"world") - a));
    printf("wcsspn=%zu\n", wcsspn(L"aabbcc", L"ab"));
    printf("wcscspn=%zu\n", wcscspn(L"abcdef", L"de"));

    wchar_t m[8];
    wmemset(m, L'Z', 4); m[4]=0;
    printf("wmemset=[%ls]\n", m);
    wmemcpy(m, L"WXYZ", 4);
    printf("wmemcmp=%d %d\n", wmemcmp(m, L"WXYZ", 4), wmemcmp(m, L"WXYa", 4)<0);
    printf("wmemchr=%ld\n", (long)(wmemchr(m, L'Y', 4) - m));

    // --- UTF-8 mb<->wc round-trips ---
    // U+00E9 (é, 2 bytes), U+20AC (€, 3 bytes), U+1F600 (😀, 4 bytes), ASCII.
    const char *s = "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80Z";
    mbstate_t st; memset(&st,0,sizeof st);
    const char *p = s;
    wchar_t wc;
    size_t r;
    int idx=0;
    while(*p){
        r = mbrtowc(&wc, p, 4, &st);
        printf("mbrtowc[%d] r=%zd wc=U+%04X\n", idx++, (ssize_t)r, (unsigned)wc);
        p += r;
    }
    // wcrtomb back
    wchar_t cps[] = { 0x41, 0xE9, 0x20AC, 0x1F600, 0x5A, 0 };
    char out[32]; char *o=out;
    for(int i=0; cps[i]; i++){
        size_t n = wcrtomb(o, cps[i], &st);
        o += n;
    }
    *o=0;
    printf("wcrtomb_match=%d len=%ld\n", strcmp(out, s)==0, (long)(o-out));

    // mbstowcs / wcstombs round-trip
    wchar_t wbuf[16];
    size_t nw = mbstowcs(wbuf, s, 16);
    printf("mbstowcs=%zu\n", nw);
    char cbuf[32];
    size_t nc = wcstombs(cbuf, wbuf, 32);
    printf("wcstombs=%zu match=%d\n", nc, strcmp(cbuf, s)==0);

    // invalid sequence -> (size_t)-1, errno EILSEQ
    memset(&st,0,sizeof st);
    errno=0;
    r = mbrtowc(&wc, "\xFF\xFF", 2, &st);
    printf("mb_invalid r=%zd eilseq=%d\n", (ssize_t)r, errno==EILSEQ);

    // incomplete -> (size_t)-2
    memset(&st,0,sizeof st);
    r = mbrtowc(&wc, "\xE2\x82", 2, &st);  // 2 of 3 bytes of €
    printf("mb_incomplete r=%zd\n", (ssize_t)r);
    r = mbrtowc(&wc, "\xAC", 1, &st);      // finish it
    printf("mb_continue r=%zd wc=U+%04X\n", (ssize_t)r, (unsigned)wc);

    // mblen / mbtowc / wctomb
    printf("mblen=%d\n", mblen("\xE2\x82\xAC", 3));
    char wb[4]; int wn = wctomb(wb, 0x20AC);
    printf("wctomb=%d bytes=%02X%02X%02X\n", wn,
           (unsigned char)wb[0],(unsigned char)wb[1],(unsigned char)wb[2]);

    // --- uchar.h c32 ---
    char32_t c32; memset(&st,0,sizeof st);
    r = mbrtoc32(&c32, "\xF0\x9F\x98\x80", 4, &st);
    printf("mbrtoc32 r=%zd c32=U+%05X\n", (ssize_t)r, (unsigned)c32);
    char eb[4]; size_t en = c32rtomb(eb, 0x1F600, &st);
    printf("c32rtomb=%zu match=%d\n", en, memcmp(eb,"\xF0\x9F\x98\x80",4)==0);

    // --- wctype predicates ---
    printf("isw alpha=%d digit=%d space=%d upper=%d punct=%d xdigit=%d\n",
        iswalpha(L'q'), iswdigit(L'7'), iswspace(L' '),
        iswupper(L'Q'), iswpunct(L'!'), iswxdigit(L'f'));
    printf("tow upper=%lc lower=%lc\n", towupper(L'a'), towlower(L'Z'));
    wctype_t t = wctype("digit");
    printf("iswctype digit=%d %d\n", iswctype(L'5', t), iswctype(L'x', t));
    printf("btowc=%d wctob=%d\n", (int)btowc('K'), wctob(L'K'));

    return 0;
}
