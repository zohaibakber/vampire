// The command socket behind `vampire ctl`. One line per connection.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-core.h>

#define LINE 1024
#define PENDING 16
#define REPLY_MAX 32768

typedef struct {
    struct wl_event_source *source;
    int fd;
    size_t got, out_len, out_sent;
    char line[LINE];
    char *out;
} Peer;

static struct wl_event_loop *loop;
static struct wl_event_source *listener;
static struct sockaddr_un at = {.sun_family = AF_UNIX};
static int server = -1, first, count;
static Peer peers[PENDING];
static char queue[PENDING][LINE], current[LINE];
static char displays_buf[REPLY_MAX];
static size_t displays_len;
static char reply_buf[REPLY_MAX];

static void drop(Peer *p) {
    wl_event_source_remove(p->source);
    close(p->fd);
    free(p->out);
    p->out = NULL;
    p->source = NULL;
}

// As much of the answer as the caller has room for.
static void answer(Peer *p) {
    ssize_t n = send(p->fd, p->out + p->out_sent, p->out_len - p->out_sent, MSG_NOSIGNAL);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) p->out_sent += (size_t)n;
    if (n <= 0 || p->out_sent == p->out_len) drop(p);
}

static void respond(Peer *p, const char *body, size_t len) {
    p->out = malloc(3 + len);
    if (!p->out) { drop(p); return; }
    memcpy(p->out, "ok\n", 3);
    memcpy(p->out + 3, body, len);
    p->out_len = 3 + len;
    wl_event_source_fd_update(p->source, WL_EVENT_WRITABLE);
}

static int ready(int fd, uint32_t mask, void *data) {
    Peer *p = data;
    if (p->out) { answer(p); return 0; }
    ssize_t n = read(fd, p->line + p->got, LINE - 1 - p->got);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n > 0) p->got += (size_t)n;
    p->line[p->got] = 0;
    char *end = strchr(p->line, '\n');
    if (end) {
        *end = 0;
        if (!strcmp(p->line, "displays")) {
            respond(p, displays_buf, displays_len);
            return 0;
        }
        if (count < PENDING) {
            strcpy(queue[(first + count++) % PENDING], p->line);
            if (write(fd, "ok\n", 3) < 0) {} // the caller may have gone
        }
    }
    if (end || n <= 0 || p->got == LINE - 1) drop(p);
    return 0;
}

static int incoming(int fd, uint32_t mask, void *data) {
    int peer = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (peer < 0) return 0;
    struct ucred who;
    socklen_t size = sizeof who;
    bool ours = !getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &who, &size) && who.uid == getuid();
    for (int i = 0; ours && i < PENDING; i++) {
        Peer *p = &peers[i];
        if (p->source) continue;
        *p = (Peer){.fd = peer};
        p->source = wl_event_loop_add_fd(loop, peer, WL_EVENT_READABLE, ready, p);
        if (p->source) return 0;
        break;
    }
    close(peer);
    return 0;
}

// Children find the socket through VAMPIRE_SOCKET.
bool ctl_start(struct wl_event_loop *events) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || snprintf(at.sun_path, sizeof at.sun_path, "%s/vampire-%ld.sock", dir, (long)getpid())
        >= (int)sizeof at.sun_path) return false;
    loop = events;
    unlink(at.sun_path); // left by an earlier process with this pid
    server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (server < 0) return false;
    if (bind(server, (void *)&at, sizeof at) || chmod(at.sun_path, 0600) || listen(server, 8)
        || !(listener = wl_event_loop_add_fd(loop, server, WL_EVENT_READABLE, incoming, NULL))) {
        close(server);
        unlink(at.sun_path);
        server = -1;
        return false;
    }
    setenv("VAMPIRE_SOCKET", at.sun_path, 1);
    return true;
}

// Call before the Wayland display is destroyed.
void ctl_stop(void) {
    displays_len = 0;
    displays_buf[0] = 0;
    if (server < 0) return;
    for (int i = 0; i < PENDING; i++) if (peers[i].source) drop(&peers[i]);
    wl_event_source_remove(listener);
    close(server);
    unlink(at.sun_path);
    server = -1;
}

void ctl_set_displays(const char *text, size_t len) {
    if (len >= sizeof displays_buf) len = sizeof displays_buf - 1;
    if (len) memcpy(displays_buf, text, len);
    displays_buf[len] = 0;
    displays_len = len;
}

// The next command, or "" when there are none.
const char *ctl_next(void) {
    current[0] = 0;
    if (count) {
        strcpy(current, queue[first]);
        first = (first + 1) % PENDING;
        count--;
    }
    return current;
}

static int connect_ctl(void) {
    const char *path = getenv("VAMPIRE_SOCKET");
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    if (!path || strlen(path) >= sizeof to.sun_path) return -1;
    strcpy(to.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (void *)&to, sizeof to)) {
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

// The client side. 0 delivered, 1 no Vampire here, 2 not accepted.
int ctl_send(const char *line, size_t len) {
    int fd = connect_ctl();
    if (fd < 0) return 1;
    char ok[4] = "";
    bool sent = len < LINE - 1 && send(fd, line, len, MSG_NOSIGNAL) == (ssize_t)len
        && send(fd, "\n", 1, MSG_NOSIGNAL) == 1 && read(fd, ok, 3) == 3 && !memcmp(ok, "ok\n", 3);
    close(fd);
    return sent ? 0 : 2;
}

// Like ctl_send, but reads the desktop's multi-line answer into ctl_reply().
int ctl_query(const char *line, size_t len) {
    reply_buf[0] = 0;
    int fd = connect_ctl();
    if (fd < 0) return 1;
    bool sent = len < LINE - 1 && send(fd, line, len, MSG_NOSIGNAL) == (ssize_t)len
        && send(fd, "\n", 1, MSG_NOSIGNAL) == 1;
    if (!sent) { close(fd); return 2; }
    size_t got = 0;
    while (got < sizeof reply_buf - 1) {
        ssize_t n = read(fd, reply_buf + got, sizeof reply_buf - 1 - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    reply_buf[got] = 0;
    if (got < 3 || memcmp(reply_buf, "ok\n", 3)) {
        reply_buf[0] = 0;
        return 2;
    }
    memmove(reply_buf, reply_buf + 3, got - 2);
    return 0;
}

const char *ctl_reply(void) { return reply_buf; }
