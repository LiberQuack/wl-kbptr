#if OPENCV_ENABLED

#include "screencopy.h"

#include <gio/gio.h>

#include "log.h"
#include "state.h"
#include "surface_buffer.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

enum screen_capture_state {
    CAPTURE_NOT_REQUESTED,
    CAPTURE_REQUESTED,
    CAPTURE_FAILED,
    CAPTURE_SUCCESS,
};

struct scrcpy_state {
    struct wl_shm                   *wl_shm;
    struct zwlr_screencopy_frame_v1 *wl_screencopy_frame;
    struct scrcpy_buffer            *scrcpy_buffer;
    enum screen_capture_state        screen_capture_state;
};

static struct scrcpy_buffer *create_scrcpy_buffer(
    struct wl_shm *shm, enum wl_shm_format format, uint32_t width,
    uint32_t height, uint32_t stride
) {
    size_t size = stride * height;

    int fd = allocate_shm_file(size);
    if (fd == -1) {
        LOG_ERR("Could not allocate SHM file.");
        return NULL;
    }

    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        LOG_ERR("Could not mmap shared buffer for surface buffer.");

        close(fd);
        return NULL;
    }

    struct wl_shm_pool *wl_shm_pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer   *wl_buffer   = wl_shm_pool_create_buffer(
        wl_shm_pool, 0, width, height, stride, format
    );
    wl_shm_pool_destroy(wl_shm_pool);

    close(fd);

    struct scrcpy_buffer *buffer = malloc(sizeof(*buffer));

    buffer->wl_buffer = wl_buffer;
    buffer->format    = format;
    buffer->data      = data;
    buffer->width     = width;
    buffer->height    = height;
    buffer->stride    = stride;

    return buffer;
}

void destroy_scrcpy_buffer(struct scrcpy_buffer *buf) {
    if (buf != NULL) {
        munmap(buf->data, buf->stride * buf->height);
        wl_buffer_destroy(buf->wl_buffer);
        free(buf);
    }
}

static void screencopy_frame_handle_buffer(
    void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format,
    uint32_t width, uint32_t height, uint32_t stride
) {
    struct scrcpy_state *state = data;

    LOG_DEBUG(
        "Copying capture buffer (format: 0x%08x, %dx%d, stride: %d)", format,
        width, height, stride
    );

    state->scrcpy_buffer =
        create_scrcpy_buffer(state->wl_shm, format, width, height, stride);

    zwlr_screencopy_frame_v1_copy(frame, state->scrcpy_buffer->wl_buffer);
}

static void screencopy_frame_handle_ready(
    void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t tv_sec_hi,
    uint32_t tv_sec_lo, uint32_t tv_nsec
) {
    struct scrcpy_state *state  = data;
    state->screen_capture_state = CAPTURE_SUCCESS;
}

static void screencopy_frame_handle_failed(
    void *data, struct zwlr_screencopy_frame_v1 *frame
) {
    struct scrcpy_state *state  = data;
    state->screen_capture_state = CAPTURE_FAILED;
    LOG_ERR("Could not capture screen.");
}

static void noop() {}

const struct zwlr_screencopy_frame_v1_listener screencopy_frame_listener = {
    .buffer       = screencopy_frame_handle_buffer,
    .flags        = noop,
    .ready        = screencopy_frame_handle_ready,
    .failed       = screencopy_frame_handle_failed,
    .buffer_done  = noop,
    .damage       = noop,
    .linux_dmabuf = noop,
};

struct scrcpy_buffer *
query_screenshot(struct state *state, struct rect region) {
    struct scrcpy_state scrcpy_state;
    scrcpy_state.wl_shm = state->wl_shm;

    if (state->wl_screencopy_manager == NULL) {
        LOG_INFO("Could not load `zwlr_screencopy_manager_v1`, trying xdg-desktop-portal.");
        struct scrcpy_buffer *buffer = query_screenshot_fallback(state, region);
        if (buffer == NULL) {
            LOG_ERR("All screencopy methods failed.");
        }
        return buffer;
    }

    LOG_DEBUG(
        "Capture region: %dx%d+%d+%d", region.w, region.h, region.x, region.y
    );

    scrcpy_state.wl_screencopy_frame =
        zwlr_screencopy_manager_v1_capture_output_region(
            state->wl_screencopy_manager, false,
            state->current_output->wl_output, region.x, region.y, region.w,
            region.h
        );
    zwlr_screencopy_frame_v1_add_listener(
        scrcpy_state.wl_screencopy_frame, &screencopy_frame_listener,
        &scrcpy_state
    );

    scrcpy_state.screen_capture_state = CAPTURE_REQUESTED;
    while (scrcpy_state.screen_capture_state == CAPTURE_REQUESTED) {
        wl_display_roundtrip(state->wl_display);
    }

    zwlr_screencopy_frame_v1_destroy(scrcpy_state.wl_screencopy_frame);

    return scrcpy_state.scrcpy_buffer;
}

