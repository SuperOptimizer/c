// time.c — <time.h>: proleptic-Gregorian, UTC. time/clock/clock_gettime,
// difftime, mktime, gmtime/localtime(_r), asctime/ctime, strftime (C locale),
// nanosleep, timespec_get. (TZ minimal: UTC only for now.)
//
// Calendar math uses Howard Hinnant's days<->civil algorithm (exact for the
// full int64 range, no table). musl-ABI-compatible struct tm/timespec layouts.
#include "cm_internal.h"

typedef long time_t_;
typedef long clock_t_;

// musl struct tm: tm_sec,min,hour,mday,mon,year,wday,yday,isdst (9 ints),
// then long __tm_gmtoff, const char *__tm_zone. 56 bytes on LP64.
struct cm_tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long __tm_gmtoff;
    const char *__tm_zone;
};

struct cm_timespec { time_t_ tv_sec; long tv_nsec; };

// --- days since 1970-01-01 from civil date (Hinnant). y/m/d are Gregorian. ---
static long days_from_civil(long y, unsigned m, unsigned d){
    y -= m <= 2;
    long era = (y >= 0 ? y : y-399) / 400;
    unsigned yoe = (unsigned)(y - era*400);
    unsigned doy = (153*(m + (m > 2 ? -3 : 9)) + 2)/5 + d-1;
    unsigned doe = yoe*365 + yoe/4 - yoe/100 + doy;
    return era*146097 + (long)doe - 719468;
}
// inverse: civil date from days-since-epoch.
static void civil_from_days(long z, long *yy, unsigned *mm, unsigned *dd){
    z += 719468;
    long era = (z >= 0 ? z : z-146096) / 146097;
    unsigned doe = (unsigned)(z - era*146097);
    unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    long y = (long)yoe + era*400;
    unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
    unsigned mp = (5*doy + 2)/153;
    unsigned d = doy - (153*mp+2)/5 + 1;
    unsigned m = mp + (mp < 10 ? 3 : -9);
    *yy = y + (m <= 2);
    *mm = m; *dd = d;
}

static struct cm_tm *gmtime_core(const time_t_ *tp, struct cm_tm *r){
    time_t_ t = *tp;
    long days = t / 86400;
    long rem = t % 86400;
    if(rem < 0){ rem += 86400; days -= 1; }
    r->tm_hour = (int)(rem / 3600);
    r->tm_min  = (int)(rem % 3600 / 60);
    r->tm_sec  = (int)(rem % 60);
    // weekday: 1970-01-01 was Thursday (4).
    int wd = (int)((days % 7 + 4) % 7); if(wd<0) wd+=7;
    r->tm_wday = wd;
    long y; unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    r->tm_year = (int)(y - 1900);
    r->tm_mon  = (int)m - 1;
    r->tm_mday = (int)d;
    // yday: days since Jan 1 of that year.
    long jan1 = days_from_civil(y, 1, 1);
    r->tm_yday = (int)(days - jan1);
    r->tm_isdst = 0;
    r->__tm_gmtoff = 0;
    r->__tm_zone = "UTC";
    return r;
}

struct cm_tm *gmtime_r(const time_t_ *tp, struct cm_tm *r){ return gmtime_core(tp, r); }
struct cm_tm *localtime_r(const time_t_ *tp, struct cm_tm *r){ return gmtime_core(tp, r); }

static struct cm_tm g_tm;
struct cm_tm *gmtime(const time_t_ *tp){ return gmtime_core(tp, &g_tm); }
struct cm_tm *localtime(const time_t_ *tp){ return gmtime_core(tp, &g_tm); }

time_t_ mktime(struct cm_tm *tm){
    // Normalize using field arithmetic; treat as UTC.
    long y = tm->tm_year + 1900;
    long mon = tm->tm_mon;
    // normalize months into [0,11]
    y += mon / 12; mon %= 12;
    if(mon < 0){ mon += 12; y -= 1; }
    long days = days_from_civil(y, (unsigned)mon + 1, 1) + (tm->tm_mday - 1);
    long secs = days * 86400 + tm->tm_hour*3600L + tm->tm_min*60L + tm->tm_sec;
    // write back normalized fields
    time_t_ t = secs;
    gmtime_core(&t, tm);
    return t;
}

double difftime(time_t_ a, time_t_ b){ return (double)(a - b); }

