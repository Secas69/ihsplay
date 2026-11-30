#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Draws the cursor image sent by the host into the app's own LVGL layer.
 *
 * SDL cursors are not rendered on webOS (the video is drawn by the platform
 * while the app surface stays transparent), so the host cursor has to be part
 * of the app surface, above the video, like the streaming overlay.
 *
 * All functions must be called on the LVGL/main thread.
 */
typedef struct session_cursor_t session_cursor_t;

session_cursor_t *session_cursor_create(void);

void session_cursor_destroy(session_cursor_t *cursor);

/**
 * Stores or replaces the image of a host cursor. `argb` is 32-bit ARGB, which is
 * B, G, R, A in memory. Returns true when the image can be drawn.
 *
 * Every stored image gets its own descriptor address for its lifetime, because
 * LVGL's SDL texture cache is keyed by that pointer. `evicted_id` (optional)
 * receives the id of an image that had to be dropped to make room.
 */
bool session_cursor_set_image(session_cursor_t *cursor, uint64_t id, const uint8_t *argb, int width, int height,
                              int hot_x, int hot_y, uint64_t *evicted_id);

/** Selects which stored cursor image is displayed. */
void session_cursor_select(session_cursor_t *cursor, uint64_t id);

/** Marks an id that must not be evicted (reported as known, select still queued). */
void session_cursor_set_protect_id(session_cursor_t *cursor, uint64_t id);

void session_cursor_delete(session_cursor_t *cursor, uint64_t id);

/** Visibility as requested by the host. */
void session_cursor_set_visible(session_cursor_t *cursor, bool visible);

/** True while the overlay really draws a cursor. */
bool session_cursor_is_shown(session_cursor_t *cursor);

/** Viewport pixels per capture pixel, used to scale the cursor like the video. */
void session_cursor_set_scale(session_cursor_t *cursor, float scale);

/** Hotspot position in viewport coordinates. */
void session_cursor_set_position(session_cursor_t *cursor, int x, int y);

/** Drops all cached images and hides the overlay. */
void session_cursor_reset(session_cursor_t *cursor);
