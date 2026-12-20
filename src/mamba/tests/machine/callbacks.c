#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef int32_t (*callback)(int32_t);
typedef callback (*factory)(bool);
typedef int32_t (*many_args)(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t);

#pragma pack(push, 1)
struct callback_table {
    uint8_t tag;
    callback apply;
    factory choose;
    double (*measure)(double, int8_t, uint16_t, bool);
    many_args sum;
};
#pragma pack(pop)

extern int32_t round_trip(struct callback_table *, callback, int32_t);

static int32_t twice(int32_t x) { return 2 * x; }
static callback select_callback(bool positive) { return positive ? twice : NULL; }
static double measure(double a, int8_t b, uint16_t c, bool flag) { return a + b + c + flag; }
static int32_t sum(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f, int32_t g, int32_t h, int32_t i, int32_t j) {
    return a + b + c + d + e + f + g + h + i + j;
}

int main(void) {
    // Populate the unaligned slots at run time. A Mach-O loader fixup
    // cannot represent a pointer at an odd offset in constant data.
    struct callback_table table = {0};
    table.tag = 7;
    table.choose = select_callback;
    table.measure = measure;
    table.sum = sum;
    if (round_trip(&table, twice, -42) != 1) return 10;
    table.apply = twice;
    int32_t rc = round_trip(&table, twice, -42);
    if (rc) return rc;
    if (table.tag != 7 || table.apply(41) != 42) return 11;
    if (table.choose(true) != table.apply || table.choose(false)(43) != 42) return 12;
    if (table.sum(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) != 55) return 13;
    return 0;
}
