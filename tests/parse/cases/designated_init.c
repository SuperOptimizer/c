struct P { int x, y; };
struct P pts[3] = { [0].x = 1, [1] = { .x = 2, .y = 3 } };
int arr[5] = { [2] = 9, [4] = 1 };
struct P q = (struct P){ .x = 5, .y = 6 };
