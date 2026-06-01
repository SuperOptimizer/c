// Enum constants: sequential + explicit, used in switch with full coverage.
enum color { RED, GREEN = 5, BLUE };
int classify(enum color c) {
    switch (c) {
        case RED:   return 0;
        case GREEN: return 1;
        case BLUE:  return 2;
        default:    return -1;
    }
}
int main(void) { return classify(BLUE) + GREEN; }
