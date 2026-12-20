#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <ucontext.h>
#include <unistd.h>

/* Adjacent generated instruction/RET pairs. The guest SIGILL handler
 * advances to RET when the selected CPU lacks an optional feature. */
extern const uint32_t probes[], probes_end[];
static volatile sig_atomic_t allocated;

static void invalid(int sig, siginfo_t* info, void* context) {
    ucontext_t* uc = context;
    uc->uc_mcontext.pc += sizeof(uint32_t);
    /* An authentication failure identifies an allocated AUT instruction. */
    allocated = info->si_code == ILL_ILLOPN;
}

int main(void) {
    struct sigaction sa = {.sa_sigaction = invalid, .sa_flags = SA_SIGINFO};
    if (sigaction(SIGILL, &sa, NULL)) {
        return 1;
    }
    size_t count = (probes_end - probes) / 2;
    for (size_t n = 0; n < count; n++) {
        void (*probe)(void) = (void (*)(void))(probes + n * 2);
        allocated = 1;
        probe();
        unsigned char val = allocated;
        if (write(1, &val, 1) != 1) {
            return 1;
        }
    }
    return 0;
}
