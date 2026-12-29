// Asynchronous D-Bus adapter for org.freedesktop.Notifications (1.2) and MPRIS.
// Call everything on the host thread. Policy lives in src/notify.blood.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>

bool notify_start(struct wl_event_loop *loop);
void notify_stop(void);
int32_t notify_next(void);
uint32_t notify_id(void);
int32_t notify_timeout(void);
uint8_t notify_urgency(void);
bool notify_transient(void);
const char *notify_app(void);
const char *notify_summary(void);
const char *notify_body(void);
uint32_t notify_action_count(void);
const char *notify_action_key(uint32_t i);
const char *notify_action_label(uint32_t i);
void notify_closed(uint32_t id, uint32_t reason);
void notify_invoked(uint32_t id, const char *key, size_t len);
void notify_mpris(const char *dest, size_t dlen, const char *method, size_t mlen);
