// Failure cases for native/job.c. Built by job.sh with a short LIMIT_MS.
#include "../native/job.c"
#include <assert.h>
#include <stdio.h>

static int finish(const char *argv, size_t len, const char *input) {
    SDL_Event e;
    assert(job_start(7, argv, len, input, strlen(input)));
    do assert(SDL_WaitEventTimeout(&e, 5000)); while (e.type != SDL_EVENT_USER);
    job_take(e.user.data1);
    assert(job_id() == 7);
    return job_status();
}
#define RUN(argv, input) finish(argv, sizeof argv, input)

int main(void) {
    assert(SDL_Init(SDL_INIT_EVENTS));
    assert(RUN("cat", "secret") == 0 && !strcmp(job_output(), "secret"));
    assert(RUN("false", "") == 1);
    assert(RUN("sh\0-c\0kill -9 $$", "") == 255);
    assert(RUN("sleep\0""30", "") == 255); // stuck
    assert(RUN("sh\0-c\0sleep 30 & exit 0", "") == 255); // exits, but leaves its output open
    assert(RUN("sh\0-c\0exec >&-; exec sleep 30", "") == 255); // closes its output, but stays
    signal(SIGCHLD, SIG_IGN); // the kernel reaps, so no status can be collected
    assert(RUN("true", "") == 255);
    puts("PASS: a helper that dies, hangs or loses its status never counts as accepted.");
}
