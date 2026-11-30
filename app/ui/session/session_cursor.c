#include "session_cursor.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "logging.h"

#define SESSION_CURSOR_MAX_IMAGES 64
#define SESSION_CURSOR_MIN_ZOOM 8
#define SESSION_CURSOR_MAX_ZOOM 2048

typedef struct cursor_image_t {
    uint64_t id;
    int hot_x;
    int hot_y;
    // Owned, never moved: LVGL's SDL texture cache is keyed by this address and
    // keeps the uploaded texture, so an address must never be reused with new
    // pixels. Retired descriptors stay allocated until the overlay is destroyed.
    lv_img_dsc_t *dsc;
    lv_color32_t *pixels;
} cursor_image_t;

typedef struct retired_dsc_t {
    lv_img_dsc_t *dsc;
    struct retired_dsc_t *next;
} retired_dsc_t;

struct session_cursor_t {
    lv_obj_t *img;
    cursor_image_t images[SESSION_CURSOR_MAX_IMAGES];
    int image_count;
    retired_dsc_t *retired;
    uint64_t selected_id;
    // Cursor that was already reported as "known" to the host but whose select
    // action has not run yet; it must not be evicted in that window.
    uint64_t protect_id;
    bool visible;
    float scale;
    int x, y;
};

static cursor_image_t *cursor_image_for_id(session_cursor_t *cursor, uint64_t id) {
    if (id == 0) {
        return NULL;
    }
    for (int i = 0; i < cursor->image_count; ++i) {
        if (cursor->images[i].id == id) {
            return &cursor->images[i];
        }
    }
    return NULL;
}

// Keeps the descriptor address alive but unusable, so neither LVGL's image
// descriptor nor its texture cache can ever refer to newer pixels.
static void cursor_dsc_retire(session_cursor_t *cursor, lv_img_dsc_t *dsc) {
    if (dsc == NULL) {
        return;
    }
    retired_dsc_t *node = calloc(1, sizeof(retired_dsc_t));
    if (node == NULL) {
        // Leak the descriptor on purpose: its address may still key a cached SDL
        // texture, so it must not be recycled by the allocator.
        commons_log_warn("SessionCursor", "Can't retire a cursor descriptor, leaking %zu bytes", sizeof(lv_img_dsc_t));
        return;
    }
    node->dsc = dsc;
    node->next = cursor->retired;
    cursor->retired = node;
}

static void cursor_image_clear(session_cursor_t *cursor, cursor_image_t *image) {
    free(image->pixels);
    cursor_dsc_retire(cursor, image->dsc);
    memset(image, 0, sizeof(cursor_image_t));
}

