typedef void (*Callback)(void);
static void fn1(void) {}
static void fn2(void) {}

int main(void) {
    Callback callback = fn1;
    callback = fn2;
    callback();
    return 0;
}
