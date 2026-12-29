#include "bus.h"
#include "link.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EVENT_KIND 16
#define DEPTH_LIMIT 24

typedef struct Reply {
    struct Reply *next;
    uint32_t id;
    bool ok;
    char *text;
} Reply;

static struct {
    Link link;
    Reply *first, **last, *current;
    sd_bus_message *question; // the pairing request awaiting an answer
} client = {.last = &client.first};

static void queue(uint32_t id, bool ok, char *text) {
    Reply *r = calloc(1, sizeof *r);
    if (!r || !text) { free(r); free(text); return; }
    *r = (Reply){.id = id, .ok = ok, .text = text};
    *client.last = r;
    client.last = &r->next;
    SDL_PushEvent(&(SDL_Event){.user = {.type = SDL_EVENT_USER, .code = EVENT_KIND}});
}

static void put_string(FILE *out, const char *s) {
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(out, "\\%c", c);
        else if (c < 32) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
    fputc('"', out);
}

// Variants collapse to their value. Dictionaries with string keys become objects.
static int put_values(FILE *out, sd_bus_message *m, bool single, int depth);

static int put_value(FILE *out, sd_bus_message *m, char type, const char *contents, int depth) {
    int r;
    if (depth > DEPTH_LIMIT) return -ELOOP;
    if (type == 'a' || type == 'v' || type == 'r' || type == 'e') {
        if (type == 'a' && !strcmp(contents, "y")) {
            const void *bytes;
            size_t n;
            if ((r = sd_bus_message_read_array(m, 'y', &bytes, &n)) < 0) return r;
            fputc('[', out);
            for (size_t i = 0; i < n; i++) fprintf(out, i ? ",%u" : "%u", ((const uint8_t *)bytes)[i]);
            fputc(']', out);
            return 0;
        }
        bool dict = type == 'a' && contents[0] == '{' && contents[1] && strchr("sog", contents[1]);
        if ((r = sd_bus_message_enter_container(m, type, contents)) < 0) return r;
        if (type == 'v') r = put_values(out, m, true, depth + 1);
        else if (dict) {
            bool more = false;
            fputc('{', out);
            for (;;) {
                char kind;
                const char *inner;
                if ((r = sd_bus_message_peek_type(m, &kind, &inner)) <= 0) break;
                if ((r = sd_bus_message_enter_container(m, kind, inner)) < 0) break;
                const char *key;
                if ((r = sd_bus_message_read_basic(m, inner[0], &key)) < 0) break;
                if (more) fputc(',', out);
                more = true;
                put_string(out, key);
                fputc(':', out);
                if ((r = put_values(out, m, true, depth + 1)) < 0) break;
                if ((r = sd_bus_message_exit_container(m)) < 0) break;
            }
            fputc('}', out);
        } else {
            fputc('[', out);
            r = put_values(out, m, false, depth + 1);
            fputc(']', out);
        }
        if (r < 0) return r;
        return sd_bus_message_exit_container(m);
    }
    union { uint8_t y; int b; int16_t n; uint16_t q; int32_t i; uint32_t u; int64_t x; uint64_t t; double d; const char *s; } v;
    if ((r = sd_bus_message_read_basic(m, type, &v)) < 0) return r;
    switch (type) {
    case 'y': fprintf(out, "%u", v.y); break;
    case 'b': fputs(v.b ? "true" : "false", out); break;
    case 'n': fprintf(out, "%d", v.n); break;
    case 'q': fprintf(out, "%u", v.q); break;
    case 'i': case 'h': fprintf(out, "%d", v.i); break;
    case 'u': fprintf(out, "%u", v.u); break;
    case 'x': fprintf(out, "%lld", (long long)v.x); break;
    case 't': fprintf(out, "%llu", (unsigned long long)v.t); break;
    case 'd': if (v.d - v.d == 0) fprintf(out, "%.17g", v.d); else fputs("null", out); break;
    default: put_string(out, v.s); break;
    }
    return 0;
}

static int put_values(FILE *out, sd_bus_message *m, bool single, int depth) {
    char type;
    const char *contents;
    int r;
    for (bool more = false; (r = sd_bus_message_peek_type(m, &type, &contents)) > 0; more = true) {
        if (more) fputc(',', out);
        if ((r = put_value(out, m, type, contents, depth)) < 0 || single) return r;
    }
    return r;
}

