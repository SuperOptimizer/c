// signal.c driver — <signal.h> differential vs musl. Installs handlers, raises
// signals, verifies handler runs the right number of times in order; exercises
// signal()/sigaction()/sigprocmask()/sigsetops/SIG_IGN. Byte-identical vs musl.
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <string.h>

static volatile int usr1_count, usr2_count, last_sig;

static void h1(int s){ usr1_count++; last_sig = s; }
static void h2(int s){ usr2_count++; last_sig = s; }

int main(void){
    // sigsetops
    sigset_t set;
    sigemptyset(&set);
    printf("empty member10=%d\n", sigismember(&set, SIGUSR1));
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    printf("after add: usr1=%d usr2=%d int=%d\n",
        sigismember(&set,SIGUSR1), sigismember(&set,SIGUSR2), sigismember(&set,SIGINT));
    sigdelset(&set, SIGUSR2);
    printf("after del usr2: usr1=%d usr2=%d\n", sigismember(&set,SIGUSR1), sigismember(&set,SIGUSR2));
    sigfillset(&set);
    printf("fill: usr1=%d term=%d\n", sigismember(&set,SIGUSR1), sigismember(&set,SIGTERM));

    // signal() + raise()
    signal(SIGUSR1, h1);
    raise(SIGUSR1);
    raise(SIGUSR1);
    printf("usr1_count=%d last=%d\n", usr1_count, last_sig);

    // sigaction()
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = h2;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGUSR2, &sa, &old);
    raise(SIGUSR2);
    printf("usr2_count=%d last=%d\n", usr2_count, last_sig);

    // SIG_IGN: raising an ignored signal must not run any handler / not crash.
    signal(SIGUSR1, SIG_IGN);
    raise(SIGUSR1);
    printf("after IGN usr1_count=%d (unchanged)\n", usr1_count);

    // sigprocmask: block SIGUSR2, raise, then unblock and observe delivery.
    sigset_t block, oldmask;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR2);
    sigprocmask(SIG_BLOCK, &block, &oldmask);
    raise(SIGUSR2);                 // pending, handler not yet run
    printf("while blocked usr2_count=%d\n", usr2_count);
    sigprocmask(SIG_UNBLOCK, &block, NULL); // now delivered
    printf("after unblock usr2_count=%d\n", usr2_count);

    // restore default for SIGUSR2, check sigaction old retrieval
    struct sigaction cur;
    sigaction(SIGUSR2, NULL, &cur);
    printf("cur handler is h2? %d\n", cur.sa_handler == h2);
    return 0;
}
