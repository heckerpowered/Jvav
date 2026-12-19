#include <assert.h>
#include <stdint.h>

int64_t calculate(int32_t a, int64_t b);
int64_t evaluate(int32_t n, int64_t a, int64_t b);
int64_t exchange(int32_t count, int64_t x, int64_t y);
int64_t forward(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, int32_t i, int32_t j, int64_t k, int32_t l, int64_t m);

static int reports;
static int64_t reported;

int64_t report(int64_t value) {
    ++reports;
    reported = value;
    return 3 * value - 17;
}

// The recursive Jvav helper has the same name and must stay local to its object.
int64_t factorial(int32_t n) {
    int64_t result = 1;
    for (int32_t i = 2; i <= n; ++i) result *= i;
    return result;
}

int64_t collect(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, int32_t i, int32_t j, int64_t k, int32_t l, int64_t m) {
    assert(a == 110000000011 && b == -130000000013);
    assert(c == 1 && d == 2 && e == 3 && f == 4 && g == 5 && h == 6);
    assert(i == 10 && j == -12 && k == 70000000007 && l == -9 && m == -80000000008);
    return k - m;
}

int main(void) {
    const int64_t x = 5000000007, y = -6000000009;
    for (int32_t n = -2; n <= 18; ++n) {
        reports = 0;
        int64_t sum = y + (n > 0 ? n * (n - 1) / 2 : 0);
        assert(calculate(n, y) == 3 * sum - 17);
        assert(reports == 1 && reported == sum);

        reports = 0;
        int64_t value = evaluate(n, x, y);
        if (n <= 0) {
            assert(value == (n < 0 ? x : y));
            assert(reports == 0);
        } else {
            int64_t product = factorial(n);
            assert(value == x - y + 4 * product - 17);
            assert(reports == 1 && reported == product);
        }

        assert(exchange(n, x, y) == (n > 0 && n % 2 ? y - x : x - y));
    }
    assert(calculate(100001, y) == 3 * (y + 5000050000) - 17);
    assert(forward(1, 2, 3, 4, 5, 6, 70000000007, -80000000008, -9, 10, 110000000011, -12, -130000000013) == 150000000015);
}
