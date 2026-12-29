// Runs in a helper process, never in the compositor: PAM modules block, fork and may crash.
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int converse(int n, const struct pam_message **in, struct pam_response **out, void *password) {
    if (n <= 0 || n > PAM_MAX_NUM_MSG) return PAM_CONV_ERR;
    struct pam_response *r = calloc((size_t)n, sizeof *r);
    if (!r) return PAM_BUF_ERR;
    for (int i = 0; i < n; i++) {
        if (in[i]->msg_style != PAM_PROMPT_ECHO_OFF) continue;
        if (!(r[i].resp = strdup(password))) {
            while (i--) free(r[i].resp);
            free(r);
            return PAM_BUF_ERR;
        }
    }
    *out = r;
    return PAM_SUCCESS;
}

// Checks the account running this process. 0 accepted, 1 refused, 2 broken setup.
int auth_check(const char *password, size_t len) {
    if (!len || password[len - 1]) return 2;
    struct passwd *who = getpwuid(getuid());
    if (!who) return 2;
    // Without our own service file PAM would use "other", which refuses everyone.
    const char *service = access("/etc/pam.d/vampire", R_OK) ? "login" : "vampire";
    struct pam_conv talk = {converse, (void *)password};
    pam_handle_t *pam = NULL;
    if (pam_start(service, who->pw_name, &talk, &pam) != PAM_SUCCESS) return 2;
    int r = pam_authenticate(pam, 0);
    if (r == PAM_SUCCESS) {
        // An expired password must not trap someone outside their running session.
        r = pam_acct_mgmt(pam, 0);
        if (r == PAM_NEW_AUTHTOK_REQD) r = PAM_SUCCESS;
        if (r == PAM_SUCCESS) pam_setcred(pam, PAM_REFRESH_CRED);
    }
    pam_end(pam, r);
    if (r == PAM_SUCCESS) return 0;
    return r == PAM_AUTH_ERR || r == PAM_USER_UNKNOWN || r == PAM_MAXTRIES || r == PAM_ACCT_EXPIRED
        || r == PAM_PERM_DENIED ? 1 : 2;
}

// greetd's framing: a native-endian u32 length, then JSON.
static int greetd = -1;
static char reply[65537];

static bool transfer(bool sending, char *at, size_t n) {
    while (n) {
        ssize_t did = sending ? send(greetd, at, n, MSG_NOSIGNAL) : recv(greetd, at, n, 0);
        if (did < 0 && errno == EINTR) continue;
        if (did <= 0) return false;
        at += did;
        n -= (size_t)did;
    }
    return true;
}

// Sends one request and returns greetd's answer, or "" when it is unreachable.
const char *auth_greetd(const char *json, size_t len) {
    explicit_bzero(reply, sizeof reply);
    if (greetd < 0) {
        const char *path = getenv("GREETD_SOCK");
        struct sockaddr_un to = {.sun_family = AF_UNIX};
        if (!path || strlen(path) >= sizeof to.sun_path) return reply;
        strcpy(to.sun_path, path);
        greetd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (greetd < 0 || connect(greetd, (void *)&to, sizeof to)) return reply;
    }
    uint32_t n = (uint32_t)len;
    if (!transfer(true, (char *)&n, sizeof n) || !transfer(true, (char *)json, len)) return reply;
    if (!transfer(false, (char *)&n, sizeof n) || n >= sizeof reply || !transfer(false, reply, n))
        explicit_bzero(reply, sizeof reply);
    return reply;
}
