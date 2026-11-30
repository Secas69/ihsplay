#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "stream_manager.h"
#include "stream_manager_internal.h"

#include "app.h"
#include "ui/app_ui.h"
#include "ui/session/session_cursor.h"
#include "config.h"
#include "util/listeners_list.h"

#include "ihslib/hid/sdl.h"

#include "ss4s.h"

#include "stream_media.h"
#include "stream_input.h"

#include "backend/input_manager.h"
#include "logging.h"

static void session_initialized(IHS_Session *session, void *context);

static void session_finalized(IHS_Session *session, void *context);

static void session_configuring(IHS_Session *session, IHS_SessionConfig *config, void *context);

static void session_connected(IHS_Session *session, void *context);

static void session_disconnected(IHS_Session *session, void *context);

static void session_show_cursor(IHS_Session *session, float x, float y, void *context);

static void cursors_reset(stream_manager_t *manager);

static void cursors_destroy(stream_manager_t *manager);

static void session_hide_cursor(IHS_Session *session, void *context);

static bool session_set_cursor(IHS_Session *session, uint64_t cursorId, void *context);

static bool session_delete_cursor(IHS_Session *session, uint64_t cursorId, void *context);

static void session_cursor_image(IHS_Session *session, const IHS_StreamInputCursorImage *image, void *context);

// Main thread callbacks

static void session_connected_main(app_t *app, void *context);

static void session_disconnected_main(app_t *app, void *context);

static void cursor_show_main(app_t *app, void *context);

static void cursor_hide_main(app_t *app, void *context);

static void cursor_select_main(app_t *app, void *context);

static void cursor_image_main(app_t *app, void *context);

static void cursor_delete_main(app_t *app, void *context);

static bool cursor_id_known_locked(stream_manager_t *manager, uint64_t id);

static void cursor_ids_forget_locked(stream_manager_t *manager, uint64_t id);

static void cursor_ids_remember(stream_manager_t *manager, uint64_t id);

static void cursor_ids_forget(stream_manager_t *manager, uint64_t id);

static void destroy_session_main(app_t *app, void *context);

static void stream_manager_drain_main(app_t *app);

static void discard_queued_cursor_actions(void);

static void cursor_entry_remove_at(stream_manager_t *manager, int index);

static void cursor_apply_main(app_t *app, void *context);

static void cursor_sync_system_visible(stream_manager_t *manager);

static float stream_cursor_scale(const stream_manager_t *manager);

static void stream_cursor_host_position(stream_manager_t *manager, float x, float y);

static void controller_back_pressed(stream_manager_t *manager);

static void controller_back_released(stream_manager_t *manager);

static Uint32 back_timer_callback(Uint32 duration, void *param);

static void back_timer_progress_main(app_t *app, void *context);

static void back_timer_finish_main(app_t *app, void *context);

static void grab_mouse(stream_manager_t *manager, bool grab);

#define BACK_COUNTER_MAX 100

typedef struct event_context_t {
    stream_manager_t *manager;
    void *arg1;
    uint32_t value1;
} event_context_t;

// One entry per cursor image the host sent (Steam delivers the cursor separately
// from the video, by id, and only on request).
typedef struct cursor_entry_t {
    uint64_t id;
    SDL_Cursor *cursor;
} cursor_entry_t;

typedef struct cursor_set_ctx_t {
    stream_manager_t *manager;
    uint64_t id;
    uint32_t epoch;
} cursor_set_ctx_t;

typedef struct cursor_image_ctx_t {
    stream_manager_t *manager;
    uint64_t id;
    uint32_t epoch;
    int width;
    int height;
    int hot_x;
    int hot_y;
    uint8_t *pixels;
} cursor_image_ctx_t;

typedef struct cursor_delete_ctx_t {
    stream_manager_t *manager;
    uint64_t id;
    uint32_t epoch;
} cursor_delete_ctx_t;

typedef struct cursor_show_ctx_t {
    stream_manager_t *manager;
    float x;
    float y;
    uint32_t epoch;
} cursor_show_ctx_t;

static const IHS_StreamSessionCallbacks session_callbacks = {
        .initialized = session_initialized,
        .configuring = session_configuring,
        .connected = session_connected,
        .disconnected = session_disconnected,
        .finalized = session_finalized,
};

static const IHS_StreamInputCallbacks input_callbacks = {
        .showCursor = session_show_cursor,
        .hideCursor = session_hide_cursor,
        .setCursor = session_set_cursor,
        .deleteCursor = session_delete_cursor,
        .cursorImage = session_cursor_image,
};

stream_manager_t *stream_manager_create(app_t *app) {
    assert(app->input_manager != NULL);
    stream_manager_t *manager = calloc(1, sizeof(stream_manager_t));
    manager->app = app;
    manager->listeners = listeners_list_create();
    manager->cursors = array_list_create(sizeof(cursor_entry_t), 8);
    manager->cursor_mutex = SDL_CreateMutex();
    manager->cursor_visible = true;
#ifdef __WEBOS__
    // SDL cursors are not rendered by the webOS SDL backend, so the host cursor is
    // drawn into the app surface instead.
    manager->cursor_overlay = session_cursor_create();
#endif
    return manager;
}

