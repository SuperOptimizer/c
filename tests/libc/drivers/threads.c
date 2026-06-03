// threads.c driver — cm-vs-musl differential for <threads.h>.
// Output must be byte-identical between cm and musl (control-flow + final
// counts are deterministic; we never print addresses or tids).
#include <threads.h>
#include <stdio.h>
#include <stdatomic.h>

#define NT 4
#define ITERS 20000

static int counter;
static mtx_t cnt_mtx;
static atomic_int acounter;

static int worker_mtx(void *arg){
    (void)arg;
    for(int i=0;i<ITERS;i++){
        mtx_lock(&cnt_mtx);
        counter++;
        mtx_unlock(&cnt_mtx);
    }
    return 0;
}

static int worker_atomic(void *arg){
    (void)arg;
    for(int i=0;i<ITERS;i++)
        atomic_fetch_add(&acounter, 1);
    return 0;
}

static once_flag once = ONCE_FLAG_INIT;
static int once_runs;
static atomic_int once_observers;
static void once_init(void){ once_runs++; }
static int worker_once(void *arg){
    (void)arg;
    call_once(&once, once_init);
    atomic_fetch_add(&once_observers, 1);
    return 0;
}

static tss_t tkey;
static int worker_tss(void *arg){
    int v = (int)(long)arg;
    tss_set(tkey, (void*)(long)(v*7+1));
    long got = (long)tss_get(tkey);
    return (int)got;
}

int main(void){
    thrd_t th[NT];
    int res;

    // --- mutex-protected counter ---
    mtx_init(&cnt_mtx, mtx_plain);
    counter = 0;
    for(int i=0;i<NT;i++) thrd_create(&th[i], worker_mtx, 0);
    for(int i=0;i<NT;i++) thrd_join(th[i], &res);
    printf("mtx_counter=%d expect=%d\n", counter, NT*ITERS);

    // --- atomic counter ---
    atomic_store(&acounter, 0);
    for(int i=0;i<NT;i++) thrd_create(&th[i], worker_atomic, 0);
    for(int i=0;i<NT;i++) thrd_join(th[i], &res);
    printf("atomic_counter=%d expect=%d\n", atomic_load(&acounter), NT*ITERS);

    // --- call_once runs init exactly once ---
    atomic_store(&once_observers, 0);
    for(int i=0;i<NT;i++) thrd_create(&th[i], worker_once, 0);
    for(int i=0;i<NT;i++) thrd_join(th[i], &res);
    printf("once_runs=%d observers=%d\n", once_runs, atomic_load(&once_observers));

    // --- tss per-thread isolation: each thread gets back what it set ---
    tss_create(&tkey, 0);
    int ok = 1;
    for(int i=0;i<NT;i++) thrd_create(&th[i], worker_tss, (void*)(long)i);
    for(int i=0;i<NT;i++){ thrd_join(th[i], &res); if(res != i*7+1) ok=0; }
    printf("tss_isolation=%s\n", ok? "ok":"BAD");

    // --- single-thread join returns the worker's result value ---
    thrd_t one;
    thrd_create(&one, worker_tss, (void*)(long)5);
    thrd_join(one, &res);
    printf("join_result=%d\n", res);

    // --- recursive mutex depth ---
    mtx_t rm; mtx_init(&rm, mtx_recursive);
    mtx_lock(&rm); mtx_lock(&rm); mtx_lock(&rm);
    mtx_unlock(&rm); mtx_unlock(&rm);
    int trylocked_by_self = (mtx_trylock(&rm)==thrd_success); // same thread: re-enter ok
    mtx_unlock(&rm); mtx_unlock(&rm);
    printf("recursive_reenter=%d\n", trylocked_by_self);

    return 0;
}
