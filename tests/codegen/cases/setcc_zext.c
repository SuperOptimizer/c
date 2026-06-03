// Regression guard for the x86-64 SETCC zero-extend miscompile that blocked
// self-host. A `bool` produced by a comparison is lowered as `setcc %al`,
// which writes ONLY the low byte; bits 8-63 keep whatever junk the register
// (or its spill slot) held. When that bool is then promoted to int — e.g. for
// `!b` (operand promoted to int, compared `== 0` at 32 bits) — and the value
// has been spilled across calls (heavy register pressure), the stale high bits
// make a *false* bool read as *true*, so `!b` returns 0 instead of 1.
//
// The original surfaced in int_lit_repr(): `is_u` (false) read as true, the
// signed-fit branch was skipped, and the literal `2` got width 64 instead of
// 32 — a downstream "overflow in constant expression". The fix zero-extends
// every SETCC result to a clean 32-bit 0/1.
//
// To force the spill, keep many longs live across an opaque call, recompute the
// bool, then branch on `!flag`. Expected program exit code: 42.
static int sink;
static int opaque(int x){ sink += x; return x; }

static int probe(unsigned long v) {
    // v's low byte is 0 but upper bytes are non-zero: exactly the shape that
    // made a sloppy `mov $0,%eax; mov slot,%r15d; cmp; sete` read garbage.
    long a = opaque(1), b = opaque(2), c = opaque(3), d = opaque(4);
    long e = opaque(5), f = opaque(6), g = opaque(7), h = opaque(8);
    int flag = (int)(v & 0xffu);          // == 0 for v whose low byte is zero
    int notflag = !flag;                  // must be 1 when flag == 0
    // keep the spilled longs live across the decision so `flag`/`notflag` spill
    long live = a + b + c + d + e + f + g + h;  // 36
    if (notflag) {                        // taken iff flag == 0 (the bug skipped it)
        return (int)(live + 6);           // 42
    }
    return -1;
}

int main(void) {
    // 0x12340500: low byte 0x00 -> flag 0 -> notflag 1 -> returns 42.
    return probe(0x12340500ul);
}