void stream_manager_destroy(stream_manager_t *manager) {
    if (manager->session != NULL) {
        // The worker and the IHS timer thread post blocking main-thread actions,
        // so they must be released before touching the session locks and the
        // worker must not be joined while the main thread stops pumping.
        bool already_requested = manager->requested_disconnect;
        SDL_AtomicSet(&manager->tearing_down, 1);
        if (manager->back_timer != 0) {
            SDL_RemoveTimer(manager->back_timer);
            manager->back_timer = 0;
        }
        manager->requested_disconnect = true;
        stream_manager_drain_main(manager->app);
        if (manager->session != NULL && !already_requested &&
            (manager->state == STREAM_MANAGER_STATE_CONNECTING || manager->state == STREAM_MANAGER_STATE_STREAMING)) {
            // Only once: a second IHS_SessionDisconnect would overwrite the
            // pending disconnect timer task inside the library.
            IHS_SessionDisconnect(manager->session);
        }
        Uint32 deadline = SDL_GetTicks() + 5000;
        while (manager->session != NULL && !SDL_TICKS_PASSED(deadline, SDL_GetTicks())) {
            stream_manager_drain_main(manager->app);
            SDL_Delay(1);
        }
        if (manager->session != NULL) {
            commons_log_warn("StreamManager", "Session did not finish within 5s, tearing down anyway");
            destroy_session_main(manager->app, manager->session);
        }
    }
    listeners_list_destroy(manager->listeners);
    cursors_destroy(manager);
    session_cursor_destroy(manager->cursor_overlay);
    manager->cursor_overlay = NULL;
    free(manager);
}

// Runs queued main-thread actions without the normal event handling. Only used
// while tearing down, where the UI is gone and other events are irrelevant.
static void stream_manager_drain_main(app_t *app) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type != APP_RUN_ON_MAIN || event.user.data1 == NULL) {
            continue;
        }
        app_run_action_fn action = (app_run_action_fn) event.user.data1;
        action(app, event.user.data2);
    }
}

// Frees queued cursor actions that will never run because the app quits.
static void discard_queued_cursor_actions(void) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type != APP_RUN_ON_MAIN) {
            continue;
        }
        app_run_action_fn action = (app_run_action_fn) event.user.data1;
        void *data = event.user.data2;
        if (action == cursor_image_main) {
            cursor_image_ctx_t *ctx = data;
            if (ctx != NULL) {
                free(ctx->pixels);
                free(ctx);
            }
        } else if (action == cursor_select_main || action == cursor_delete_main || action == cursor_show_main ||
                   action == cursor_hide_main) {
            free(data);
        }
    }
}

void stream_manager_register_listener(stream_manager_t *manager, const stream_manager_listener_t *listener,
                                      void *context) {
    listeners_list_add(manager->listeners, listener, context);
}

void stream_manager_unregister_listener(stream_manager_t *manager, const stream_manager_listener_t *listener) {
    listeners_list_remove(manager->listeners, listener);
}

bool stream_manager_start_session(stream_manager_t *manager, const IHS_SessionInfo *info) {
    app_assert_main_thread(manager->app);
    if (manager->state != STREAM_MANAGER_STATE_IDLE || manager->session != NULL) {
        return false;
    }
    // Reset all states for last session
    manager->back_counter = 0;
    manager->back_timer = 0;
    manager->overlay_opened = false;
    manager->requested_disconnect = false;
    manager->session_destroyed = false;
    cursors_reset(manager);

    stream_media_session_t *media = stream_media_create(manager);
    manager->media = media;
    IHS_Session *session = IHS_SessionCreate(&manager->app->client_info.config, info);
    IHS_SessionSetLogFunction(session, app_ihs_log);
    IHS_SessionSetSessionCallbacks(session, &session_callbacks, manager);
    IHS_SessionSetInputCallbacks(session, &input_callbacks, manager);
    IHS_SessionSetAudioCallbacks(session, stream_media_audio_callbacks(), media);
    IHS_SessionSetVideoCallbacks(session, stream_media_video_callbacks(), media);
    IHS_SessionHIDAddProvider(session, input_manager_get_hid_provider(manager->app->input_manager));
    manager->state = STREAM_MANAGER_STATE_CONNECTING;
    commons_log_info("StreamManager", "Change state to CONNECTING");
    manager->session = session;

    stream_media_set_viewport_size(media, manager->viewport_width, manager->viewport_height);
    stream_media_set_overlay_height(media, manager->overlay_height);

    IHS_SessionConnect(session);
    return true;
}

IHS_Session *stream_manager_active_session(const stream_manager_t *manager) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        return NULL;
    }
    return manager->session;
}

void stream_manager_stop_active(stream_manager_t *manager) {
    if (manager->requested_disconnect) {
        return;
    }
    if (manager->state != STREAM_MANAGER_STATE_STREAMING && manager->state != STREAM_MANAGER_STATE_CONNECTING) {
        return;
    }
    manager->requested_disconnect = true;
    IHS_SessionDisconnect(manager->session);
}

