#include <stdbool.h>
#include <stdint.h>

#if defined(__APPLE__) || defined(__linux__)
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

extern uint64_t keel_monotonic_now_ns(void);

static _Atomic int pong_block_armed;
static _Atomic uint64_t pong_block_until;
static _Atomic int64_t pong_block_hits;

bool dwu119_pong_faults_available(void) { return true; }

void dwu119_arm_pong_block(int64_t deadline_ns) {
    atomic_store(&pong_block_until, (uint64_t)deadline_ns);
    atomic_store(&pong_block_armed, 1);
}

void dwu119_disarm_pong_block(void) { atomic_store(&pong_block_armed, 0); }

int64_t dwu119_pong_block_hits(void) { return atomic_load(&pong_block_hits); }

ssize_t send(int fd, const void *data, size_t length, int flags) {
    if (atomic_load(&pong_block_armed) && length == 6 &&
        memcmp(data, "PONG\r\n", 6) == 0) {
        uint64_t now = keel_monotonic_now_ns();
        if (now < atomic_load(&pong_block_until)) {
            atomic_fetch_add(&pong_block_hits, 1);
            struct timespec pause = {0, 1000000};
            nanosleep(&pause, NULL);
            errno = EWOULDBLOCK;
            return -1;
        }
        atomic_store(&pong_block_armed, 0);
    }
    return sendto(fd, data, length, flags, NULL, 0);
}
#else
bool dwu119_pong_faults_available(void) { return false; }
void dwu119_arm_pong_block(int64_t deadline_ns) { (void)deadline_ns; }
void dwu119_disarm_pong_block(void) {}
int64_t dwu119_pong_block_hits(void) { return 0; }
#endif