static GBytes *file_to_bytes(GFile *file) {
    GError         *error = NULL;
    GFileInputStream *stream =
        g_file_read(file, NULL, &error);
    if (error) {
        LOG_ERR("Could not open stream: %s", error->message);
        g_error_free(error);

        return NULL;
    }

    GByteArray *arr = g_byte_array_new();
    while (true) {
        gssize read = g_input_stream_read(
            G_INPUT_STREAM(stream), arr->data + arr->len,
            g_byte_array_get_capacity(arr) - arr->len, NULL, &error
        );

        if (error) {
            LOG_ERR("Could not read from stream: %s", error->message);
            g_error_free(error);
            g_byte_array_free(arr, true);

            return NULL;
        }

        if (read == 0) {
            break;
        }

        g_byte_array_set_size(arr, arr->len + read);

        if (g_byte_array_get_capacity(arr) - arr->len < 1024) {
            g_byte_array_set_size(
                arr, g_byte_array_get_capacity(arr) + 16 * 1024
            );
        }
    }

    return g_byte_array_free_to_bytes(arr);
}

static cairo_surface_t *cairo_surface_from_gbytes(GBytes *bytes) {
    cairo_status_t status;

    struct closure {
        GBytes *bytes;
        size_t  offset;
    } cl = {
        .bytes  = bytes,
        .offset = 0,
    };

    cairo_surface_t *surface = cairo_image_surface_create_from_png_stream(
        [](void *closure, unsigned char *data,
           unsigned int length) -> cairo_status_t {
            struct closure *cl = closure;

            gsize chunk_size;
            gconstpointer chunk =
                g_bytes_get_data(cl->bytes, &chunk_size);

            if (cl->offset >= chunk_size) {
                return CAIRO_STATUS_READ_ERROR;
            }

            size_t to_copy = length;
            if (cl->offset + length > chunk_size) {
                to_copy = chunk_size - cl->offset;
            }

            memcpy(data, chunk, to_copy);
            cl->offset += to_copy;

            return CAIRO_STATUS_SUCCESS;
        },
        &cl
    );

    status = cairo_surface_status(surface);
    if (status) {
        LOG_ERR(
            "Could not create cairo surface from stream: %s",
            cairo_status_to_string(status)
        );
        return NULL;
    }

    return surface;
}

static void
on_screenshot_signal(GDBusProxy *proxy, gchar *sender_name, gchar *signal_name, GVariant *parameters, gpointer user_data) {
    GVariantDict *response;
    g_variant_get(parameters, "(@a{sv})", &response);

    gchar *uri;
    g_variant_dict_lookup(response, "uri", "s", &uri);

    g_object_set_data(G_OBJECT(proxy), "uri", uri);

    GMainLoop *loop = user_data;
    g_main_loop_quit(loop);
}

static void on_screenshot(GObject *source_object, GAsyncResult *res, gpointer user_data) {
    GError *error = NULL;
    GDBusProxy *proxy = G_DBUS_PROXY(source_object);
    GVariant *ret = g_dbus_proxy_call_finish(proxy, res, &error);
    if (error) {
        LOG_ERR("Could not call method: %s", error->message);
        g_error_free(error);

        GMainLoop *loop = user_data;
        g_main_loop_quit(loop);
        return;
    }

    gchar *handle;
    g_variant_get(ret, "(&o)", &handle);

    g_signal_connect(proxy, "g-signal", G_CALLBACK(on_screenshot_signal), user_data);
}

static struct scrcpy_buffer *
query_screenshot_fallback(struct state *state, struct rect region) {
    GError *error = NULL;

    GDBusProxy *proxy = g_dbus_proxy_new_for_bus_sync(
        G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE, NULL,
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Screenshot", NULL, &error
    );
    if (error) {
        LOG_ERR("Could not create proxy: %s", error->message);
        g_error_free(error);

        return NULL;
    }

    GVariantBuilder *builder = g_variant_builder_new(G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(builder, "{sv}", "interactive", g_variant_new_boolean(true));

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);

    g_dbus_proxy_call(
        proxy, "Screenshot",
        g_variant_new(
            "(sa{sv})", "", builder),
        G_DBUS_CALL_FLAGS_NONE, -1, NULL, (GAsyncReadyCallback)on_screenshot,
        loop
    );

    g_main_loop_run(loop);

    gchar *uri = g_object_get_data(G_OBJECT(proxy), "uri");
    if (!uri) {
        return NULL;
    }

    GFile *file = g_file_new_for_uri(uri);
    GBytes *bytes = file_to_bytes(file);
    g_object_unref(file);
    if (!bytes) {
        return NULL;
    }

    cairo_surface_t *surf = cairo_surface_from_gbytes(bytes);
    g_bytes_unref(bytes);

    if (!surf) {
        return NULL;
    }

    int stride = cairo_image_surface_get_stride(surf);
    int width  = cairo_image_surface_get_width(surf);
    int height = cairo_image_surface_get_height(surf);

    struct scrcpy_buffer *buffer = malloc(sizeof(*buffer));
    buffer->wl_buffer            = NULL;
    buffer->data = malloc(height * stride);
    memcpy(buffer->data, cairo_image_surface_get_data(surf), height * stride);
    cairo_surface_destroy(surf);

    buffer->format = WL_SHM_FORMAT_ARGB8888;
    buffer->width = width;
    buffer->height = height;
    buffer->stride = stride;

    return buffer;
}

#endif