bool stream_manager_intercept_event(const stream_manager_t *manager, const SDL_Event *event) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        // Ignore events when idle
        return false;
    }
    if (manager->overlay_opened) {
        // No input event should be handled when overlay opened
        return false;
    }
    switch (event->type) {
        // Following events MUST be handled by the app too
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
        case SDL_CONTROLLERDEVICEREMAPPED:
            return false;
    }
    return true;
}

void stream_manager_handle_event(stream_manager_t *manager, const SDL_Event *event) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        return;
    }
    if (manager->overlay_opened) {
        switch (event->type) {
            // Following events be always handled by IHS, even with overlay opened
            case SDL_CONTROLLERDEVICEADDED:
            case SDL_CONTROLLERDEVICEREMOVED:
            case SDL_CONTROLLERDEVICEREMAPPED:
                break;
            default:
                return;
        }
    }
    switch (event->type) {
        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            // Keyboard events
            stream_input_handle_key_event(manager, &event->key);
            break;
        }
        case SDL_MOUSEMOTION:
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
        case SDL_MOUSEWHEEL: {
            stream_input_handle_mouse_event(manager, event);
            break;
        }
        case SDL_CONTROLLERBUTTONDOWN: {
            if (event->cbutton.button == SDL_CONTROLLER_BUTTON_BACK) {
                controller_back_pressed(manager);
            }
            break;
        }
        case SDL_CONTROLLERBUTTONUP: {
            if (event->cbutton.button == SDL_CONTROLLER_BUTTON_BACK) {
                controller_back_released(manager);
            }
            break;
        }
    }
    if (manager->app->settings->enable_input) {
        IHS_HIDHandleSDLEvent(manager->session, event);
    }
}

void stream_manager_set_viewport_size(stream_manager_t *manager, int width, int height) {
    manager->viewport_width = width;
    manager->viewport_height = height;
    if (manager->media != NULL) {
        stream_media_set_viewport_size(manager->media, width, height);
    }
}

bool stream_manager_is_overlay_opened(const stream_manager_t *manager) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        return false;
    }
    return manager->overlay_opened;
}

void stream_manager_set_overlay_height(stream_manager_t *manager, int height) {
    manager->overlay_height = height;
    if (manager->media != NULL) {
        stream_media_set_overlay_height(manager->media, height);
    }
}

bool stream_manager_set_overlay_opened(stream_manager_t *manager, bool opened) {
    app_assert_main_thread(manager->app);
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        return false;
    }
    manager->overlay_opened = opened;
    stream_media_set_overlay_shown(manager->media, opened);
#if IHSPLAY_HIDE_SYSTEM_CURSOR
    // While the local overlay is open its own UI needs the system pointer, and the
    // frozen host cursor must not sit on top of it.
    session_cursor_set_visible(manager->cursor_overlay, !opened && manager->cursor_visible);
    cursor_apply_main(manager->app, manager);
#endif
    if (opened) {
        app_post_event(manager->app, APP_UI_REQUEST_OVERLAY, NULL, NULL);
    } else {
        app_post_event(manager->app, APP_UI_CLOSE_OVERLAY, NULL, NULL);
    }
    grab_mouse(manager, !opened);
    return true;
}

void stream_manager_set_capture_size(stream_manager_t *manager, int width, int height) {
    manager->capture_width = width;
    manager->capture_height = height;
}
bool stream_manager_is_active(const stream_manager_t *manager) {
    return manager->state == STREAM_MANAGER_STATE_STREAMING;
}

static void session_initialized(IHS_Session *session, void *context) {
    stream_manager_t *manager = (stream_manager_t *) context;
    assert (manager->state == STREAM_MANAGER_STATE_CONNECTING);
    IHS_SessionConnect(session);
}

static void session_finalized(IHS_Session *session, void *context) {
    stream_manager_t *manager = (stream_manager_t *) context;
    assert(manager->state == STREAM_MANAGER_STATE_DISCONNECTING);
    assert(manager->session == session);
    // The state stays DISCONNECTING until destroy_session_main tore the session
    // down, so a new session cannot be started while the old one is half gone.
    commons_log_info("StreamManager", "Session finalized");
    app_run_on_main(manager->app, destroy_session_main, session);
}

static void session_configuring(IHS_Session *session, IHS_SessionConfig *config, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    assert (manager->media != NULL);
    config->enableHevc = stream_media_supports_hevc(manager->media);
}

static void session_connected(IHS_Session *session, void *context) {
    stream_manager_t *manager = (stream_manager_t *) context;
    assert(manager->state == STREAM_MANAGER_STATE_CONNECTING);
    assert(manager->session == session);
    manager->state = STREAM_MANAGER_STATE_STREAMING;
    commons_log_info("StreamManager", "Change state to STREAMING");
    event_context_t ec = {
            .manager = manager,
            .arg1 = (void *) IHS_SessionGetInfo(session),
    };
    // Skipped while shutting down: the main thread drains the queue but must not
    // block this thread, otherwise it could never join it.
    if (!SDL_AtomicGet(&manager->tearing_down)) {
        app_run_on_main_sync(manager->app, session_connected_main, &ec);
    }
    if (manager->app->settings->enable_input) {
        IHS_SessionHIDNotifyDeviceChange(session);
    }
}

