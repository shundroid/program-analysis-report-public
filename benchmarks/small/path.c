typedef void (*Callback)(void);
static void fn1(void) {}
static void fn2(void) {}

int main(int argc, char **argv) {
    const int A = argc > 1;
    Callback fnptr;

    if (A) {
        fnptr = fn1;
    } else {
        fnptr = fn2;
    }

    if (A) {
        fnptr();
    }
    return 0;
}
