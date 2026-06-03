int main(void){
  void *tbl[3] = { &&A, &&B, &&C };
  int i = 0, sum = 0;
  goto *tbl[i];
A: sum += 1;
B: sum += 4;
C: sum += 37;
  return sum;
}