static void session_disconnected(IHS_Session *session, void *context) {
    stream_manager_t *manager = (stream_manager_t *) context;
    assert(manager->state != STREAM_MANAGER_STATE_DISCONNECTING);
    assert(manager->session == session);
    if (manager->back_timer != 0) {
        SDL_RemoveTimer(manager->back_timer);
        manager->back_timer = 0;
    }
    bool requested = manager->requested_disconnect;
    manager->state = STREAM_MANAGER_STATE_DISCONNECTING;
    commons_log_info("StreamManager", "Change state to DISCONNECTING");
    event_context_t ec = {
            .manager = manager,
            .arg1 = (void *) IHS_SessionGetInfo(session),
            .value1 = requested
    };
    // See session_connected: don't block on the main thread while shutting down.
    if (!SDL_AtomicGet(&manager->tearing_down)) {
        app_run_on_main_sync(manager->app, session_disconnected_main, &ec);
    }
}

static void session_show_cursor(IHS_Session *session, float x, float y, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    if (manager->cursor_mutex == NULL) {
        return;
    }
    // The host tells where its cursor is and that it is visible. That is what has
    // to be drawn: webOS renders no SDL cursor, and moving the PC's mouse does not
    // move the local pointer either.
    cursor_show_ctx_t *ctx = calloc(1, sizeof(cursor_show_ctx_t));
    if (ctx == NULL) {
        return;
    }
    ctx->manager = manager;
    ctx->x = x;
    ctx->y = y;
    ctx->epoch = SDL_AtomicGet(&manager->cursor_epoch);
    app_run_on_main(manager->app, cursor_show_main, ctx);
}

static void session_hide_cursor(IHS_Session *session, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    if (manager->cursor_mutex == NULL) {
        return;
    }
    cursor_show_ctx_t *ctx = calloc(1, sizeof(cursor_show_ctx_t));
    if (ctx == NULL) {
        return;
    }
    ctx->manager = manager;
    ctx->epoch = SDL_AtomicGet(&manager->cursor_epoch);
    app_run_on_main(manager->app, cursor_hide_main, ctx);
}

static bool session_set_cursor(IHS_Session *session, uint64_t cursorId, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    if (manager->cursor_mutex == NULL) {
        return false;
    }
    // Answered from a mutex protected mirror of the cached ids, so this never
    // blocks the session thread on the main thread.
    cursor_set_ctx_t *ctx = calloc(1, sizeof(cursor_set_ctx_t));
    if (ctx == NULL) {
        // Without the queued select the cursor could never be applied, so let the
        // host send the image again instead of claiming it is known.
        return false;
    }
    SDL_LockMutex(manager->cursor_mutex);
    bool known = cursor_id_known_locked(manager, cursorId);
    if (known) {
        // Protect the id until the queued select ran: the overlay must not evict
        // an image it just told the host it has.
        manager->cursor_pending_id = cursorId;
    }
    SDL_UnlockMutex(manager->cursor_mutex);
    ctx->manager = manager;
    ctx->id = cursorId;
    ctx->epoch = SDL_AtomicGet(&manager->cursor_epoch);
    app_run_on_main(manager->app, cursor_select_main, ctx);
    // Returning false makes the library request the image from the host.
    return known;
}

static bool session_delete_cursor(IHS_Session *session, uint64_t cursorId, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    if (manager->cursor_mutex == NULL) {
        return false;
    }
    // Forget the id right away: a SetCursor for it arriving before the main
    // thread processes the deletion must make the library re-request the image.
    cursor_ids_forget(manager, cursorId);
    cursor_delete_ctx_t *ctx = calloc(1, sizeof(cursor_delete_ctx_t));
    if (ctx == NULL) {
        return false;
    }
    ctx->manager = manager;
    ctx->id = cursorId;
    ctx->epoch = SDL_AtomicGet(&manager->cursor_epoch);
    app_run_on_main(manager->app, cursor_delete_main, ctx);
    return true;
}

