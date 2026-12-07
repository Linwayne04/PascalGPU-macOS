// nvmulti_test: multi-client self-test of PascalPost >= 0.42 (per-client GPU address spaces on one channel).
// Usage: nvmulti_test            (session must be open: kextdev ready)
//  1 isolation   a second process cannot map/bind/free the first one's BO handle
//  2 same VA     both processes bind their own BO at the same GPU VA (separate address spaces)
//  3 concurrent  both run 2000 submit+wait loops at once; each must only ever see its own values
//  4 restore     segment-0 preamble (flag 2) runs on the first submit and after another client's
//                restoring submit, and is skipped otherwise
//  5 close       the child exits; the parent keeps working
//  6 limit       contexts beyond the kernel's limit are refused, and come back when closed
//  7 hold        (0.42 review) a submit with flag 4 (more batches follow) keeps other clients out
//                (Busy) until its last batch, and at most ~2 s if the last batch never comes; a later
//                continuation (flag 8) of a lapsed hold is refused with Aborted
// Also (0.42 review): a plain submit by another client invalidates our GR state, so our next
// restoring submit runs its preamble.
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* PascalGPU >= 0.43.0 (same ABI as PascalPost 0.42); fall back to the old class name. */
static io_service_t pascal_service(void) {
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalGPU"));
  return s ? s : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalPost"));
}

static int fails;
static const char *who = "parent";
#define CHECK(c, ...) do { if (c) printf("  ok   [%s] ", who); else { printf("  FAIL [%s] ", who); fails++; } \
                           printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static uint32_t hdr(uint32_t subc, uint32_t mthd, uint32_t n) { return 0x20000000u | (n << 16) | (subc << 13) | (mthd >> 2); }
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }

struct seg { uint64_t va; uint32_t ndw, flags; };
struct cl { io_connect_t c; uint64_t h; volatile uint32_t *m; };

static const uint64_t VA = 0x100000000ull, SZ = 0x10000;

static kern_return_t call(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout) {
    uint32_t n = nout;
    return IOConnectCallScalarMethod(c, sel, in, nin, out, &n);
}
static kern_return_t submit(io_connect_t c, const struct seg *s, uint32_t n, uint64_t *seq) {
    uint32_t one = 1;
    return IOConnectCallMethod(c, 15, NULL, 0, s, n * sizeof *s, seq, &one, NULL, NULL);
}
static uint64_t wait_seq(io_connect_t c, uint64_t seq, uint64_t ms) {
    uint64_t in[2] = { seq, ms }, st = 99;
    kern_return_t k = call(c, 16, in, 2, &st, 1);
    return k ? 100 + (k & 0xff) : st;
}
static io_connect_t open_conn(void) {
    io_connect_t c = 0;
    io_service_t s = pascal_service();
    if (!s) return 0;
    if (IOServiceOpen(s, mach_task_self(), 0, &c)) c = 0;
    IOObjectRelease(s);
    return c;
}
// BO of SZ bytes, CPU-mapped, bound at VA
static int setup(struct cl *x) {
    if (!(x->c = open_conn())) { CHECK(0, "open PascalGPU"); return 0; }
    uint64_t in[4] = { SZ, 0 }, out[2];
    kern_return_t k = call(x->c, 11, in, 2, out, 2);
    if (k) { CHECK(0, "bo-alloc -> 0x%x", k); return 0; }
    x->h = out[0];
    mach_vm_address_t a = 0; mach_vm_size_t msz = 0;
    k = IOConnectMapMemory64(x->c, (uint32_t)x->h, mach_task_self(), &a, &msz, kIOMapAnywhere);
    if (k) { CHECK(0, "map own BO -> 0x%x", k); return 0; }
    x->m = (volatile uint32_t *)a;
    uint64_t b[4] = { x->h, 0, VA, SZ };
    k = call(x->c, 13, b, 4, NULL, 0);
    CHECK(!k, "vm-bind own BO at 0x%llx -> 0x%x", VA, k);
    return !k;
}
// push at word offset `at`: host semaphore release of `val` to BO offset `dst`; returns words
static uint32_t sem_push(volatile uint32_t *m, uint32_t at, uint32_t dst, uint32_t val) {
    uint32_t w = at;
    m[w++] = hdr(0, 0x10, 4); m[w++] = (uint32_t)((VA + dst) >> 32); m[w++] = (uint32_t)(VA + dst); m[w++] = val; m[w++] = 2;
    return w - at;
}
static int loop(struct cl *x, uint32_t tag, int n, double *us) {
    double t0 = now_us();
    for (int i = 0; i < n; i++) {
        const uint32_t v = tag | (uint32_t)i;
        uint32_t w = sem_push(x->m, 0, 0x1000, v);
        struct seg sg = { VA, w, 0 };
        uint64_t seq = 0;
        kern_return_t k = submit(x->c, &sg, 1, &seq);
        uint64_t r = k ? 999 : wait_seq(x->c, seq, 2000);
        if (k || r || x->m[0x1000 / 4] != v) {
            CHECK(0, "loop %d: submit 0x%x wait %llu value 0x%08x (want 0x%08x)", i, k, r, x->m[0x1000 / 4], v);
            return 0;
        }
    }
    *us = (now_us() - t0) / n;
    return 1;
}
// [preamble (flag 2) -> 1 at 0x2000] + [main -> v at 0x1000]; returns whether the preamble ran
static int restoring_submit(struct cl *x, uint32_t v, int *ok) {
    x->m[0x2000 / 4] = 0;
    uint32_t wp = sem_push(x->m, 0x3000 / 4, 0x2000, 1);
    uint32_t wm = sem_push(x->m, 0x3100 / 4, 0x1000, v);
    struct seg sg[2] = { { VA + 0x3000, wp, 2 }, { VA + 0x3100, wm, 0 } };
    uint64_t seq = 0;
    kern_return_t k = submit(x->c, sg, 2, &seq);
    uint64_t r = k ? 999 : wait_seq(x->c, seq, 2000);
    *ok = !k && !r && x->m[0x1000 / 4] == v;
    return x->m[0x2000 / 4] == 1;
}
static kern_return_t flag_submit(struct cl *x, uint32_t v, uint32_t flags) {
    uint32_t w = sem_push(x->m, 0x3200 / 4, 0x1000, v);
    struct seg sg = { VA + 0x3200, w, flags };
    uint64_t seq = 0;
    kern_return_t k = submit(x->c, &sg, 1, &seq);
    if (!k) wait_seq(x->c, seq, 2000);
    return k;
}
static void plain_submit(struct cl *x, uint32_t v) { (void)flag_submit(x, v, 0); }

