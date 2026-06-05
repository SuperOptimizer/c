/* branchy.c — control-flow / branch-prediction / if-conversion / jump-threading
 * stress.  A state machine over a pseudo-random byte stream with many data-
 * dependent branches and a switch, so branch layout and if-conversion matter.
 * Deterministic checksum.  Self-contained. */
int printf(const char *, ...);

static unsigned rng(unsigned *s) {
    unsigned x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x;
    return x;
}

int main(void) {
    unsigned s = 0xC0FFEEu;
    unsigned long chk = 0;
    int state = 0;
    for (long r = 0; r < 4000000L; r++) {
        unsigned v = rng(&s);
        int c = (int)(v & 0xff);
        /* data-dependent branch thicket */
        if (c < 32) {
            state += (c & 1) ? 3 : -1;
        } else if (c < 96) {
            switch (c & 7) {
                case 0: state ^= 0x5; break;
                case 1: state += 2; break;
                case 2: state -= 7; break;
                case 3: state = (state << 1) | 1; break;
                case 4: state = ~state; break;
                case 5: state += (c > 64) ? 11 : -11; break;
                case 6: state ^= c; break;
                default: state -= 3; break;
            }
        } else if (c < 200) {
            for (int k = 0; k < (c & 3); k++)
                state = state * 31 + k;
        } else {
            state = (state & 1) ? state / 3 : state + c;
        }
        chk += (unsigned)state ^ (chk >> 3);
    }
    printf("%lu\n", chk);
    return 0;
}
