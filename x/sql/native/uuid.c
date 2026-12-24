#include <stdatomic.h>
#include <stdint.h>

/*
 * A 48-bit millisecond and 12-bit sequence fit in one atomic word. Seed each
 * wall-clock tick in the lower half of the sequence space so at least 2048
 * positions are available before carrying into the next logical millisecond.
 * The UUID also carries 62 independent random bits supplied by the caller.
 */
int64_t keel_data_uuid_v7_next(int64_t unix_ms, uint64_t seed) {
    static _Atomic uint64_t last;
    const uint64_t base = ((uint64_t)unix_ms << 12) | (seed & UINT64_C(2047));
    const uint64_t maximum = (UINT64_C(1) << 60) - 1;
    uint64_t previous = atomic_load_explicit(&last, memory_order_relaxed);
    for (;;) {
        if (previous == maximum) {
            return -1;
        }
        const uint64_t next = (base >> 12) > (previous >> 12) ? base : previous + 1;
        if (atomic_compare_exchange_weak_explicit(
                &last, &previous, next, memory_order_relaxed, memory_order_relaxed)) {
            return (int64_t)next;
        }
    }
}

static _Thread_local uint64_t keel_data_sql_id_tls[2];

int64_t keel_data_sql_id_scratch(void) {
    return (int64_t)(uintptr_t)&keel_data_sql_id_tls[0];
}
