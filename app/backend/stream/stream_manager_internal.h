#pragma once

#include "stream_manager.h"
#include "stream_media.h"
#include "ui/session/session_cursor.h"

#include "array_list.h"

#define CURSOR_IDS_MAX 64
// Steam cursors are small; the cap also keeps width * height * 4 from overflowing
// on the 32 bit webOS target.
#define CURSOR_MAX_DIMENSION 512

typedef enum stream_manager_state_t {
    STREAM_MANAGER_STATE_IDLE,
    STREAM_MANAGER_STATE_CONNECTING,
    STREAM_MANAGER_STATE_STREAMING,
    STREAM_MANAGER_STATE_DISCONNECTING,
} stream_manager_state_t;

struct stream_manager_t {
    app_t *app;
    array_list_t *listeners;

    stream_manager_state_t state;

    stream_media_session_t *media;
    IHS_Session *session;
    SDL_TimerID back_timer;
    int back_counter;
    bool overlay_opened;
    bool requested_disconnect;
    bool session_destroyed;
    SDL_atomic_t tearing_down;

    // Overlay object that draws the host cursor into the app surface (webOS only)
    session_cursor_t *cursor_overlay;
    // Bumped whenever the cursor state is reset, so queued actions of a finished
    // session cannot resurrect a cursor.
    SDL_atomic_t cursor_epoch;
    // Id reported as known whose select action is still queued (guarded by
    // cursor_mutex)
    uint64_t cursor_pending_id;

    int viewport_width, viewport_height;
    int capture_width, capture_height;
    int overlay_height;

    // Cursor images sent by the host. The SDL cursors are main thread only;
    // cursor_ids mirrors which images exist so the session thread can answer
    // setCursor without a blocking round trip to the main thread.
    array_list_t *cursors;
    SDL_Cursor *blank_cursor;
    uint64_t cursor_id;
    bool cursor_visible;
    SDL_mutex *cursor_mutex;
    uint64_t cursor_ids[CURSOR_IDS_MAX];
    int cursor_ids_count;
};