static void session_cursor_image(IHS_Session *session, const IHS_StreamInputCursorImage *image, void *context) {
    (void) session;
    stream_manager_t *manager = (stream_manager_t *) context;
    if (manager->cursor_mutex == NULL || image == NULL || image->image == NULL) {
        return;
    }
    if (image->width <= 0 || image->height <= 0 || image->width > CURSOR_MAX_DIMENSION ||
        image->height > CURSOR_MAX_DIMENSION || image->cursorId == 0) {
        commons_log_warn("StreamManager", "Ignoring cursor image with invalid size: %dx%d", image->width,
                         image->height);
        return;
    }
    size_t pixel_size = (size_t) image->width * (size_t) image->height * 4u;
    if (image->imageLen < pixel_size) {
        commons_log_warn("StreamManager", "Truncated cursor image: %zu < %zu", image->imageLen, pixel_size);
        return;
    }
    cursor_image_ctx_t *ctx = calloc(1, sizeof(cursor_image_ctx_t));
    if (ctx == NULL) {
        return;
    }
    // The library frees the protobuf buffer right after this callback returns, so
    // the pixels have to be copied before handing them to the main thread.
    ctx->pixels = malloc(pixel_size);
    if (ctx->pixels == NULL) {
        free(ctx);
        return;
    }
    memcpy(ctx->pixels, image->image, pixel_size);
    ctx->manager = manager;
    ctx->id = image->cursorId;
    ctx->epoch = SDL_AtomicGet(&manager->cursor_epoch);
    ctx->width = image->width;
    ctx->height = image->height;
    ctx->hot_x = image->hotX;
    ctx->hot_y = image->hotY;
    app_run_on_main(manager->app, cursor_image_main, ctx);
}

static void session_connected_main(app_t *app, void *context) {
    (void) app;
    event_context_t *ec = context;
    stream_manager_t *manager = ec->manager;
    listeners_list_notify(manager->listeners, stream_manager_listener_t, connected, (const IHS_SessionInfo *) ec->arg1);
    grab_mouse(manager, true);
}

static void session_disconnected_main(app_t *app, void *context) {
    (void) app;
    event_context_t *ec = context;
    stream_manager_t *manager = ec->manager;
    grab_mouse(manager, false);
    // Hand the pointer back to the system instead of leaving the host's cursor
    // (or the blank one) on screen after the stream ended.
    cursors_reset(manager);
    listeners_list_notify(manager->listeners, stream_manager_listener_t, disconnected,
                          (const IHS_SessionInfo *) ec->arg1, ec->value1);
}

static SDL_Cursor *cursor_blank(stream_manager_t *manager) {
    if (manager->blank_cursor == NULL) {
        // Fully transparent 8x1 cursor, used when the host hides the cursor.
        static uint8_t blank_data[1] = {0};
        static uint8_t blank_mask[1] = {0};
        manager->blank_cursor = SDL_CreateCursor(blank_data, blank_mask, 8, 1, 0, 0);
    }
    return manager->blank_cursor;
}

static int cursor_entry_index(stream_manager_t *manager, uint64_t id) {
    for (int i = 0, j = array_list_size(manager->cursors); i < j; ++i) {
        cursor_entry_t *entry = array_list_get(manager->cursors, i);
        if (entry != NULL && entry->id == id) {
            return i;
        }
    }
    return -1;
}

// Removes an entry without shifting: array_list_remove() computes a memmove
// length that is off by one for every index but the last one.
static void cursor_entry_remove_at(stream_manager_t *manager, int index) {
    int last = array_list_size(manager->cursors) - 1;
    if (index < 0 || index > last) {
        return;
    }
    if (index != last) {
        cursor_entry_t *dst = array_list_get(manager->cursors, index);
        cursor_entry_t *src = array_list_get(manager->cursors, last);
        if (dst != NULL && src != NULL) {
            *dst = *src;
        }
    }
    array_list_remove(manager->cursors, last);
}

// Mirror of the cached ids, readable from the session thread without blocking.
// The *_locked variants expect cursor_mutex to be held.
static bool cursor_id_known_locked(stream_manager_t *manager, uint64_t id) {
    for (int i = 0; i < manager->cursor_ids_count; ++i) {
        if (manager->cursor_ids[i] == id) {
            return true;
        }
    }
    return false;
}

static void cursor_ids_forget_locked(stream_manager_t *manager, uint64_t id) {
    for (int i = 0; i < manager->cursor_ids_count; ++i) {
        if (manager->cursor_ids[i] == id) {
            manager->cursor_ids[i] = manager->cursor_ids[manager->cursor_ids_count - 1];
            manager->cursor_ids_count -= 1;
            break;
        }
    }
}

static void cursor_ids_remember(stream_manager_t *manager, uint64_t id) {
    SDL_LockMutex(manager->cursor_mutex);
    bool known = false;
    for (int i = 0; i < manager->cursor_ids_count; ++i) {
        if (manager->cursor_ids[i] == id) {
            known = true;
            break;
        }
    }
    if (!known) {
        if (manager->cursor_ids_count < CURSOR_IDS_MAX) {
            manager->cursor_ids[manager->cursor_ids_count] = id;
            manager->cursor_ids_count += 1;
        } else {
            // Drop the oldest id: the image stays cached, only the fast answer
            // degrades to "ask the host again".
            memmove(&manager->cursor_ids[0], &manager->cursor_ids[1],
                    sizeof(manager->cursor_ids[0]) * (CURSOR_IDS_MAX - 1));
            manager->cursor_ids[CURSOR_IDS_MAX - 1] = id;
        }
    }
    SDL_UnlockMutex(manager->cursor_mutex);
}

static void cursor_ids_forget(stream_manager_t *manager, uint64_t id) {
    SDL_LockMutex(manager->cursor_mutex);
    cursor_ids_forget_locked(manager, id);
    SDL_UnlockMutex(manager->cursor_mutex);
}

