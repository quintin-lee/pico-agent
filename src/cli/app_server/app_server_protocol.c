#include "cli/app_server/app_server_priv.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
write_raw_line_locked(app_server_t* srv, const char* s, size_t len)
{
    if (srv->transport_is_ws && srv->transport_write_fd > 0) {
        (void)app_srv_ws_send_text(srv->transport_write_fd, s, len);
    } else if (srv->transport_write_fd > 0) {
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(srv->transport_write_fd, s + off, len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (w == 0) {
                break;
            }
            off += (size_t)w;
        }
        ssize_t nl_w;
        do { nl_w = write(srv->transport_write_fd, "\n", 1); } while (nl_w < 0 && errno == EINTR);
        (void)nl_w;
    } else {
        fwrite(s, 1, len, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

static void
write_json_line(app_server_t* srv, csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) {
        const csilk_json_t* id_node = obj ? csilk_json_get(obj, "id") : NULL;
        if (id_node) {
            char fallback[256];
            if (csilk_json_is_number(id_node)) {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32000,\"message\":\"response serialization failed\"}}",
                         (long long)csilk_json_as_int64(id_node, 0));
            } else {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32000,\"message\":\"response serialization failed (payload too large)\"}}");
            }
            pthread_mutex_lock(&srv->stdout_lock);
            write_raw_line_locked(srv, fallback, strlen(fallback));
            pthread_mutex_unlock(&srv->stdout_lock);
        }
        return;
    }
    pthread_mutex_lock(&srv->stdout_lock);
    write_raw_line_locked(srv, s, len);
    pthread_mutex_unlock(&srv->stdout_lock);
    free(s);
}

void
app_srv_send_notification(app_server_t* srv, const char* method, csilk_json_t* params)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_string(msg, "method", method);
    if (params) {
        csilk_json_add_object(msg, "params", params);
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

void
app_srv_send_result_with_id(app_server_t* srv, const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    if (result) {
        csilk_json_add_object(msg, "result", result);
    } else {
        csilk_json_add_object(msg, "result", csilk_json_object());
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

void
app_srv_send_error_with_id(app_server_t* srv, const csilk_json_t* id_node, int code, const char* message)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    csilk_json_t* err = csilk_json_object();
    csilk_json_add_number(err, "code", (double)code);
    csilk_json_add_string(err, "message", message ? message : "error");
    csilk_json_add_object(msg, "error", err);
    write_json_line(srv, msg);
    csilk_json_free(msg);
}
