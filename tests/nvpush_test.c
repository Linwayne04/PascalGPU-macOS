// nvpush_test: self-test of the PascalPost 0.40 native VM/push selectors (11..16).
// Usage: nvpush_test [--fault]   (--fault ends with a deliberate MMU fault: session needs reset)
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* PascalGPU >= 0.43.0 (same ABI as PascalPost 0.42); fall back to the old class name. */
static io_service_t pascal_service(void) {
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalGPU"));
  return s ? s : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalPost"));
}

static io_connect_t g;
static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   " __VA_ARGS__); else { printf("  FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static uint32_t hdr(uint32_t subc, uint32_t mthd, uint32_t n) { return 0x20000000u | (n << 16) | (subc << 13) | (mthd >> 2); }
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }

static kern_return_t call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout) {
    uint32_t n = nout;
    return IOConnectCallScalarMethod(g, sel, in, nin, out, &n);
}
struct seg { uint64_t va; uint32_t ndw, flags; };
static kern_return_t submit(const struct seg *s, uint32_t n, uint64_t *seq) {
    uint32_t one = 1;
    return IOConnectCallMethod(g, 15, NULL, 0, s, n * sizeof *s, seq, &one, NULL, NULL);
}
static uint64_t wait_seq(uint64_t seq, uint64_t ms) {
    uint64_t in[2] = { seq, ms }, st = 99;
    kern_return_t k = call(16, in, 2, &st, 1);
    return k ? 100 + (k & 0xff) : st;
}