// With the test variant the drawn overlay cursor replaces webOS' pointer, since
// both would otherwise be visible at the same time. The system pointer is kept
// while no cursor is drawn, so the user never ends up without any pointer.
static void cursor_sync_system_visible(stream_manager_t *manager) {
#if IHSPLAY_HIDE_SYSTEM_CURSOR
    bool drawn = !manager->overlay_opened && session_cursor_is_shown(manager->cursor_overlay);
    SDL_ShowCursor(drawn ? SDL_DISABLE : SDL_ENABLE);
#else
    (void) manager;
#endif
}

static void cursor_apply_main(app_t *app, void *context) {
    (void) app;
    stream_manager_t *manager = context;
    if (manager->cursors == NULL) {
        return;
    }
    if (!manager->cursor_visible) {
        SDL_Cursor *blank = cursor_blank(manager);
        if (blank != NULL) {
            SDL_SetCursor(blank);
        }
        cursor_sync_system_visible(manager);
        return;
    }
    int index = cursor_entry_index(manager, manager->cursor_id);
    if (index >= 0) {
        cursor_entry_t *entry = array_list_get(manager->cursors, index);
        if (entry != NULL && entry->cursor != NULL) {
            SDL_SetCursor(entry->cursor);
            cursor_sync_system_visible(manager);
            return;
        }
    }
    SDL_SetCursor(SDL_GetDefaultCursor());
    cursor_sync_system_visible(manager);
}

static float stream_cursor_scale(const stream_manager_t *manager) {
    if (manager->capture_width <= 0 || manager->capture_height <= 0 || manager->viewport_width <= 0 ||
        manager->viewport_height <= 0) {
        return 1.0f;
    }
    return SDL_min((float) manager->viewport_width / (float) manager->capture_width,
                   (float) manager->viewport_height / (float) manager->capture_height);
}

static void stream_cursor_host_position(stream_manager_t *manager, float x, float y) {
    if (manager->cursor_overlay == NULL) {
        return;
    }
    float scale = stream_cursor_scale(manager);
    session_cursor_set_scale(manager->cursor_overlay, scale);
    if (manager->capture_width <= 0 || manager->capture_height <= 0) {
        return;
    }
    float dst_w = (float) manager->capture_width * scale, dst_h = (float) manager->capture_height * scale;
    int offset_x = (int) (((float) manager->viewport_width - dst_w) / 2.0f);
    int offset_y = (int) (((float) manager->viewport_height - dst_h) / 2.0f);
    session_cursor_set_position(manager->cursor_overlay, offset_x + (int) (dst_w * x),
                                offset_y + (int) (dst_h * y));
}

void stream_manager_cursor_local_position(stream_manager_t *manager, int x, int y) {
    if (manager->cursor_overlay == NULL) {
        return;
    }
    session_cursor_set_scale(manager->cursor_overlay, stream_cursor_scale(manager));
    session_cursor_set_position(manager->cursor_overlay, x, y);
}

static void cursor_show_main(app_t *app, void *context) {
    cursor_show_ctx_t *ctx = context;
    stream_manager_t *manager = ctx->manager;
    if (ctx->epoch == SDL_AtomicGet(&manager->cursor_epoch)) {
        stream_cursor_host_position(manager, ctx->x, ctx->y);
        manager->cursor_visible = true;
        session_cursor_set_visible(manager->cursor_overlay, true);
        cursor_apply_main(app, manager);
    }
    free(ctx);
}

static void cursor_hide_main(app_t *app, void *context) {
    cursor_show_ctx_t *ctx = context;
    stream_manager_t *manager = ctx->manager;
    if (ctx->epoch == SDL_AtomicGet(&manager->cursor_epoch)) {
        manager->cursor_visible = false;
        session_cursor_set_visible(manager->cursor_overlay, false);
        cursor_apply_main(app, manager);
    }
    free(ctx);
}

static void cursor_select_main(app_t *app, void *context) {
    cursor_set_ctx_t *ctx = context;
    stream_manager_t *manager = ctx->manager;
    if (ctx->epoch == SDL_AtomicGet(&manager->cursor_epoch)) {
        manager->cursor_id = ctx->id;
        session_cursor_select(manager->cursor_overlay, ctx->id);
        cursor_apply_main(app, manager);
    }
    SDL_LockMutex(manager->cursor_mutex);
    if (manager->cursor_pending_id == ctx->id) {
        manager->cursor_pending_id = 0;
    }
    SDL_UnlockMutex(manager->cursor_mutex);
    free(ctx);
}

