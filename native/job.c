// Runs one helper process per thread, feeds its stdin and reports its output as an event.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "events.h"

#define OUTPUT_LIMIT 65536
#ifndef LIMIT_MS
#define LIMIT_MS 60000 // a stuck helper must not leave the lock screen waiting forever
#endif
extern char **environ;

typedef struct {
    uint32_t id;
    pid_t pid;
    int in, out, status;
    size_t sent, got;
    char *input, output[OUTPUT_LIMIT + 1];
} Job;

static Job *current;

static int run(void *data) {
    Job *j = data;
    size_t at = 0;
    while (at < j->sent) {
        ssize_t n = write(j->in, j->input + at, j->sent - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        at += (size_t)n;
    }
    explicit_bzero(j->input, j->sent); // often a password
    free(j->input);
    close(j->in);
    char spill[512];
    bool overdue = false;
    Uint64 deadline = SDL_GetTicks() + LIMIT_MS;
    for (;;) {
        Uint64 now = SDL_GetTicks();
        struct pollfd ready = {j->out, POLLIN, 0};
        int n_ready = now < deadline ? poll(&ready, 1, (int)(deadline - now)) : 0;
        if (n_ready < 0 && errno == EINTR) continue;
        if (n_ready == 0) { overdue = true; break; }
        bool room = j->got < OUTPUT_LIMIT;
        ssize_t n = read(j->out, room ? j->output + j->got : spill, room ? OUTPUT_LIMIT - j->got : sizeof spill);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (room) j->got += (size_t)n;
    }
    close(j->out);
    int status = 0;
    pid_t reaped = 0;
    // A helper that closed its output still has to exit in time.
    while (!overdue && (reaped = waitpid(j->pid, &status, WNOHANG)) == 0) {
        if (SDL_GetTicks() >= deadline) overdue = true;
        else SDL_Delay(2);
    }
    if (overdue) {
        kill(j->pid, SIGKILL);
        while ((reaped = waitpid(j->pid, &status, 0)) < 0 && errno == EINTR) {}
    }
    // Zero means a password was accepted, so only a status we really collected may say so.
    j->status = reaped == j->pid && !overdue && WIFEXITED(status) ? WEXITSTATUS(status) : 255;
    SDL_Event e = {.user = {.type = SDL_EVENT_USER, .code = EVENT_JOB_DONE, .data1 = j}};
    if (!SDL_PushEvent(&e)) free(j);
    return 0;
}

// argv: arguments, each ending in NUL.
bool job_start(uint32_t id, const char *argv, size_t len, const char *input, size_t size) {
    char *args[32];
    int n = 0;
    if (!len || argv[len - 1]) return false;
    for (size_t i = 0, start = 0; i < len; i++) {
        if (argv[i]) continue;
        if (n == 31) return false;
        args[n++] = (char *)argv + start;
        start = i + 1;
    }
    args[n] = NULL;
    signal(SIGPIPE, SIG_IGN);
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC)) return false;
    if (pipe2(out, O_CLOEXEC)) { close(in[0]); close(in[1]); return false; }
    Job *j = calloc(1, sizeof *j);
    char *copy = malloc(size + 1);
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, in[0], 0);
    posix_spawn_file_actions_adddup2(&files, out[1], 1);
    bool ok = j && copy && posix_spawnp(&j->pid, args[0], &files, NULL, args, environ) == 0;
    posix_spawn_file_actions_destroy(&files);
    close(in[0]);
    close(out[1]);
    if (ok) {
        memcpy(copy, input, size);
        j->id = id;
        j->input = copy;
        j->sent = size;
        j->in = in[1];
        j->out = out[0];
        SDL_Thread *t = SDL_CreateThread(run, "job", j);
        if (t) { SDL_DetachThread(t); return true; }
        kill(j->pid, SIGKILL);
        waitpid(j->pid, NULL, 0);
    }
    close(in[1]);
    close(out[0]);
    free(copy);
    free(j);
    return false;
}

// Called by vp_wait when the event arrives.
void job_take(void *data) { free(current); current = data; }

uint32_t job_id(void) { return current ? current->id : 0; }
int job_status(void) { return current ? current->status : 255; }
const char *job_output(void) { return current ? current->output : ""; }