int main(int argc, char **argv) {
    int fault = argc > 1 && !strcmp(argv[1], "--fault");
    io_service_t s = pascal_service();
    if (!s || IOServiceOpen(s, mach_task_self(), 0, &g)) { fprintf(stderr, "cannot open PascalGPU\n"); return 2; }
    IOObjectRelease(s);
    uint64_t st[4] = { 0 };
    call(9, NULL, 0, st, 4);
    printf("session %llu done %llu seq %llu reset %llu\n", st[0], st[1], st[2], st[3]);
    if (st[0] == 0) { uint64_t o[2]; kern_return_t k = call(6, NULL, 0, o, 2); printf("cp-open 0x%x session %llu\n", k, o[0]); }
    call(9, NULL, 0, st, 4);
    if (st[0] != 1) { fprintf(stderr, "session not open (%llu)\n", st[0]); return 2; }

    const uint64_t VA = 0x100000000ull, SZ = 0x10000;
    uint64_t in[4], out[2];
    in[0] = SZ; in[1] = 0;
    kern_return_t k = call(11, in, 2, out, 2);
    CHECK(!k, "bo-alloc 64 KiB -> 0x%x handle 0x%llx", k, out[0]);
    if (k) return 1;
    uint64_t h = out[0];
    mach_vm_address_t addr = 0; mach_vm_size_t msz = 0;
    k = IOConnectMapMemory64(g, (uint32_t)h, mach_task_self(), &addr, &msz, kIOMapAnywhere);
    CHECK(!k && msz == SZ, "map -> 0x%x size 0x%llx", k, msz);
    if (k) return 1;
    volatile uint32_t *m = (volatile uint32_t *)addr;
    int zero = 1;
    for (uint32_t i = 0; i < SZ / 4; i++) if (m[i]) zero = 0;
    CHECK(zero, "BO starts zeroed");

    // negative binds
    in[0] = h; in[1] = 0; in[2] = 0x500000; in[3] = 0x1000;
    CHECK(call(13, in, 4, NULL, 0) != KERN_SUCCESS, "bind into kernel VA rejected");
    in[2] = VA; in[3] = SZ + 0x1000;
    CHECK(call(13, in, 4, NULL, 0) != KERN_SUCCESS, "bind beyond BO rejected");
    in[2] = VA; in[3] = SZ;
    k = call(13, in, 4, NULL, 0);
    CHECK(!k, "vm-bind 0x%llx -> 0x%x", VA, k);
    if (k) return 1;
    CHECK(call(13, in, 4, NULL, 0) != KERN_SUCCESS, "overlapping bind rejected");
    {   /* 0.41: fifth argument = PTE kind, uncompressed kinds only */
        uint64_t kin[5] = { h, 0, VA + 0x40000000ull, 0x1000, 0x33 };
        CHECK(call(13, kin, 5, NULL, 0) != KERN_SUCCESS, "compressed/unknown PTE kind rejected");
        kin[4] = 0xfe;
        k = call(13, kin, 5, NULL, 0);
        CHECK(!k, "bind with kind 0xfe -> 0x%x", k);
        uint64_t uin[2] = { VA + 0x40000000ull, 0x1000 };
        CHECK(!call(14, uin, 2, NULL, 0), "unbind kind 0xfe range");
    }

    // A: host semaphore release from a user push buffer
    uint32_t w = 0;
    m[w++] = hdr(0, 0x10, 4); m[w++] = (uint32_t)((VA + 0x1000) >> 32); m[w++] = (uint32_t)(VA + 0x1000); m[w++] = 0x11223344; m[w++] = 2;
    struct seg sg = { VA, w, 0 };
    uint64_t seq = 0;
    k = submit(&sg, 1, &seq);
    uint64_t r = k ? 999 : wait_seq(seq, 2000);
    CHECK(!k && r == 0 && m[0x1000 / 4] == 0x11223344, "A host semaphore: submit 0x%x seq %llu wait %llu value 0x%08x", k, seq, r, m[0x1000 / 4]);

    // B: GR (compute class, subchannel 1) semaphore release
    uint32_t b0 = 0x200 / 4; w = b0;
    m[w++] = hdr(1, 0x1b00, 4); m[w++] = (uint32_t)((VA + 0x1010) >> 32); m[w++] = (uint32_t)(VA + 0x1010); m[w++] = 0x55667788; m[w++] = 0;
    sg = (struct seg){ VA + 0x200, w - b0, 0 };
    k = submit(&sg, 1, &seq);
    r = k ? 999 : wait_seq(seq, 2000);
    CHECK(!k && r == 0 && m[0x1010 / 4] == 0x55667788, "B GR semaphore: submit 0x%x wait %llu value 0x%08x", k, r, m[0x1010 / 4]);

    // C: several segments in one submit, executed in order
    struct seg ss[8];
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t o = (0x400 + i * 0x40) / 4; w = o;
        m[w++] = hdr(0, 0x10, 4); m[w++] = (uint32_t)((VA + 0x2000) >> 32); m[w++] = (uint32_t)(VA + 0x2000 + i * 0x10); m[w++] = 0xC0DE0000u | i; m[w++] = 2;
        ss[i] = (struct seg){ VA + o * 4, 5, 0 };
    }
    k = submit(ss, 8, &seq);
    r = k ? 999 : wait_seq(seq, 2000);
    int okc = !k && r == 0;
    for (uint32_t i = 0; i < 8; i++) okc &= m[(0x2000 + i * 0x10) / 4] == (0xC0DE0000u | i);
    CHECK(okc, "C 8 segments: submit 0x%x wait %llu", k, r);

    // D: 1000 submit+wait round trips
    sg = (struct seg){ VA, 5, 0 };
    double t0 = now_us();
    int okd = 1;
    for (uint32_t i = 0; i < 1000 && okd; i++) {
        m[3] = 0xD0000000u | i;
        okd = !submit(&sg, 1, &seq) && wait_seq(seq, 2000) == 0 && m[0x1000 / 4] == (0xD0000000u | i);
    }
    CHECK(okd, "D 1000 round trips: %.1f us each", (now_us() - t0) / 1000);

    // E: pipelined submits (no wait in between), then one wait
    t0 = now_us();
    int oke = 1;
    for (uint32_t i = 0; i < 200 && oke; i++) oke = !submit(&sg, 1, &seq);
    oke = oke && wait_seq(seq, 5000) == 0;
    CHECK(oke, "E 200 pipelined submits: %.1f us each", (now_us() - t0) / 200);

    // negative submits
    sg = (struct seg){ VA + SZ - 8, 4, 0 };
    CHECK(submit(&sg, 1, &seq) != KERN_SUCCESS, "segment past binding rejected");
    sg = (struct seg){ 0x501000, 4, 0 };
    CHECK(submit(&sg, 1, &seq) != KERN_SUCCESS, "segment in kernel VA rejected");
    sg = (struct seg){ VA, 5, 2 };
    CHECK(submit(&sg, 1, &seq) != KERN_SUCCESS, "unknown flags rejected");
    sg = (struct seg){ VA, 5, 1 };   /* 0.41: bit 0 = SYNC (no prefetch) */
    k = submit(&sg, 1, &seq);
    CHECK(!k && wait_seq(seq, 2000) == 0, "SYNC flag submit -> 0x%x", k);
    CHECK(wait_seq(seq + 1000, 10) >= 100, "wait on unsubmitted seq rejected");

    if (fault) {
        // F: release into an unbound user VA -> MMU fault -> status 2, session blocked
        w = 0x800 / 4;
        m[w++] = hdr(0, 0x10, 4); m[w++] = 2; m[w++] = 0; m[w++] = 1; m[w++] = 2;   // VA 0x2_0000_0000, unbound
        sg = (struct seg){ VA + 0x800, 5, 0 };
        k = submit(&sg, 1, &seq);
        r = k ? 999 : wait_seq(seq, 2000);
        call(9, NULL, 0, st, 4);
        CHECK(r == 2 && st[0] == 2, "F fault detected: wait %llu session %llu", r, st[0]);
    } else {
        in[0] = VA; in[1] = SZ;
        CHECK(!call(14, in, 2, NULL, 0), "vm-unbind");
        sg = (struct seg){ VA, 5, 0 };
        CHECK(submit(&sg, 1, &seq) != KERN_SUCCESS, "submit after unbind rejected");
    }
    IOConnectUnmapMemory64(g, (uint32_t)h, mach_task_self(), addr);
    in[0] = h;
    CHECK(!call(12, in, 1, NULL, 0), "bo-free");
    CHECK(call(12, in, 1, NULL, 0) != KERN_SUCCESS, "double free rejected");
    call(9, NULL, 0, st, 4);
    printf("session %llu done %llu\n%s (%d failures)\n", st[0], st[1], fails ? "FAILED" : "PASSED", fails);
    IOServiceClose(g);
    return fails ? 1 : 0;
}