static void cursor_image_main(app_t *app, void *context) {
    cursor_image_ctx_t *ctx = context;
    stream_manager_t *manager = ctx->manager;
    if (manager->cursors == NULL || ctx->epoch != SDL_AtomicGet(&manager->cursor_epoch)) {
        free(ctx->pixels);
        free(ctx);
        return;
    }
    SDL_Surface *surface = SDL_CreateRGBSurfaceFrom(ctx->pixels, ctx->width, ctx->height, 32, ctx->width * 4,
                                                   0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
    SDL_Cursor *cursor = NULL;
    if (surface != NULL) {
        cursor = SDL_CreateColorCursor(surface, ctx->hot_x, ctx->hot_y);
        SDL_FreeSurface(surface);
    }
    bool sdl_stored = false;
    if (cursor == NULL) {
        // Not remembered, so the next setCursor makes the library request the
        // image again instead of permanently showing nothing.
        commons_log_warn("StreamManager", "Can't create cursor %llu from host image: %s",
                         (unsigned long long) ctx->id, SDL_GetError());
    } else {
        int index = cursor_entry_index(manager, ctx->id);
        cursor_entry_t *entry = index >= 0 ? array_list_get(manager->cursors, index) : NULL;
        if (entry != NULL) {
            if (entry->cursor != NULL) {
                SDL_FreeCursor(entry->cursor);
            }
            entry->cursor = cursor;
        } else {
            // Keep the cache bounded: a host that never deletes cursors must not
            // grow it without limit. Never evict the cursor that is in use or the
            // one whose select is still queued. The mutex is held because
            // cursor_pending_id and the id mirror are touched by the session thread.
            SDL_LockMutex(manager->cursor_mutex);
            while (array_list_size(manager->cursors) >= CURSOR_IDS_MAX) {
                int victim = -1;
                for (int i = 0, j = array_list_size(manager->cursors); i < j; ++i) {
                    cursor_entry_t *candidate = array_list_get(manager->cursors, i);
                    if (candidate != NULL && candidate->id != manager->cursor_id &&
                        candidate->id != manager->cursor_pending_id) {
                        victim = i;
                        break;
                    }
                }
                if (victim < 0) {
                    break;
                }
                cursor_entry_t *oldest = array_list_get(manager->cursors, victim);
                if (oldest != NULL) {
                    cursor_ids_forget_locked(manager, oldest->id);
                    if (oldest->cursor != NULL) {
                        SDL_FreeCursor(oldest->cursor);
                        oldest->cursor = NULL;
                    }
                }
                cursor_entry_remove_at(manager, victim);
            }
            SDL_UnlockMutex(manager->cursor_mutex);
            entry = array_list_add(manager->cursors, -1);
            if (entry != NULL) {
                entry->id = ctx->id;
                entry->cursor = cursor;
            } else {
                SDL_FreeCursor(cursor);
            }
        }
        if (entry != NULL) {
            sdl_stored = true;
            commons_log_info("StreamManager", "Cursor image %llu ready: %dx%d", (unsigned long long) ctx->id,
                             ctx->width, ctx->height);
        }
    }
    // The overlay needs the image even when SDL cannot create a cursor: on webOS the
    // SDL cursor is never rendered, the overlay is what makes it visible.
    // The whole block holds the mutex so a setCursor that runs concurrently cannot
    // announce an id as known after this store decided it may evict it.
    SDL_LockMutex(manager->cursor_mutex);
    uint64_t pending_id = manager->cursor_pending_id;
    session_cursor_set_protect_id(manager->cursor_overlay, pending_id);
    uint64_t evicted_id = 0;
    bool overlay_stored = session_cursor_set_image(manager->cursor_overlay, ctx->id, ctx->pixels, ctx->width,
                                                  ctx->height, ctx->hot_x, ctx->hot_y, &evicted_id);
    if (evicted_id != 0) {
        // The overlay dropped that image, so the mirror must forget it too, or a
        // later setCursor would claim an image that cannot be drawn.
        cursor_ids_forget_locked(manager, evicted_id);
    }
    SDL_UnlockMutex(manager->cursor_mutex);
#ifdef __WEBOS__
    // On webOS only the overlay can draw the cursor, so an id is only "known"
    // when the overlay really stored the image.
    if (overlay_stored) {
        cursor_ids_remember(manager, ctx->id);
    }
#else
    if (sdl_stored || overlay_stored) {
        cursor_ids_remember(manager, ctx->id);
    }
#endif
    if (manager->cursor_visible && manager->cursor_id == ctx->id) {
        cursor_apply_main(app, manager);
    }
    free(ctx->pixels);
    free(ctx);
}

static void cursor_delete_main(app_t *app, void *context) {
    cursor_delete_ctx_t *ctx = context;
    stream_manager_t *manager = ctx->manager;
    if (manager->cursors != NULL && ctx->epoch == SDL_AtomicGet(&manager->cursor_epoch)) {
        int index = cursor_entry_index(manager, ctx->id);
        if (index >= 0) {
            cursor_entry_t *entry = array_list_get(manager->cursors, index);
            if (entry != NULL && entry->cursor != NULL) {
                SDL_FreeCursor(entry->cursor);
                entry->cursor = NULL;
            }
            cursor_entry_remove_at(manager, index);
        }
        cursor_ids_forget(manager, ctx->id);
        session_cursor_delete(manager->cursor_overlay, ctx->id);
        if (manager->cursor_id == ctx->id) {
            manager->cursor_id = 0;
            cursor_apply_main(app, manager);
        }
    }
    free(ctx);
}

// Puts the pointer back to the system default, then drops all cached cursors.
// Must be called on the main thread.
static void cursors_reset(stream_manager_t *manager) {
    SDL_ShowCursor(SDL_ENABLE);
    SDL_SetCursor(SDL_GetDefaultCursor());
    if (manager->cursors != NULL) {
        for (int i = 0, j = array_list_size(manager->cursors); i < j; ++i) {
            cursor_entry_t *entry = array_list_get(manager->cursors, i);
            if (entry != NULL && entry->cursor != NULL) {
                SDL_FreeCursor(entry->cursor);
                entry->cursor = NULL;
            }
        }
        array_list_destroy(manager->cursors);
        manager->cursors = array_list_create(sizeof(cursor_entry_t), 8);
    }
    if (manager->blank_cursor != NULL) {
        SDL_FreeCursor(manager->blank_cursor);
        manager->blank_cursor = NULL;
    }
    session_cursor_reset(manager->cursor_overlay);
    if (manager->cursor_mutex != NULL) {
        SDL_LockMutex(manager->cursor_mutex);
        manager->cursor_ids_count = 0;
        manager->cursor_pending_id = 0;
        // Publish the new epoch only after the mirror is empty, so a callback
        // cannot capture the new epoch with the old mirror.
        SDL_AtomicSet(&manager->cursor_epoch, SDL_AtomicGet(&manager->cursor_epoch) + 1);
        SDL_UnlockMutex(manager->cursor_mutex);
    }
    manager->cursor_id = 0;
    manager->cursor_visible = true;
}

// Must be called on the main thread, after the active session is gone.
static void cursors_destroy(stream_manager_t *manager) {
    discard_queued_cursor_actions();
    cursors_reset(manager);
    if (manager->cursors != NULL) {
        array_list_destroy(manager->cursors);
        manager->cursors = NULL;
    }
    if (manager->cursor_mutex != NULL) {
        SDL_DestroyMutex(manager->cursor_mutex);
        manager->cursor_mutex = NULL;
    }
}

static void destroy_session_main(app_t *app, void *context) {
    stream_manager_t *manager = app->stream_manager;
    IHS_Session *session = context;
    // The session can be torn down from two paths: the queued finalize action and
    // the synchronous shutdown in stream_manager_destroy.
    if (manager == NULL || manager->session_destroyed) {
        return;
    }
    manager->session_destroyed = true;
    IHS_SessionThreadedJoin(session);
    IHS_SessionDestroy(session);
    manager->session = NULL;
    manager->state = STREAM_MANAGER_STATE_IDLE;
    commons_log_info("StreamManager", "Change state to IDLE");
    cursors_reset(manager);
    stream_media_destroy(manager->media);
    manager->media = NULL;
}

static void controller_back_pressed(stream_manager_t *manager) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING || manager->back_timer != 0) {
        return;
    }
    manager->back_counter = 0;
    manager->back_timer = SDL_AddTimer(300, back_timer_callback, manager);
}

