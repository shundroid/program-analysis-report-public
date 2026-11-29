typedef void (*Callback)(void);
static void fn1(void) {}
static void fn2(void) {}

static Callback identity(Callback callback) {
    return callback;
}

int main(void) {
    Callback p = identity(fn1);
    Callback q = identity(fn2);
    p();
    q();
    return 0;
}