static void tok_send(int fd, uint64_t v) { if (write(fd, &v, sizeof v) != sizeof v) _exit(9); }
static uint64_t tok_recv(int fd) { uint64_t v = 0; if (read(fd, &v, sizeof v) != sizeof v) _exit(9); return v; }

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct cl p = { 0 };
    {   io_connect_t c = open_conn();
        if (!c) { fprintf(stderr, "cannot open PascalGPU\n"); return 2; }
        uint64_t st[4] = { 0 };
        call(c, 9, NULL, 0, st, 4);
        if (st[0] != 1) { fprintf(stderr, "session not open (%llu): run kextdev ready\n", st[0]); return 2; }
        IOServiceClose(c);
    }
    if (!setup(&p)) return 1;

    int to_c[2], to_p[2];
    if (pipe(to_c) || pipe(to_p)) return 2;
    pid_t pid = fork();
    if (pid == 0) {                                          // ---- child
        who = "child ";
        close(to_c[1]); close(to_p[0]);
        const uint64_t ph = tok_recv(to_c[0]);
        struct cl c = { 0 };
        if (!(c.c = open_conn())) { CHECK(0, "open"); _exit(1); }
        // 1 isolation: the parent's handle means nothing here
        mach_vm_address_t a = 0; mach_vm_size_t msz = 0;
        kern_return_t k = IOConnectMapMemory64(c.c, (uint32_t)ph, mach_task_self(), &a, &msz, kIOMapAnywhere);
        CHECK(k != KERN_SUCCESS, "1 map parent's BO handle refused (0x%x)", k);
        uint64_t b[4] = { ph, 0, VA + 0x100000, 0x1000 };
        CHECK(call(c.c, 13, b, 4, NULL, 0) != KERN_SUCCESS, "1 bind parent's BO handle refused");
        uint64_t fr[1] = { ph };
        CHECK(call(c.c, 12, fr, 1, NULL, 0) != KERN_SUCCESS, "1 free parent's BO handle refused");
        IOServiceClose(c.c);
        // 2 same VA in our own address space
        if (!setup(&c)) _exit(1);
        tok_send(to_p[1], 1);
        // 3 concurrent loops
        tok_recv(to_c[0]);
        double us = 0;
        CHECK(loop(&c, 0xC0000000u, 2000, &us), "3 2000 round trips concurrent with the parent: %.1f us each", us);
        tok_send(to_p[1], 2);
        // 4 restore: a restoring submit (takes GR state), then a plain one (does not)
        tok_recv(to_c[0]);
        int ok = 0;
        restoring_submit(&c, 0xC1, &ok);
        CHECK(ok, "4 restoring submit");
        tok_send(to_p[1], 3);
        tok_recv(to_c[0]);
        plain_submit(&c, 0xC2);
        tok_send(to_p[1], 4);
        // 7 hold
        tok_recv(to_c[0]);
        CHECK(!flag_submit(&c, 0xC3, 4), "7 held submit (more batches follow)");
        tok_send(to_p[1], 5);
        tok_recv(to_c[0]);
        CHECK(!flag_submit(&c, 0xC4, 8), "7 last batch (continuation, no hold flag) releases the hold");
        tok_send(to_p[1], 6);
        tok_recv(to_c[0]);
        CHECK(!flag_submit(&c, 0xC5, 4), "7 held submit that is never continued");
        tok_send(to_p[1], 7);
        tok_recv(to_c[0]);                                   // parent ran after the hold lapsed
        kern_return_t ck = flag_submit(&c, 0xC6, 8);
        CHECK(ck == kIOReturnAborted, "7 continuation after the hold lapsed is refused (0x%x)", ck);
        tok_send(to_p[1], 8);
        // 5 close: exit without freeing anything
        tok_recv(to_c[0]);
        _exit(fails ? 1 : 0);
    }
    close(to_c[0]); close(to_p[1]);
    tok_send(to_c[1], p.h);
    tok_recv(to_p[0]);                                       // child bound its BO at the same VA
    // 3 concurrent loops
    tok_send(to_c[1], 1);
    double us = 0;
    CHECK(loop(&p, 0xA0000000u, 2000, &us), "3 2000 round trips concurrent with the child: %.1f us each", us);
    tok_recv(to_p[0]);
    // 4 restore
    int ok = 0, ran;
    ran = restoring_submit(&p, 0xA1, &ok);
    CHECK(ok && ran, "4 preamble ran after the child's submits (ran %d ok %d)", ran, ok);
    ran = restoring_submit(&p, 0xA2, &ok);
    CHECK(ok && !ran, "4 preamble skipped on the next submit (ran %d ok %d)", ran, ok);
    tok_send(to_c[1], 2);
    tok_recv(to_p[0]);                                       // child: restoring submit
    ran = restoring_submit(&p, 0xA3, &ok);
    CHECK(ok && ran, "4 preamble ran after the child's restoring submit (ran %d ok %d)", ran, ok);
    tok_send(to_c[1], 3);
    tok_recv(to_p[0]);                                       // child: plain submit
    ran = restoring_submit(&p, 0xA4, &ok);
    CHECK(ok && ran, "4 preamble ran after the child's plain submit (ran %d ok %d)", ran, ok);
    ran = restoring_submit(&p, 0xA6, &ok);
    CHECK(ok && !ran, "4 preamble skipped on the next submit (ran %d ok %d)", ran, ok);
    // 7 hold
    tok_send(to_c[1], 4);
    tok_recv(to_p[0]);                                       // child holds the channel
    kern_return_t hk = flag_submit(&p, 0xA7, 0);
    CHECK(hk == kIOReturnBusy, "7 other client refused while held (0x%x)", hk);
    tok_send(to_c[1], 5);
    tok_recv(to_p[0]);                                       // child sent its last batch
    hk = flag_submit(&p, 0xA8, 0);
    CHECK(!hk, "7 accepted after the last batch (0x%x)", hk);
    tok_send(to_c[1], 6);
    tok_recv(to_p[0]);                                       // child holds and never continues
    double h0 = now_us();
    do hk = flag_submit(&p, 0xA9, 0); while (hk == kIOReturnBusy && now_us() - h0 < 5e6);
    double hms = (now_us() - h0) / 1e3;
    CHECK(!hk && hms > 1500 && hms < 3000, "7 abandoned hold expires (0x%x after %.0f ms)", hk, hms);
    tok_send(to_c[1], 7);
    tok_recv(to_p[0]);                                       // child's late continuation was refused
    // 5 close
    tok_send(to_c[1], 8);
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "5 child finished cleanly (status 0x%x)", status);
    CHECK(loop(&p, 0xA8000000u, 200, &us), "5 parent still works after the child closed: %.1f us each", us);
    ran = restoring_submit(&p, 0xA5, &ok);
    CHECK(ok && ran, "5 preamble ran (the child's plain submits invalidated our state) (ran %d ok %d)", ran, ok);
    ran = restoring_submit(&p, 0xAA, &ok);
    CHECK(ok && !ran, "5 preamble skipped once our state is back (ran %d ok %d)", ran, ok);

    // 6 context limit: open connections until a native call is refused
    io_connect_t extra[16]; int nx = 0, refused = 0;
    for (; nx < 16; nx++) {
        if (!(extra[nx] = open_conn())) break;
        uint64_t in[2] = { 0x1000, 0 }, out[2];
        if (call(extra[nx], 11, in, 2, out, 2) != KERN_SUCCESS) { refused = 1; nx++; break; }
    }
    CHECK(refused, "6 context limit reached after %d extra clients", refused ? nx - 1 : nx);
    for (int i = 0; i < nx; i++) if (extra[i]) IOServiceClose(extra[i]);
    io_connect_t again = open_conn();
    uint64_t in[2] = { 0x1000, 0 }, out[2];
    kern_return_t k = again ? call(again, 11, in, 2, out, 2) : 1;
    CHECK(again && !k, "6 contexts come back after closing (0x%x)", k);
    if (again) IOServiceClose(again);

    printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
    return fails ? 1 : 0;
}
