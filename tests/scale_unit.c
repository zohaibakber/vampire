#include <assert.h>
#include "../native/scale.h"

int main(void) {
    for (int scale = 120; scale <= 480; scale++) {
        assert(integer_scale(scale) * 120 >= scale && (integer_scale(scale) - 1) * 120 < scale);
        for (int n = 1; n <= 8192; n++) {
            assert(physical(-n, scale) == -physical(n, scale));
            assert(logical(physical(n, scale), scale) == n);
            int w = logical(n, scale);
            assert(physical(w, scale) >= n && physical(w - 1, scale) < n);
        }
    }
    assert(physical(1, 180) == 2 && physical(-1, 180) == -2);
}
