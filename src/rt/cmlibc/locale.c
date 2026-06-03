// locale.c — <locale.h>: setlocale/localeconv for "C" and "C.UTF-8" (docs/10).
//
// cm supports exactly the C locale (and its UTF-8 variant, which differs only
// in multibyte encoding handled by wchar.c). localeconv() returns the fixed C
// locale lconv. setlocale() accepts "", "C", "POSIX", "C.UTF-8" and returns the
// canonical name; anything else fails (NULL), matching musl's minimal locale.
#include "cm_internal.h"

// LC_* category indices (musl/glibc values).
enum { CM_LC_CTYPE=0, CM_LC_NUMERIC=1, CM_LC_TIME=2, CM_LC_COLLATE=3,
       CM_LC_MONETARY=4, CM_LC_MESSAGES=5, CM_LC_ALL=6 };

struct cm_lconv {
    char *decimal_point;
    char *thousands_sep;
    char *grouping;
    char *int_curr_symbol;
    char *currency_symbol;
    char *mon_decimal_point;
    char *mon_thousands_sep;
    char *mon_grouping;
    char *positive_sign;
    char *negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    char int_p_cs_precedes;
    char int_p_sep_by_space;
    char int_n_cs_precedes;
    char int_n_sep_by_space;
    char int_p_sign_posn;
    char int_n_sign_posn;
};

#define CM_CHAR_MAX 127

static struct cm_lconv cm_C_lconv = {
    .decimal_point     = (char *)".",
    .thousands_sep     = (char *)"",
    .grouping          = (char *)"",
    .int_curr_symbol   = (char *)"",
    .currency_symbol   = (char *)"",
    .mon_decimal_point = (char *)"",
    .mon_thousands_sep = (char *)"",
    .mon_grouping      = (char *)"",
    .positive_sign     = (char *)"",
    .negative_sign     = (char *)"",
    .int_frac_digits   = CM_CHAR_MAX,
    .frac_digits       = CM_CHAR_MAX,
    .p_cs_precedes     = CM_CHAR_MAX,
    .p_sep_by_space    = CM_CHAR_MAX,
    .n_cs_precedes     = CM_CHAR_MAX,
    .n_sep_by_space    = CM_CHAR_MAX,
    .p_sign_posn       = CM_CHAR_MAX,
    .n_sign_posn       = CM_CHAR_MAX,
    .int_p_cs_precedes = CM_CHAR_MAX,
    .int_p_sep_by_space= CM_CHAR_MAX,
    .int_n_cs_precedes = CM_CHAR_MAX,
    .int_n_sep_by_space= CM_CHAR_MAX,
    .int_p_sign_posn   = CM_CHAR_MAX,
    .int_n_sign_posn   = CM_CHAR_MAX,
};

void *localeconv(void){ return &cm_C_lconv; }

// Canonical name we report. musl reports "C" for the plain C locale and
// echoes whatever name was set otherwise.
static char cm_locale_name[128] = "C";

static int cm_streq(const char *a, const char *b){
    while(*a && *a==*b){ a++; b++; }
    return *a==*b;
}

// musl accepts and echoes any locale name (it maps every locale to the C
// semantics, optionally UTF-8). We match that permissive behavior so the
// canonical-name string returned is byte-identical to musl.
char *setlocale(int category, const char *locale){
    if(locale == 0)              // query
        return cm_locale_name;
    if(category < 0 || category > CM_LC_ALL)
        return 0;
    // "" means "use environment"; with no LANG/LC_* set, that resolves to C.
    // "POSIX" canonicalizes to "C". Every other name is accepted verbatim
    // (musl behavior — it has no separate locale data, so any name is "C").
    if(locale[0]==0 || cm_streq(locale,"POSIX") || cm_streq(locale,"C")){
        cm_locale_name[0]='C'; cm_locale_name[1]=0;
    } else {
        size_t_ i=0;
        for(; locale[i] && i<sizeof(cm_locale_name)-1; i++)
            cm_locale_name[i]=locale[i];
        cm_locale_name[i]=0;
    }
    return cm_locale_name;
}
