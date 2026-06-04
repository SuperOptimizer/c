int main(void){ volatile int a=2,b=3; int c=a+b; int d=c*2; int e=d/b; int arr[4]={0,1,2,3}; volatile int i=2; volatile int sh=3; int s=arr[i]<<sh; return (e+s-13); }
