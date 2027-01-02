#define _GNU_SOURCE
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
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

int auth_check(const char *password, size_t len) {
    if (!len || password[len - 1]) return 2;
    struct passwd *who = getpwuid(getuid());
    if (!who) return 2;
    const char *service = access("/etc/pam.d/vampire", R_OK) ? "login" : "vampire";
    struct pam_conv talk = {converse, (void *)password};
    pam_handle_t *pam = NULL;
    if (pam_start(service, who->pw_name, &talk, &pam) != PAM_SUCCESS) return 2;
    int r = pam_authenticate(pam, 0);
    if (r == PAM_SUCCESS) {
        r = pam_acct_mgmt(pam, 0);
        if (r == PAM_NEW_AUTHTOK_REQD) r = PAM_SUCCESS;
        if (r == PAM_SUCCESS) pam_setcred(pam, PAM_REFRESH_CRED);
    }
    pam_end(pam, r);
    if (r == PAM_SUCCESS) return 0;
    return r == PAM_AUTH_ERR || r == PAM_USER_UNKNOWN || r == PAM_MAXTRIES || r == PAM_ACCT_EXPIRED
        || r == PAM_PERM_DENIED ? 1 : 2;
}
