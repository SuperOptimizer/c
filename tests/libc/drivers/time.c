// time.c driver — <time.h> differential vs musl. Deterministic inputs only
// (no wall clock): gmtime/localtime round-trips, mktime normalization, leap
// years, asctime/ctime, strftime format grid. Byte-identical vs musl.
#include <stdio.h>
#include <time.h>
#include <string.h>

static void show(time_t t){
    struct tm tmv; gmtime_r(&t, &tmv);
    char buf[64];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S %a %b wday=%w yday=%j", &tmv);
    printf("t=%lld -> %s\n", (long long)t, buf);
}

int main(void){
    // Epoch and notable timestamps.
    time_t ts[] = {
        0, 1, -1, 86399, 86400, 951782400 /*2000-02-29*/, 1582934400,
        1234567890, -86400, 68169600 /*1972-02-29 leap*/, 1709251199 /*2024-02-29 end*/,
        1709251200, 4107542400LL /*2100-03-01 (not leap)*/, 32503680000LL /*3000*/,
    };
    for(unsigned i=0;i<sizeof ts/sizeof ts[0];i++) show(ts[i]);

    // gmtime field check on a known date.
    time_t t = 1700000000; // 2023-11-14 22:13:20 UTC
    struct tm *g = gmtime(&t);
    printf("fields y=%d mon=%d mday=%d h=%d m=%d s=%d wday=%d yday=%d isdst=%d\n",
        g->tm_year, g->tm_mon, g->tm_mday, g->tm_hour, g->tm_min, g->tm_sec,
        g->tm_wday, g->tm_yday, g->tm_isdst);

    // mktime round-trips: gmtime(t) -> mktime should recover t (UTC).
    for(unsigned i=0;i<sizeof ts/sizeof ts[0];i++){
        struct tm tmv; gmtime_r(&ts[i], &tmv);
        time_t back = mktime(&tmv);
        printf("rt t=%lld back=%lld %s\n", (long long)ts[i], (long long)back,
               back==ts[i] ? "OK" : "MISMATCH");
    }

    // mktime normalization: month/day overflow.
    struct tm n = {0};
    n.tm_year = 2023-1900; n.tm_mon = 13; n.tm_mday = 1; // month 13 -> Feb 2024
    time_t mn = mktime(&n);
    printf("norm mon13 -> y=%d mon=%d mday=%d t=%lld\n", n.tm_year+1900, n.tm_mon+1, n.tm_mday, (long long)mn);
    struct tm n2 = {0};
    n2.tm_year = 2024-1900; n2.tm_mon = 0; n2.tm_mday = 32; // Jan 32 -> Feb 1
    time_t mn2 = mktime(&n2);
    printf("norm day32 -> mon=%d mday=%d t=%lld\n", n2.tm_mon+1, n2.tm_mday, (long long)mn2);

    // asctime / ctime.
    time_t at = 1700000000;
    struct tm av; gmtime_r(&at, &av);
    printf("asctime=[%s]", asctime(&av));
    printf("ctime=[%s]", ctime(&at));

    // difftime.
    printf("difftime=%.1f\n", difftime(1000, 250));

    // strftime grid.
    struct tm sv; time_t st = 1583020800; /* 2020-03-01 leap-year boundary */ gmtime_r(&st, &sv);
    const char *fmts[] = {"%Y","%y","%C","%m","%d","%e","%H","%I","%M","%S","%p","%P",
        "%j","%a","%A","%b","%B","%u","%w","%D","%F","%T","%R","%r","%c","%x","%n%t%%","%Z","%z"};
    char buf[128];
    for(unsigned i=0;i<sizeof fmts/sizeof fmts[0];i++){
        strftime(buf, sizeof buf, fmts[i], &sv);
        printf("fmt[%s]=[%s]\n", fmts[i], buf);
    }
    // strftime truncation behavior.
    char small[6];
    size_t r = strftime(small, sizeof small, "%Y-%m-%d", &sv);
    printf("trunc r=%zu [%s]\n", r, small);
    return 0;
}
