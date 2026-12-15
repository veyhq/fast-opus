/* test_ring.c — SPSC кільце: write/read, wrap, over/underflow, drop/clear. */
#include "../src/ring_buffer.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)

int main(void) {
    fo_ring r;
    fo_allocator a; memset(&a, 0, sizeof(a));
    if (fo_ring_init(&r, 2, FO_PCM_S16, 64, &a) != FO_OK) { fprintf(stderr, "init failed\n"); return 1; }

    int16_t in[128], out[128];
    for (int i = 0; i < 128; ++i) in[i] = (int16_t)i;

    CHECK(fo_ring_available_read(&r) == 0, "empty at start");
    CHECK(fo_ring_write(&r, in, 100) == 64, "write capped at capacity");
    CHECK(fo_ring_available_read(&r) == 64, "64 available after write");
    CHECK(fo_ring_available_write(&r) == 0, "full after write");

    memset(out, 0, sizeof(out));
    CHECK(fo_ring_read(&r, out, 100) == 64, "read capped at available");
    CHECK(memcmp(out, in, 64 * 2 * sizeof(int16_t)) == 0, "data integrity");
    CHECK(fo_ring_available_read(&r) == 0, "empty after read");

    /* wrap-around: write 40, read 40, write 40 (crosses boundary).
       Дані беруть із in + 48 (48..127 семплів — у межах масиву; старий
       тест читав in+80..in+159 за межами, що Windows ковтала мовчки,
       а GCC/ASan ловлять) */
    (void)fo_ring_write(&r, in, 40);
    (void)fo_ring_read(&r, out, 40);
    (void)fo_ring_write(&r, in + 48, 40);
    memset(out, 0, sizeof(out));
    CHECK(fo_ring_read(&r, out, 40) == 40, "wrap read amount");
    CHECK(memcmp(out, in + 48, 40 * 2 * sizeof(int16_t)) == 0, "wrap data");

    /* drop */
    (void)fo_ring_write(&r, in, 30);
    fo_ring_drop(&r, 10);
    CHECK(fo_ring_available_read(&r) == 20, "drop reduces available");

    /* clear */
    fo_ring_clear(&r);
    CHECK(fo_ring_available_read(&r) == 0, "clear empties");

    fo_ring_deinit(&r, &a);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_ring: OK\n");
    return 0;
}
