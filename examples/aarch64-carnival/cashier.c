#include <inttypes.h>
#include <stdio.h>

extern void run_checkout(uint64_t *frame);

int main(void) {
    // 帧的前四个槽依次为单价、数量、优惠券和配送费。
    uint64_t frame[256] = {1299, 3, 500, 200};
    run_checkout(frame);
    const uint64_t total = frame[4];
    puts("        CARNIVAL  /  今日小票");
    puts("  冰拿铁        3 × 12.99 元");
    puts("  优惠券            -5.00 元");
    puts("  配送费             2.00 元");
    puts("  包装费         3 × 0.30 元");
    puts("  --------------------------");
    printf("  实付              %" PRIu64 ".%02" PRIu64 " 元\n", total / 100, total % 100);
    return 0;
}
