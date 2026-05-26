/*
 * codex_notify_display.h -- Codex notification OSD overlay.
 *
 * The module owns VFD_OSD_PAGE while a notification is active. Showing a
 * notification claims the dot, bar, and marker regions on every GRID; clearing
 * releases the OSD mask and disables OSD compositing.
 */

#ifndef CODEX_NOTIFY_DISPLAY_H
#define CODEX_NOTIFY_DISPLAY_H

#include <stdbool.h>
#include <stddef.h>

int codex_notify_display_init(void);

void codex_notify_display_show(const char *text, size_t len);

/* Callback-safe. Returns true when an active notification was accepted for
 * clearing; the actual framebuffer/mask updates are deferred to workqueue
 * context.
 */
bool codex_notify_display_clear(void);

bool codex_notify_display_is_active(void);

#endif /* CODEX_NOTIFY_DISPLAY_H */
