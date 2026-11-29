typedef void (*Callback)(void);
static void fn1(void) {}
static void fn2(void) {}

int main(void) {
    Callback callbacks[2];
    callbacks[0] = fn1;
    callbacks[1] = fn2;
    callbacks[0]();
    callbacks[1]();
    return 0;
}
