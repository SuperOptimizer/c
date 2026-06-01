// Designated + compound initializers, nested aggregates, string init.
struct point { int x; int y; };
struct line  { struct point a; struct point b; };
int main(void) {
    struct point p = { .x = 1, .y = 2 };
    int arr[5] = { [0] = 9, [4] = 1, [2] = 3 };
    struct line l = { .a = { .x = 0, .y = 0 }, .b = { 5, 6 } };
    char msg[8] = "hello";
    int *cl = (int[3]){ 1, 2, 3 };
    return p.x + arr[0] + l.b.x + msg[0] + cl[1];
}
