// Scalar -> _Bool conversion must be "(x != 0)" / "(p != NULL)" per C23
// 6.3.2.2, NEVER a representation truncation. Regression guard for the
// lower_conv() bug where `_Bool b = x;` emitted `trunc to i1` (keeps only the
// low bit) and `_Bool b = ptr;` emitted `ptrtoint to i1`. Both are wrong for
// values whose low bits are zero — e.g. page-aligned mmap pointers, which the
// compiler's own arena uses, crashing the self-hosted cmcc.
//
// g(256) must be 1 (low 8 bits zero); h(page-aligned ptr) must be 1.
// Expected program exit code: 42.
static int g(int x){ _Bool b = x; return b; }                // value, not low bit
static int h(void *p){ _Bool b = p; return b; }              // ptr != NULL
int main(void){
    int acc = 0;
    acc += g(0)   == 0;   // 256 -> low byte 0, must still be true
    acc += g(256) == 1;
    acc += g(1)   == 1;
    acc += g(0x10000) == 1;
    acc += h((void*)0)        == 0;
    acc += h((void*)0x1000)   == 1;  // page-aligned, low 12 bits zero
    // acc must be 6 if all conversions correct; scale to 42 (=7*6).
    return acc * 7;
}
