static void on_signal(void) {}
static void on_io(void) {}
struct Ops { void (*add)(void); };
static struct Ops signal_ops = { .add = on_signal };
static struct Ops io_ops = { .add = on_io };

void dispatch_signal(void) {
    signal_ops.add();
}
void dispatch_io(void) {
    io_ops.add();
}