static void controller_back_released(stream_manager_t *manager) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING || manager->back_timer == 0) {
        return;
    }
    SDL_RemoveTimer(manager->back_timer);
    manager->back_timer = 0;
    commons_log_info("Streaming", "Overlay timer cancelled");
    // This function is expected to be called in main thread.
    app_assert_main_thread(manager->app);
    listeners_list_notify(manager->listeners, stream_manager_listener_t, overlay_progress_finished, false);
}

static void grab_mouse(stream_manager_t *manager, bool grab) {
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
        return;
    }
    // Absolute mode keeps the system pointer (e.g. the Magic Remote's) visible instead of capturing the mouse.
    SDL_SetRelativeMouseMode(grab && manager->app->settings->relmouse ? SDL_TRUE : SDL_FALSE);
}


static Uint32 back_timer_callback(Uint32 duration, void *param) {
    (void) duration;
    stream_manager_t *manager = (stream_manager_t *) param;
    if (manager->state != STREAM_MANAGER_STATE_STREAMING) {
        return 0;
    }
    manager->back_counter += 1;
    if (manager->back_counter >= BACK_COUNTER_MAX) {
        manager->back_timer = 0;
        manager->back_counter = 0;
        IHS_HIDResetSDLGameControllers(manager->session);
        commons_log_info("Streaming", "Requesting overlay");
        app_run_on_main(manager->app, back_timer_finish_main, manager);
        return 0;
    } else {
        app_run_on_main(manager->app, back_timer_progress_main, manager);
    }
    return 16;
}

static void back_timer_progress_main(app_t *app, void *context) {
    (void) app;
    stream_manager_t *manager = (stream_manager_t *) context;
    listeners_list_notify(manager->listeners, stream_manager_listener_t, overlay_progress, manager->back_counter);
}

static void back_timer_finish_main(app_t *app, void *context) {
    (void) app;
    stream_manager_t *manager = (stream_manager_t *) context;
    stream_manager_set_overlay_opened(manager, true);
    listeners_list_notify(manager->listeners, stream_manager_listener_t, overlay_progress_finished, true);
}