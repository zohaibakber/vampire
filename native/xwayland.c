#define _GNU_SOURCE
#include "xwayland.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/pidfd.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "generated/xwayland-shell.h"
#include "generated/xwayland-shell.c"

static struct wl_display *server;
static struct wl_event_loop *loop;
static struct wl_client *client;
static struct wl_listener gone;
static struct wl_event_source *watch[2], *ready, *death, *io, *nudge;
static int sockets[2] = {-1, -1}, wm = -1, status_fd = -1, pidfd = -1, prod = -1;
static pid_t pid;
static char name[16], path[64], lock[64];
static int failures;

static void remove_watch(struct wl_event_source **source) {
    if (*source) wl_event_source_remove(*source);
    *source = NULL;
}
static void release_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

bool x_client(struct wl_client *c) { return c == client; }

#include "xwm.c"

static void destroy(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static void set_serial(struct wl_client *c, struct wl_resource *r, uint32_t lo, uint32_t hi) {
    vp_x_serial((uintptr_t)wl_resource_get_user_data(r), ((uint64_t)hi << 32) | lo);
}
static const struct xwayland_surface_v1_interface role_impl = {set_serial, destroy};
static void get_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *s) {
    uint64_t key = vp_x_role(s);
    struct wl_resource *role = wl_resource_create(c, &xwayland_surface_v1_interface, 1, id);
    if (!role) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(role, &role_impl, (void *)(uintptr_t)key, NULL);
}
static const struct xwayland_shell_v1_interface shell_impl = {destroy, get_surface};
static void bind_shell(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    if (c != client) {
        wl_client_post_implementation_error(c, "private Xwayland shell");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &xwayland_shell_v1_interface, 1, id);
    if (!r) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(r, &shell_impl, NULL, NULL);
}
static bool visible(const struct wl_client *c, const struct wl_global *g, void *data) {
    return wl_global_get_interface(g) != &xwayland_shell_v1_interface || c == client;
}
static void disconnected(struct wl_listener *l, void *data) {
    wl_list_remove(&l->link);
    client = NULL;
    if (pid > 0) kill(pid, SIGTERM);
}
static void reset(void) {
    remove_watch(&ready);
    remove_watch(&death);
    remove_watch(&io);
    remove_watch(&nudge);
    release_fd(&prod);
    release_fd(&status_fd);
    release_fd(&wm);
    release_fd(&pidfd);
    if (client) wl_client_destroy(client);
    xwm_stop();
}
static int died(int fd, uint32_t mask, void *data) {
    bool running = io;
    waitpid(pid, NULL, WNOHANG);
    pid = 0;
    // The app that asked is still waiting, so a server that cannot start would be started forever.
    failures = running ? 0 : failures + 1;
    reset();
    if (failures == 3) {
        fprintf(stderr, "Xwayland does not start; X11 apps will not open\n");
        x_stop();
        return 0;
    }
    for (int i = 0; i < 2; i++)
        wl_event_source_fd_update(watch[i], WL_EVENT_READABLE);
    return 0;
}
static int started(int fd, uint32_t mask, void *data) {
    char buf[32];
    if (read(fd, buf, sizeof buf) > 0 && xwm_start(wm)) {
        remove_watch(&ready);
        release_fd(&status_fd);
    } else
        kill(pid, SIGKILL);
    return 0;
}
static int launch(int fd, uint32_t mask, void *data) {
    if (pid) return 0;
    int a[2] = {-1, -1}, b[2] = {-1, -1}, p[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, a) ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, b) || pipe2(p, O_CLOEXEC))
        goto out;
    int pass[] = {a[1], b[1], p[1], sockets[0], sockets[1]};
    char arg[5][32];
    for (int i = 0; i < 5; i++)
        snprintf(arg[i], 32, "%d", pass[i]);
    char assignment[64];
    snprintf(assignment, sizeof assignment, "WAYLAND_SOCKET=%s", arg[0]);
    // It stays 10 s after its last app. Quitting at once could catch an app that is just connecting.
    pid = fork();
    if (!pid) {
        for (int i = 0; i < 5; i++)
            fcntl(pass[i], F_SETFD, 0);
        execl("/usr/bin/env", "env", "-u", "DISPLAY", "-u", "WAYLAND_DISPLAY", assignment,
              "/usr/bin/Xwayland", name, "-rootless", "-terminate", "10", "-nolisten", "tcp", "-wm", arg[1],
              "-displayfd", arg[2], "-listenfd", arg[3], "-listenfd", arg[4], NULL);
        _exit(127);
    }
    if (pid < 0) {
        pid = 0;
        goto out;
    }
    pidfd = pidfd_open(pid, 0);
    death = wl_event_loop_add_fd(loop, pidfd, WL_EVENT_READABLE, died, NULL);
    if (!death) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        pid = 0;
        release_fd(&pidfd);
        goto out;
    }
    for (int i = 0; i < 2; i++)
        wl_event_source_fd_update(watch[i], 0);
    wm = b[0];
    b[0] = -1;
    status_fd = p[0];
    p[0] = -1;
    ready = wl_event_loop_add_fd(loop, status_fd, WL_EVENT_READABLE, started, NULL);
    client = wl_client_create(server, a[0]);
    if (client) {
        a[0] = -1;
        gone.notify = disconnected;
        wl_client_add_destroy_listener(client, &gone);
    }
    if (!client || !ready) kill(pid, SIGKILL);
