#include <stdbool.h>
#include <stdint.h>

#if defined(__APPLE__) || defined(__linux__)
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>

extern void keel_task_cancel_current(void);
extern uint64_t keel_monotonic_now_ns(void);

// The fixture runs the armed task on an isolated single-carrier manager.
enum write_fault { NONE, INTERRUPT, SOCKET_ERROR };
static _Thread_local enum write_fault fault;
static _Thread_local uint64_t deadline;

bool dwu086_write_faults_available(void) { return true; }

void dwu086_arm_write_fault(int64_t deadline_ns) {
    fault = INTERRUPT;
    deadline = (uint64_t)deadline_ns;
}

void dwu086_arm_socket_error_with_late_cancel(void) { fault = SOCKET_ERROR; }

ssize_t send(int fd, const void *data, size_t length, int flags) {
    enum write_fault armed = fault;
    fault = NONE;
    if (armed == NONE) return sendto(fd, data, length, flags, NULL, 0);
    if (armed == SOCKET_ERROR) {
        // Let the real socket write fail before cancellation becomes visible.
        if (shutdown(fd, SHUT_WR) != 0) {
            perror("DWU-086 shutdown");
            abort();
        }
        ssize_t result = sendto(fd, data, length, flags, NULL, 0);
        int error = errno;
        if (result != -1 || error != EPIPE) {
            fprintf(stderr, "DWU-086 send returned %zd, errno %d\n", result, error);
            abort();
        }
        keel_task_cancel_current();
        errno = EPIPE;
        return result;
    }

    // EWOULDBLOCK sends the interrupted TLS or plaintext write to the reactor.
    if (deadline) {
        uint64_t now;
        while ((now = keel_monotonic_now_ns()) < deadline) {
            uint64_t remaining = deadline - now;
            struct timespec pause = {remaining / 1000000000, remaining % 1000000000};
            nanosleep(&pause, NULL);
        }
    } else {
        keel_task_cancel_current();
    }
    errno = EWOULDBLOCK;
    return -1;
}
#else
bool dwu086_write_faults_available(void) { return false; }
void dwu086_arm_write_fault(int64_t deadline_ns) { (void)deadline_ns; }
void dwu086_arm_socket_error_with_late_cancel(void) {}
#endif