static const char *wday_abbr[7]={"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
static const char *wday_full[7]={"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
static const char *mon_abbr[12]={"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
static const char *mon_full[12]={"January","February","March","April","May","June","July","August","September","October","November","December"};

static char *u2(char *p, int v){ p[0]='0'+(v/10)%10; p[1]='0'+v%10; return p+2; }

// asctime_r: "Www Mmm dd hh:mm:ss yyyy\n\0" (26 bytes), exactly like musl.
char *asctime_r(const struct cm_tm *tm, char *buf){
    const char *w = (tm->tm_wday>=0 && tm->tm_wday<7) ? wday_abbr[tm->tm_wday] : "???";
    const char *m = (tm->tm_mon>=0 && tm->tm_mon<12) ? mon_abbr[tm->tm_mon] : "???";
    char *p = buf;
    p[0]=w[0];p[1]=w[1];p[2]=w[2];p[3]=' '; p+=4;
    p[0]=m[0];p[1]=m[1];p[2]=m[2];p[3]=' '; p+=4;
    // mday space-padded
    if(tm->tm_mday < 10){ *p++=' '; *p++='0'+tm->tm_mday; }
    else p=u2(p, tm->tm_mday);
    *p++=' ';
    p=u2(p, tm->tm_hour); *p++=':';
    p=u2(p, tm->tm_min);  *p++=':';
    p=u2(p, tm->tm_sec);  *p++=' ';
    long y = tm->tm_year + 1900;
    p[0]='0'+(int)(y/1000%10); p[1]='0'+(int)(y/100%10);
    p[2]='0'+(int)(y/10%10);   p[3]='0'+(int)(y%10); p+=4;
    *p++='\n'; *p='\0';
    return buf;
}
static char g_asc[26];
char *asctime(const struct cm_tm *tm){ return asctime_r(tm, g_asc); }
char *ctime_r(const time_t_ *t, char *buf){ struct cm_tm tmp; return asctime_r(gmtime_core(t,&tmp), buf); }
char *ctime(const time_t_ *t){ struct cm_tm tmp; return asctime_r(gmtime_core(t,&tmp), g_asc); }

// --- strftime (C locale) ---
static int g_strf_trunc;  // set when output was clipped at the buffer cap
static char *putn(char *o, char *end, long v, int width, char pad){
    char tmp[32]; int n=0; int neg = v<0;
    unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
    if(u==0) tmp[n++]='0';
    while(u){ tmp[n++]='0'+(int)(u%10); u/=10; }
    if(neg) tmp[n++]='-';
    while(n<width){ tmp[n++]=pad; }
    while(n>0){ if(o<end) *o++=tmp[--n]; else { g_strf_trunc=1; n--; } }
    return o;
}
static char *puts_(char *o, char *end, const char *s){
    while(*s){ if(o<end) *o++=*s++; else { g_strf_trunc=1; s++; } }
    return o;
}

size_t_ strftime(char *s, size_t_ max, const char *fmt, const struct cm_tm *tm){
    char *o = s;
    char *e = (max>0)? s+max-1 : s; // reserve last byte for NUL
    g_strf_trunc = 0;
    while(*fmt){
        if(*fmt != '%'){ if(o<e) *o++=*fmt; else g_strf_trunc=1; fmt++; continue; }
        fmt++;
        char buf[64];
        switch(*fmt){
            case '\0': goto done;
            case '%': o = puts_(o, e, "%"); break;
            case 'n': o = puts_(o, e, "\n"); break;
            case 't': o = puts_(o, e, "\t"); break;
            case 'a': o = puts_(o, e, (tm->tm_wday>=0&&tm->tm_wday<7)?wday_abbr[tm->tm_wday]:"?"); break;
            case 'A': o = puts_(o, e, (tm->tm_wday>=0&&tm->tm_wday<7)?wday_full[tm->tm_wday]:"?"); break;
            case 'b': case 'h': o = puts_(o, e, (tm->tm_mon>=0&&tm->tm_mon<12)?mon_abbr[tm->tm_mon]:"?"); break;
            case 'B': o = puts_(o, e, (tm->tm_mon>=0&&tm->tm_mon<12)?mon_full[tm->tm_mon]:"?"); break;
            case 'd': o = putn(o, e, tm->tm_mday, 2, '0'); break;
            case 'e': o = putn(o, e, tm->tm_mday, 2, ' '); break;
            case 'm': o = putn(o, e, tm->tm_mon+1, 2, '0'); break;
            case 'y': o = putn(o, e, (tm->tm_year+1900)%100, 2, '0'); break;
            case 'Y': o = putn(o, e, tm->tm_year+1900, 1, '0'); break;
            case 'C': o = putn(o, e, (tm->tm_year+1900)/100, 2, '0'); break;
            case 'H': o = putn(o, e, tm->tm_hour, 2, '0'); break;
            case 'I': { int h=tm->tm_hour%12; if(h==0)h=12; o=putn(o,e,h,2,'0'); } break;
            case 'M': o = putn(o, e, tm->tm_min, 2, '0'); break;
            case 'S': o = putn(o, e, tm->tm_sec, 2, '0'); break;
            case 'j': o = putn(o, e, tm->tm_yday+1, 3, '0'); break;
            case 'p': o = puts_(o, e, tm->tm_hour<12?"AM":"PM"); break;
            // (%P / lowercase am-pm is a glibc extension musl does not support.)
            case 'u': { int w=tm->tm_wday; o=putn(o,e,w==0?7:w,1,'0'); } break;
            case 'w': o = putn(o, e, tm->tm_wday, 1, '0'); break;
            case 'Z': o = puts_(o, e, tm->__tm_zone?tm->__tm_zone:"UTC"); break;
            case 'z': o = puts_(o, e, "+0000"); break;
            case 'D': { char *q=buf; q=u2(q,tm->tm_mon+1);*q++='/';q=u2(q,tm->tm_mday);*q++='/';q=u2(q,(tm->tm_year+1900)%100);*q='\0'; o=puts_(o,e,buf);} break;
            case 'F': { o=putn(o,e,tm->tm_year+1900,4,'0'); o=puts_(o,e,"-"); o=putn(o,e,tm->tm_mon+1,2,'0'); o=puts_(o,e,"-"); o=putn(o,e,tm->tm_mday,2,'0'); } break;
            case 'T': case 'X': { o=putn(o,e,tm->tm_hour,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_min,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_sec,2,'0'); } break;
            case 'R': { o=putn(o,e,tm->tm_hour,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_min,2,'0'); } break;
            case 'r': { int h=tm->tm_hour%12; if(h==0)h=12; o=putn(o,e,h,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_min,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_sec,2,'0'); o=puts_(o,e," "); o=puts_(o,e,tm->tm_hour<12?"AM":"PM"); } break;
            case 'c': { // "Www Mmm dd hh:mm:ss yyyy"
                o=puts_(o,e,(tm->tm_wday>=0&&tm->tm_wday<7)?wday_abbr[tm->tm_wday]:"?"); o=puts_(o,e," ");
                o=puts_(o,e,(tm->tm_mon>=0&&tm->tm_mon<12)?mon_abbr[tm->tm_mon]:"?"); o=puts_(o,e," ");
                o=putn(o,e,tm->tm_mday,2,' '); o=puts_(o,e," ");
                o=putn(o,e,tm->tm_hour,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_min,2,'0'); o=puts_(o,e,":"); o=putn(o,e,tm->tm_sec,2,'0');
                o=puts_(o,e," "); o=putn(o,e,tm->tm_year+1900,1,'0'); } break;
            case 'x': { char *q=buf; q=u2(q,tm->tm_mon+1);*q++='/';q=u2(q,tm->tm_mday);*q++='/';q=u2(q,(tm->tm_year+1900)%100);*q='\0'; o=puts_(o,e,buf);} break;
            // Unknown specifier: musl emits nothing for it. Match that.
            default: break;
        }
        fmt++;
    }
done:
    // musl: if the result (incl. NUL) does not fit, return 0 but leave the
    // partial bytes written (NUL-terminated at the cap).
    if(max==0) return 0;
    *o = '\0';
    if(g_strf_trunc) return 0;
    return (size_t_)(o-s);
}

// --- clock/time syscalls ---
int clock_gettime(int clk, struct cm_timespec *ts){
    return (int)set_errno(sc2(SYS_clock_gettime, clk, (long)ts));
}
time_t_ time(time_t_ *tp){
    struct cm_timespec ts;
    if(clock_gettime(0 /*CLOCK_REALTIME*/, &ts) < 0) return (time_t_)-1;
    if(tp) *tp = ts.tv_sec;
    return ts.tv_sec;
}
clock_t_ clock(void){
    struct cm_timespec ts;
    if(clock_gettime(2 /*CLOCK_PROCESS_CPUTIME_ID*/, &ts) < 0) return (clock_t_)-1;
    // CLOCKS_PER_SEC = 1000000
    return (clock_t_)(ts.tv_sec*1000000L + ts.tv_nsec/1000);
}
int nanosleep(const struct cm_timespec *req, struct cm_timespec *rem){
    return (int)set_errno(sc2(SYS_nanosleep, (long)req, (long)rem));
}
int timespec_get(struct cm_timespec *ts, int base){
    if(base != 1 /*TIME_UTC*/) return 0;
    if(clock_gettime(0, ts) < 0) return 0;
    return base;
}
