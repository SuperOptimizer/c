int main(void){
  unsigned a = __builtin_bswap32(0x11223344u);
  int b = __builtin_popcount(0xFFu);
  return (a == 0x44332211u ? 34 : 0) + b;
}
