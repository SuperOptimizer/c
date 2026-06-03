// locale.c driver — cm-vs-musl differential for <locale.h> (C / C.UTF-8).
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

int main(void){
    printf("query=[%s]\n", setlocale(LC_ALL, NULL));
    printf("setC=[%s]\n", setlocale(LC_ALL, "C"));
    printf("setPOSIX=[%s]\n", setlocale(LC_ALL, "POSIX"));
    printf("setUTF8=[%s]\n", setlocale(LC_CTYPE, "C.UTF-8"));
    char *bad = setlocale(LC_ALL, "xx_YY.bogus");
    printf("setbad=%d\n", bad==NULL);

    struct lconv *lc = localeconv();
    printf("decimal_point=[%s]\n", lc->decimal_point);
    printf("thousands_sep=[%s]\n", lc->thousands_sep);
    printf("grouping=[%s]\n", lc->grouping);
    printf("currency_symbol=[%s]\n", lc->currency_symbol);
    printf("frac_digits=%d\n", lc->frac_digits==CHAR_MAX);
    printf("p_sign_posn=%d\n", lc->p_sign_posn==CHAR_MAX);
    printf("positive_sign=[%s] neg=[%s]\n", lc->positive_sign, lc->negative_sign);
    return 0;
}