// {"path":..,"member":..,"body":[..]}
static char *to_json(sd_bus_message *m) {
    char *text = NULL;
    size_t size;
    FILE *out = open_memstream(&text, &size);
    if (!out) return NULL;
    const char *path = sd_bus_message_get_path(m), *member = sd_bus_message_get_member(m);
    fputs("{\"path\":", out);
    put_string(out, path ? path : "");
    fputs(",\"member\":", out);
    put_string(out, member ? member : "");
    fputs(",\"body\":[", out);
    int r = put_values(out, m, false, 0);
    fputs("]}", out);
    if (fclose(out) || r < 0) { free(text); return NULL; }
    return text;
}

static int on_reply(sd_bus_message *m, void *data, sd_bus_error *e) {
    uint32_t id = (uint32_t)(uintptr_t)data;
    const sd_bus_error *error = sd_bus_message_get_error(m);
    char *text = error ? strdup(error->message && *error->message ? error->message : error->name) : to_json(m);
    queue(id, !error && text, text ? text : strdup("unreadable reply"));
    return 0;
}

static int on_signal(sd_bus_message *m, void *data, sd_bus_error *e) {
    queue((uint32_t)(uintptr_t)data, true, to_json(m));
    return 0;
}

// Appends one complete type, taking basic values and array lengths from a flat token
// list, the same order busctl uses. Returns the number of signature characters consumed.
static int append(sd_bus_message *m, const char *sig, char ***at, char **end) {
    char *token = NULL;
    if (!strchr("({", *sig)) {
        if (*at == end) return -EINVAL;
        token = *(*at)++;
    }
    int r = 0;
    switch (*sig) {
    case 's': case 'o': case 'g': r = sd_bus_message_append_basic(m, *sig, token); break;
    case 'b': r = sd_bus_message_append(m, "b", !strcmp(token, "true")); break;
    case 'y': r = sd_bus_message_append(m, "y", (uint8_t)strtoul(token, NULL, 10)); break;
    case 'q': r = sd_bus_message_append(m, "q", (uint16_t)strtoul(token, NULL, 10)); break;
    case 'i': r = sd_bus_message_append(m, "i", (int32_t)strtol(token, NULL, 10)); break;
    case 'u': r = sd_bus_message_append(m, "u", (uint32_t)strtoul(token, NULL, 10)); break;
    case 't': r = sd_bus_message_append(m, "t", (uint64_t)strtoull(token, NULL, 10)); break;
    case 'v':
        if ((r = sd_bus_message_open_container(m, 'v', token)) < 0) return r;
        if ((r = append(m, token, at, end)) < 0) return r;
        r = sd_bus_message_close_container(m);
        break;
    case 'a': {
        int length = 0;
        const char *p = sig + 1;
        int nest = 0;
        do { // one element type
            if (*p == '(' || *p == '{') nest++;
            else if (*p == ')' || *p == '}') nest--;
            else if (!*p) return -EINVAL;
        } while (*p++ == 'a' || nest);
        length = (int)(p - sig - 1);
        char element[64];
        if (length >= (int)sizeof element) return -EINVAL;
        snprintf(element, sizeof element, "%.*s", length, sig + 1);
        if ((r = sd_bus_message_open_container(m, 'a', element)) < 0) return r;
        for (unsigned long n = strtoul(token, NULL, 10); n--;)
            if ((r = append(m, element, at, end)) < 0) return r;
        if ((r = sd_bus_message_close_container(m)) < 0) return r;
        return 1 + length;
    }
    case '{': {
        const char *close = strrchr(sig, '}');
        char inner[64];
        if (!close || close - sig > (int)sizeof inner) return -EINVAL;
        snprintf(inner, sizeof inner, "%.*s", (int)(close - sig - 1), sig + 1);
        if ((r = sd_bus_message_open_container(m, 'e', inner)) < 0) return r;
        for (const char *p = inner; *p; p += r)
            if ((r = append(m, p, at, end)) < 0) return r;
        if ((r = sd_bus_message_close_container(m)) < 0) return r;
        return (int)(close - sig) + 1;
    }
    default: return -EINVAL;
    }
    return r < 0 ? r : 1;
}