out:
    for (int i = 0; i < 2; i++) {
        release_fd(&a[i]);
        release_fd(&b[i]);
        release_fd(&p[i]);
    }
    return 0;
}
const char *x_display(void) { return name[0] ? name : NULL; }
void x_stop(void) {
    if (pid > 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
        pid = 0;
    }
    reset();
    for (int i = 0; i < 2; i++) {
        remove_watch(&watch[i]);
        release_fd(&sockets[i]);
    }
    if (name[0]) {
        unlink(path);
        unlink(lock);
        name[0] = 0;
    }
}
static int listen_socket(bool abstract) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path + abstract, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (void *)&addr, offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 64) < 0) {
        if (!abstract) unlink(path);
        close(fd);
        return -1;
    }
    return fd;
}
// A crash leaves the lock behind. /tmp is sticky, so only our own can be removed.
static bool stale(void) {
    char text[16] = "";
    int fd = open(lock, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    ssize_t n = read(fd, text, 11);
    close(fd);
    long owner = n == 11 ? strtol(text, NULL, 10) : 0;
    if (owner <= 0 || !kill(owner, 0) || errno != ESRCH || unlink(lock)) return false;
    unlink(path);
    return true;
}
void x_start(struct wl_display *display) {
    if (access("/usr/bin/Xwayland", X_OK)) return;
    server = display;
    loop = wl_display_get_event_loop(server);
    if (mkdir("/tmp/.X11-unix", 01777) == 0) chmod("/tmp/.X11-unix", 01777);
    struct stat st;
    if (lstat("/tmp/.X11-unix", &st) || !S_ISDIR(st.st_mode) || !(st.st_mode & S_ISVTX) ||
        (st.st_uid && st.st_uid != getuid()))
        return;
    for (int n = 0; n < 256; n++) {
        snprintf(path, sizeof path, "/tmp/.X11-unix/X%d", n);
        snprintf(lock, sizeof lock, "/tmp/.X%d-lock", n);
        int fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0444);
        if (fd < 0 && stale()) fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0444);
        if (fd < 0) continue;
        int written = dprintf(fd, "%10ld\n", (long)getpid());
        close(fd);
        if (written == 11 && (sockets[0] = listen_socket(true)) >= 0 &&
            (sockets[1] = listen_socket(false)) >= 0) {
            snprintf(name, sizeof name, ":%d", n);
            for (int i = 0; i < 2; i++)
                watch[i] = wl_event_loop_add_fd(loop, sockets[i], WL_EVENT_READABLE, launch, NULL);
            wl_display_set_global_filter(server, visible, NULL);
            if (!watch[0] || !watch[1] ||
                !wl_global_create(server, &xwayland_shell_v1_interface, 1, NULL, bind_shell)) {
                x_stop();
                return;
            }
            fprintf(stderr, "DISPLAY=%s\n", name);
            return;
        }
        release_fd(&sockets[0]);
        unlink(lock);
    }
}