static void cursor_apply(session_cursor_t *cursor) {
    if (cursor == NULL || cursor->img == NULL) {
        return;
    }
    cursor_image_t *image = cursor_image_for_id(cursor, cursor->selected_id);
    if (!cursor->visible || image == NULL || image->dsc == NULL) {
        lv_obj_add_flag(cursor->img, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    // Descriptor addresses are unique per image version, so a plain pointer
    // comparison is enough to detect that the widget must be re-pointed.
    if (lv_img_get_src(cursor->img) != image->dsc) {
        lv_img_set_src(cursor->img, image->dsc);
        // lv_img_set_src resets the pivot to the image centre, which would
        // displace a zoomed cursor.
        lv_img_set_pivot(cursor->img, 0, 0);
    }
    float scale = cursor->scale > 0.0f ? cursor->scale : 1.0f;
    int zoom = (int) (scale * 256.0f);
    if (zoom < SESSION_CURSOR_MIN_ZOOM) {
        zoom = SESSION_CURSOR_MIN_ZOOM;
    } else if (zoom > SESSION_CURSOR_MAX_ZOOM) {
        zoom = SESSION_CURSOR_MAX_ZOOM;
    }
    lv_img_set_zoom(cursor->img, (uint16_t) zoom);
    // Use the zoom that is actually applied, so hotspot and image agree.
    float effective = (float) zoom / 256.0f;
    int hot_x = (int) lroundf((float) image->hot_x * effective);
    int hot_y = (int) lroundf((float) image->hot_y * effective);
    lv_obj_set_pos(cursor->img, (lv_coord_t) (cursor->x - hot_x), (lv_coord_t) (cursor->y - hot_y));
    lv_obj_clear_flag(cursor->img, LV_OBJ_FLAG_HIDDEN);
}

session_cursor_t *session_cursor_create(void) {
    session_cursor_t *cursor = calloc(1, sizeof(session_cursor_t));
    if (cursor == NULL) {
        return NULL;
    }
    cursor->scale = 1.0f;
    cursor->img = lv_img_create(lv_layer_top());
    if (cursor->img == NULL) {
        free(cursor);
        return NULL;
    }
    lv_obj_add_flag(cursor->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(cursor->img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_img_opa(cursor->img, LV_OPA_COVER, 0);
    lv_img_set_pivot(cursor->img, 0, 0);
    return cursor;
}

void session_cursor_destroy(session_cursor_t *cursor) {
    if (cursor == NULL) {
        return;
    }
    if (cursor->img != NULL) {
        lv_obj_del(cursor->img);
        cursor->img = NULL;
    }
    for (int i = 0; i < cursor->image_count; ++i) {
        free(cursor->images[i].pixels);
        free(cursor->images[i].dsc);
    }
    cursor->image_count = 0;
    retired_dsc_t *node = cursor->retired;
    while (node != NULL) {
        retired_dsc_t *next = node->next;
        free(node->dsc);
        free(node);
        node = next;
    }
    cursor->retired = NULL;
    free(cursor);
}

bool session_cursor_set_image(session_cursor_t *cursor, uint64_t id, const uint8_t *argb, int width, int height,
                              int hot_x, int hot_y, uint64_t *evicted_id) {
    if (evicted_id != NULL) {
        *evicted_id = 0;
    }
    if (cursor == NULL || argb == NULL || id == 0 || width <= 0 || height <= 0) {
        return false;
    }
    size_t data_size = (size_t) width * (size_t) height * sizeof(lv_color32_t);
    lv_img_dsc_t *dsc = calloc(1, sizeof(lv_img_dsc_t));
    lv_color32_t *pixels = malloc(data_size);
    if (dsc == NULL || pixels == NULL) {
        free(dsc);
        free(pixels);
        commons_log_warn("SessionCursor", "Out of memory for a %dx%d cursor", width, height);
        return false;
    }
    // Steam sends 32-bit ARGB; in memory that already is B, G, R, A, which is the
    // layout of lv_color32_t on little endian targets like webOS.
    memcpy(pixels, argb, data_size);
    dsc->header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    dsc->header.always_zero = 0;
    dsc->header.reserved = 0;
    dsc->header.w = (uint32_t) width;
    dsc->header.h = (uint32_t) height;
    dsc->data_size = (uint32_t) data_size;
    dsc->data = (const uint8_t *) pixels;

    int slot = -1;
    for (int i = 0; i < cursor->image_count; ++i) {
        if (cursor->images[i].id == id) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (cursor->image_count < SESSION_CURSOR_MAX_IMAGES) {
            slot = cursor->image_count;
            cursor->image_count += 1;
        } else {
            // Drop an image that is neither displayed nor about to be selected.
            // The id is reported back so the stream manager can forget it and the
            // host resends it when needed.
            for (int i = 0; i < cursor->image_count; ++i) {
                if (cursor->images[i].id != cursor->selected_id && cursor->images[i].id != cursor->protect_id) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                free(pixels);
                free(dsc);
                return false;
            }
            if (evicted_id != NULL) {
                *evicted_id = cursor->images[slot].id;
            }
            cursor_image_clear(cursor, &cursor->images[slot]);
        }
    } else {
        // Replace: keep the old descriptor alive, never rewrite it in place.
        cursor_image_clear(cursor, &cursor->images[slot]);
    }
    cursor_image_t *image = &cursor->images[slot];
    image->id = id;
    image->dsc = dsc;
    image->pixels = pixels;
    image->hot_x = hot_x < 0 ? 0 : (hot_x >= width ? width - 1 : hot_x);
    image->hot_y = hot_y < 0 ? 0 : (hot_y >= height ? height - 1 : hot_y);
    if (cursor->selected_id == id) {
        cursor_apply(cursor);
    }
    commons_log_info("SessionCursor", "Cursor %llu image stored: %dx%d", (unsigned long long) id, width, height);
    return true;
}

void session_cursor_select(session_cursor_t *cursor, uint64_t id) {
    if (cursor == NULL) {
        return;
    }
    cursor->selected_id = id;
    cursor_apply(cursor);
}

void session_cursor_set_protect_id(session_cursor_t *cursor, uint64_t id) {
    if (cursor == NULL) {
        return;
    }
    cursor->protect_id = id;
}

void session_cursor_delete(session_cursor_t *cursor, uint64_t id) {
    if (cursor == NULL) {
        return;
    }
    for (int i = 0; i < cursor->image_count; ++i) {
        if (cursor->images[i].id != id) {
            continue;
        }
        cursor_image_clear(cursor, &cursor->images[i]);
        int last = cursor->image_count - 1;
        if (i != last) {
            cursor->images[i] = cursor->images[last];
            memset(&cursor->images[last], 0, sizeof(cursor_image_t));
        }
        cursor->image_count = last;
        break;
    }
    if (cursor->selected_id == id) {
        cursor->selected_id = 0;
    }
    cursor_apply(cursor);
}

void session_cursor_set_visible(session_cursor_t *cursor, bool visible) {
    if (cursor == NULL) {
        return;
    }
    cursor->visible = visible;
    cursor_apply(cursor);
}

bool session_cursor_is_shown(session_cursor_t *cursor) {
    if (cursor == NULL || !cursor->visible) {
        return false;
    }
    return cursor_image_for_id(cursor, cursor->selected_id) != NULL;
}

void session_cursor_set_scale(session_cursor_t *cursor, float scale) {
    if (cursor == NULL || scale <= 0.0f) {
        return;
    }
    cursor->scale = scale;
    cursor_apply(cursor);
}

void session_cursor_set_position(session_cursor_t *cursor, int x, int y) {
    if (cursor == NULL) {
        return;
    }
    cursor->x = x;
    cursor->y = y;
    cursor_apply(cursor);
}

void session_cursor_reset(session_cursor_t *cursor) {
    if (cursor == NULL) {
        return;
    }
    lv_obj_add_flag(cursor->img, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < cursor->image_count; ++i) {
        cursor_image_clear(cursor, &cursor->images[i]);
    }
    cursor->image_count = 0;
    cursor->selected_id = 0;
    cursor->protect_id = 0;
    cursor->visible = false;
    cursor->scale = 1.0f;
    cursor->x = 0;
    cursor->y = 0;
}