// fields: service, path, interface, member, signature, then value tokens. Each ends in NUL.
bool bus_call(uint32_t id, const char *fields, size_t len) {
    if (!client.link.bus || !len || fields[len - 1]) return false;
    size_t n = 0;
    for (size_t i = 0; i < len; i++) n += !fields[i];
    if (n < 5) return false;
    char **token = calloc(n, sizeof *token);
    if (!token) return false;
    for (size_t i = 0, start = 0, k = 0; i < len; i++)
        if (!fields[i]) { token[k++] = (char *)fields + start; start = i + 1; }
    sd_bus_message *m = NULL;
    char **at = token + 5, **end = token + n;
    int r = sd_bus_message_new_method_call(client.link.bus, &m, token[0], token[1], token[2], token[3]);
    if (r >= 0) sd_bus_message_sensitive(m); // may carry a Wi-Fi password
    if (r >= 0) sd_bus_message_set_allow_interactive_authorization(m, true);
    for (const char *sig = token[4]; r >= 0 && *sig; sig += r) r = append(m, sig, &at, end);
    // Joining a network or pairing waits on people and radios.
    if (r >= 0 && at == end)
        r = sd_bus_call_async(client.link.bus, NULL, m, on_reply, (void *)(uintptr_t)id, 120 * 1000000ull);
    else if (r >= 0) r = -EINVAL;
    sd_bus_message_unref(m);
    free(token);
    link_sent(&client.link);
    return r >= 0;
}

// Report every matching signal under id.
bool bus_watch(uint32_t id, const char *match) {
    if (!client.link.bus) return false;
    int r = sd_bus_add_match_async(client.link.bus, NULL, match, on_signal, NULL, (void *)(uintptr_t)id);
    link_sent(&client.link);
    return r >= 0;
}

bool bus_next(uint32_t *id, bool *ok) {
    if (client.current) { free(client.current->text); free(client.current); }
    Reply *r = client.current = client.first;
    if (!r) return false;
    client.first = r->next;
    if (!client.first) client.last = &client.first;
    *id = r->id;
    *ok = r->ok;
    return true;
}

const char *bus_text(void) { return client.current ? client.current->text : ""; }

// Bluetooth pairing: BlueZ calls this object. The question goes to Blood under id 0,
// and its answer comes back through bus_answer.
static int on_agent(sd_bus_message *m, void *data, sd_bus_error *e) {
    const char *member = sd_bus_message_get_member(m);
    char *text = to_json(m);
    bool ask = !strncmp(member, "Request", 7) || !strcmp(member, "AuthorizeService");
    if (client.question && (ask || !strcmp(member, "Cancel") || !strcmp(member, "Release"))) {
        if (ask) sd_bus_reply_method_errorf(client.question, "org.bluez.Error.Canceled", "replaced");
        client.question = sd_bus_message_unref(client.question);
    }
    queue(0, true, text);
    if (ask) {
        client.question = sd_bus_message_ref(m);
        return 1;
    }
    return sd_bus_reply_method_return(m, NULL);
}

void bus_answer(bool accept, const char *value) {
    sd_bus_message *m = client.question;
    if (!m) return;
    client.question = NULL;
    const char *member = sd_bus_message_get_member(m);
    if (!accept) sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "rejected");
    else if (!strcmp(member, "RequestPinCode")) sd_bus_reply_method_return(m, "s", value);
    else if (!strcmp(member, "RequestPasskey")) sd_bus_reply_method_return(m, "u", (uint32_t)strtoul(value, NULL, 10));
    else sd_bus_reply_method_return(m, NULL);
    sd_bus_message_unref(m);
    link_sent(&client.link);
}

static const sd_bus_vtable agent[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Release", "", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Cancel", "", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestPinCode", "o", "s", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisplayPinCode", "os", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestPasskey", "o", "u", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisplayPasskey", "ouq", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestConfirmation", "ou", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestAuthorization", "o", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AuthorizeService", "os", "", on_agent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

bool bus_start(struct wl_event_loop *loop) {
    if (sd_bus_open_system(&client.link.bus) < 0) { client.link.bus = NULL; return false; }
    sd_bus_add_object_vtable(client.link.bus, NULL, "/org/vampire/agent", "org.bluez.Agent1", agent, NULL);
    if (link_start(&client.link, loop, bus_stop)) return true;
    bus_stop();
    return false;
}

void bus_stop(void) {
    client.question = sd_bus_message_unref(client.question);
    link_stop(&client.link);
}
