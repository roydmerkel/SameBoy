#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#ifndef _WIN32
#include <sys/select.h>
#include <unistd.h>
#endif
#ifndef GB_DISABLE_WEBSOCKET
#ifdef _WIN32
#include <direct.h>
#else
#define _GNU_SOURCE
#include <unistd.h>
#include <dlfcn.h>
#endif
#endif
#include "random.h"
#include "gb.h"
#include "lws.h"
#include <libwebsockets.h>
#include <signal.h>

static void log_lws_file_status(LWS_interface_t* lws, const char* path)
{
    FILE* file = fopen(path, "rb");

    if (file) {
        LWS_log(lws, "[LWS] Found %s\n", path);
        fclose(file);
    }
    else {
        LWS_log(lws, "[LWS] Cannot open %s: %s\n", path, strerror(errno));
    }
}

static bool LWS_resource_path(char* destination, size_t destination_size,
    const char* filename)
{
#ifdef _WIN32
    char executable_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, executable_path,
        sizeof(executable_path));

    if (length == 0 || length >= sizeof(executable_path)) {
        return false;
    }

    char* separator = strrchr(executable_path, '\\');
    if (!separator) {
        separator = strrchr(executable_path, '/');
    }

    if (!separator) {
        return false;
    }

    separator[1] = 0;

    if (snprintf(destination, destination_size, "%s%s",
        executable_path, filename) >= (int)destination_size) {
        return false;
    }

    return true;
#else
    Dl_info info;
    char executable_path[MAX_PATH];
    if (dladdr((void*)main, &info) && info.dli_fname) {
        size_t length = strlen(info.dli_fname);
        if (length == 0 || length >= sizeof(executable_path)) {
            return false;
        }
        else {
            strncpy(executable_path, info.dli_fname);
        }
    }
    else {
        return false;
    }

    char* separator = strrchr(executable_path, '\\');
    if (!separator) {
        separator = strrchr(executable_path, '/');
    }

    if (!separator) {
        return false;
    }

    separator[1] = 0;

    if (snprintf(destination, destination_size, "%s%s",
        executable_path, filename) >= (int)destination_size) {
        return false;
    }

    return true;
#endif
}

static bool LWS_resource_path_with_dir(char* destination, size_t destination_size,
    const char* filename, const char *dir)
{
#ifdef _WIN32
    char executable_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, executable_path,
        sizeof(executable_path));

    if (length == 0 || length >= sizeof(executable_path)) {
        return false;
    }

    char* separator = strrchr(executable_path, '\\');
    if (!separator) {
        separator = strrchr(executable_path, '/');
    }

    if (!separator) {
        return false;
    }

    separator[1] = 0;

    if (snprintf(destination, destination_size, "%s%s\\%s",
        executable_path, dir, filename) >= (int)destination_size) {
        return false;
    }

    return true;
#else
    Dl_info info;
    char executable_path[MAX_PATH];
    if (dladdr((void*)main, &info) && info.dli_fname) {
        size_t length = strlen(info.dli_fname);
        if (length == 0 || length >= sizeof(executable_path)) {
            return false;
        }
        else {
            strncpy(executable_path, info.dli_fname);
        }
    }
    else {
        return false;
    }

    char* separator = strrchr(executable_path, '\\');
    if (!separator) {
        separator = strrchr(executable_path, '/');
    }

    if (!separator) {
        return false;
    }

    separator[1] = 0;

    if (snprintf(destination, destination_size, "%s%s/%s",
        executable_path, dir, filename) >= (int)destination_size) {
        return false;
    }

    return true;
#endif
}

void LWS_attributed_logv(LWS_interface_t* lws, LWS_log_attributes_t attributes, const char *fmt, va_list args)
{
    int errno_backup = errno;
    char *string = NULL;
    vasprintf(&string, fmt, args);
    if (string) {
        if (lws->log_callback) {
            lws->log_callback(lws, string, attributes);
        }
        else {
            /* Todo: Add ANSI escape sequences for attributed text */
            printf("%s", string);
        }
    }
    free(string);
    errno = errno_backup;
}

void LWS_attributed_log(LWS_interface_t* lws, LWS_log_attributes_t attributes, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LWS_attributed_logv(lws, attributes, fmt, args);
    va_end(args);
}

void LWS_log(LWS_interface_t* lws, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LWS_attributed_logv(lws, 0, fmt, args);
    va_end(args);
}

extern const lws_ss_info_t ssi_myss_srv_t;

static const int lws_port = 9000;
//static const int lws_port = 443;

/*static int LWS_callback_http(struct lws* wsi, enum lws_callback_reasons reason,
    void* user, void* in, size_t len)
{
    struct lws_context* lws_cx = lws_get_context(wsi);
    LWS_interface_t* lws = (LWS_interface_t*)lws_context_user(lws_cx);

    LWS_log(lws, "[LWS] http Callback reason: %d, length: %zu\n", reason, len);

    switch (reason) {
    case LWS_CALLBACK_HTTP:
        // Serve a simple HTML page or do nothing for raw WS
        lws_serve_http_file(wsi, lws->index_path, "text/html", NULL, 0);
        break;
    default:
        break;
    }
    return 0;
}*/

static int LWS_callback_event_protocol(struct lws* wsi, enum lws_callback_reasons reason,
    void* user, void* in, size_t len)
{
    struct lws_context* lws_cx = lws_get_context(wsi);
    LWS_interface_t* lws = (LWS_interface_t*)lws_context_user(lws_cx);

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        LWS_log(lws, "[LWS] Connection established\n");
        lws_callback_on_writable(wsi);  // request WRITEABLE callback
        break;

    case LWS_CALLBACK_RECEIVE:
        // Receive event packet
        if (len > 0) {
            if (lws->push_event_callback)
            {
                lws->push_event_callback(lws, in, len);
            }
        }
        break;

    case LWS_CALLBACK_SERVER_WRITEABLE:
        // Send event packet back
        if (LWS_lock_queue(lws, false))
        {
            if (!LWS_queue_empty(lws))
            {
                LWS_log(lws, "[LWS] Write event\n");
                char event[10240];
                if (LWS_dequeue_message_json(lws, event, sizeof event / sizeof event[0]))
                {
                    int n = lws_write(wsi, (unsigned char *)event, strlen(event), LWS_WRITE_TEXT);
                    if (n < 0) {
                        LWS_log(lws, "[LWS] Write failed\n");
                        LWS_unlock_queue(lws);
                        return -1;
                    }
                }
            }
            LWS_unlock_queue(lws);
        }
        lws_callback_on_writable(wsi);  // request WRITEABLE callback
        break;

    case LWS_CALLBACK_CLOSED:
        LWS_log(lws, "[LWS] Connection closed\n");
        break;

    default:
        break;
    }
    return 0;
}

static struct lws_protocols lws_protocols[] = {
    {
        "http",
        //LWS_callback_http,
        //NULL,
        lws_callback_http_dummy,
        0, 
        0, 
        0, 
        NULL, 
        0
    },
    {
        "sameboy-api",
        LWS_callback_event_protocol,
        0, 
        0, 
        0, 
        NULL,
        0
    },
    { NULL, NULL, 0, 0, 0, NULL, 0 }
};

size_t LWS_allocation_size(void)
{
    return sizeof(LWS_interface_t);
}

LWS_interface_t* LWS_alloc(void)
{
    LWS_interface_t* ret = calloc(1, sizeof(*ret));
    return ret;
}

LWS_interface_t* LWS_init(LWS_interface_t* lws, LWS_lock_queue_callback_t queue_lock_callback, LWS_unlock_queue_callback_t queue_unlock_calback, LWS_allocate_queue_lock_callback_t queue_lock_allocate_callback, LWS_free_queue_lock_callback_t queue_lock_free_callback)
{
    struct lws_context_creation_info info;
    char ssl_cert_filepath[MAX_PATH];
    char ssl_private_key_filepath[MAX_PATH];

    memset(lws, 0, sizeof(*lws));

    lws->message_queue = (char (*)[LWS_MESSAGE_SIZE])calloc(LWS_MESSAGE_QUEUE_LENGTH + 1, sizeof(char) * LWS_MESSAGE_SIZE);
    lws->message_queue_start_idx = 0;
    lws->message_queue_end_idx = 0;
    lws->message_queue_size = LWS_MESSAGE_QUEUE_LENGTH + 1;

    lws->mount_origin = (char*)malloc(MAX_PATH * sizeof(char));
    lws->index_path = (char*)malloc(MAX_PATH * sizeof(char));
    lws_context_info_defaults(&info, NULL);
    info.port = lws_port;
    info.protocols = lws_protocols;
    info.user = (void*)lws;
    info.options = 0;
    info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    info.options |= LWS_SERVER_OPTION_HTTP_HEADERS_SECURITY_BEST_PRACTICES_ENFORCE;
    info.options |= LWS_SERVER_OPTION_FAIL_UPON_UNABLE_TO_BIND;
    info.fd_limit_per_thread = 0;
    info.fo_listen_queue = 32;
    info.vhost_name = "localhost";
    //info.alpn = "http/1.1";

    if (!LWS_resource_path(ssl_cert_filepath, sizeof(ssl_cert_filepath),
        "localhost-100y.cert") ||
        !LWS_resource_path(ssl_private_key_filepath,
            sizeof(ssl_private_key_filepath),
            "localhost-100y.key") ||
        !LWS_resource_path(lws->mount_origin,
            MAX_PATH * sizeof (char),
            "mount-origin") ||
        !LWS_resource_path_with_dir(lws->index_path,
            MAX_PATH * sizeof(char),
            "index.html", "mount-origin")) {
        LWS_log(lws, "[LWS] Could not resolve executable resource paths\n");
        return lws;
    }

    info.ssl_cert_filepath = ssl_cert_filepath;
    info.ssl_private_key_filepath = ssl_private_key_filepath;
    //info.ssl_cert_filepath = "localhost-100y.cert";
    //info.ssl_private_key_filepath = "localhost-100y.key";

    log_lws_file_status(lws, info.ssl_cert_filepath);
    log_lws_file_status(lws, info.ssl_private_key_filepath);

#if defined(LWS_WITH_SYS_METRICS)
    lws->mount_metrics = malloc(sizeof(struct lws_http_mount));
#endif
    lws->mount = malloc(sizeof(struct lws_http_mount));

#if defined(LWS_WITH_SYS_METRICS)
    lws->mount_metrics->mountpoint = "/metrics";		/* mountpoint URL */
    lws->mount_metrics->origin = "lws-openmetrics";	/* serve from dir */
    lws->mount_metrics->def = "x";			/* default filename */
    lws->mount_metrics->protocol = "lws-openmetrics";
    lws->mount_metrics->origin_protocol = LWSMPRO_CALLBACK;	/* bind to callback */
    lws->mount_metrics->mountpoint_len = 8;			/* char count */
    lws->mount_metrics->mount_next = NULL;
    lws->mount_metrics->cgienv = NULL;
    lws->mount_metrics->extra_mimetypes = NULL;
    lws->mount_metrics->interpret = NULL;
    lws->mount_metrics->basic_auth_login_file = NULL;
    lws->mount_metrics->cgi_chroot_path = NULL;
    lws->mount_metrics->cgi_wd = NULL;
    lws->mount_metrics->headers = NULL;

#if defined(LWS_WITH_JOSE)
    lws->mount_metrics->interceptor_path = NULL;
#endif
#endif

#if defined(LWS_WITH_SYS_METRICS)
    lws->mount->mount_next = lws->mount_metrics;	/* linked-list "next" */
#endif
    lws->mount->mountpoint = "/";			/* mountpoint URL */
    lws->mount->origin = lws->mount_origin;	/* serve from dir */
    //lws->mount->origin = "./mount-origin";	/* serve from dir */
    lws->mount->def = "index.html";		/* default filename */
    lws->mount->protocol = "http";
    lws->mount->origin_protocol = LWSMPRO_FILE;		/* files in a dir */
    lws->mount->mountpoint_len = 1;			/* char count */
    lws->mount->mount_next = NULL;
    lws->mount->cgienv = NULL;
    lws->mount->extra_mimetypes = NULL;
    lws->mount->interpret = NULL;
    lws->mount->basic_auth_login_file = NULL;
    lws->mount->cgi_chroot_path = NULL;
    lws->mount->cgi_wd = NULL;
    lws->mount->headers = NULL;

#if defined(LWS_WITH_JOSE)
    lws->mount->interceptor_path = NULL;
#endif

    info.mounts = lws->mount;
    info.error_document_404 = "/404.html";

    log_lws_file_status(lws, info.mounts->origin);
    log_lws_file_status(lws, lws->index_path);

    lws->lws_cx = lws_create_context(&info);

    if (!lws_create_vhost(lws->lws_cx, &info)) {
        LWS_log(lws, "[LWS] lws_create_vhost failed; Failed to create tls vhost\n\n");
    }
    
    lws->queue_lock_allocate_callback = queue_lock_allocate_callback;
    lws->queue_lock_free_callback = queue_lock_free_callback;
    lws->lock_queue_callback = queue_lock_callback;
    lws->unlock_queue_callback = queue_unlock_calback;

    lws->message_queue_lock = NULL;

    if (lws->queue_lock_allocate_callback)
    {
        lws->message_queue_lock = lws->queue_lock_allocate_callback(lws);
    }

    LWS_reset(lws);
    return lws;
}

void LWS_free(LWS_interface_t* lws)
{
    lws->magic = 0;
 
    if (lws->lws_cx) {
        lws_context_destroy(lws->lws_cx);
        lws->lws_cx = NULL;
    }
    if (lws->mount) {
        free(lws->mount);
        lws->mount = NULL;
    }
#if defined(LWS_WITH_SYS_METRICS)
    if (lws->mount_metrics) {
        free(lws->mount_metrics);
        lws->mount_metrics = NULL;
    }
#endif
    if (lws->mount_origin) {
        free(lws->mount_origin);
        lws->mount_origin = NULL;
    }
    if (lws->index_path) {
        free(lws->index_path);
        lws->index_path = NULL;
    }

    if (lws->message_queue) {
        free(lws->message_queue);
        lws->message_queue = NULL;
    }

    lws->message_queue_start_idx = 0;
    lws->message_queue_end_idx = 0;
    lws->message_queue_size = 0;

    if (lws->unlock_queue_callback)
    {
        lws->unlock_queue_callback(lws, lws->message_queue_lock);
    }

    if (lws->queue_lock_free_callback)
    {
        lws->queue_lock_free_callback(lws, lws->message_queue_lock);
        lws->message_queue_lock = NULL;
    }

    lws->queue_lock_free_callback = NULL;
    lws->queue_lock_allocate_callback = NULL;
}

void LWS_dealloc(LWS_interface_t* lws)
{
    if (LWS_is_inited(lws)) {
        LWS_free(lws);
    }
    free(lws);
}

bool LWS_service(LWS_interface_t* lws)
{
    if (lws->lws_cx) {
        int result = 0;
        if ((result = lws_service(lws->lws_cx, 50)) >= 0) {
            return true;
        } else {
            LWS_log(lws, "[LWS] lws_service failed; destroying context\n");
            lws_context_destroy(lws->lws_cx);
            lws->lws_cx = NULL;

            return false;
        }
    } else {
        LWS_log(lws, "[LWS] No libwebsockets context\n");
        return false;
    }
}

void LWS_set_log_callback(LWS_interface_t* lws, LWS_log_callback_t callback)
{
    if (lws)
        lws->log_callback = callback;
}

void LWS_set_timer_callback(LWS_interface_t* lws, LWS_timer_callback_t callback)
{
    if (lws)
        lws->timer_callback = callback;
}

void LWS_set_push_event_callback(LWS_interface_t* lws, LWS_push_event_callback_t callback)
{
    if (lws)
        lws->push_event_callback = callback;
}

LWS_log_callback_t LWS_get_log_callback(LWS_interface_t* lws)
{
    if (lws)
        return lws->log_callback;
    else
        return NULL;
}

LWS_timer_callback_t LWS_get_timer_callback(LWS_interface_t* lws)
{
    if (lws)
        return lws->timer_callback;
    else
        return NULL;
}

LWS_push_event_callback_t LWS_get_push_event_callback(LWS_interface_t* lws)
{
    if (lws)
        return lws->push_event_callback;
    else
        return NULL;
}

void LWS_set_gb(LWS_interface_t* lws, GB_gameboy_t* gb)
{
    if (lws)
        lws->gb = gb;
}

GB_gameboy_t* LWS_get_gb(LWS_interface_t* lws)
{
    if (lws)
        return lws->gb;
    else
        return NULL;
}

bool LWS_is_inited(LWS_interface_t* lws)
{
    if (lws)
        return lws->magic == LWS_state_magic();
    else
        return false;
}

static void LWS_reset_internal(LWS_interface_t* lws, bool quick)
{
    if (lws)
        lws->magic = LWS_state_magic();
}

void LWS_reset(LWS_interface_t* lws)
{
    LWS_reset_internal(lws, false);
}

bool LWS_queue_message_json(LWS_interface_t* lws, char* json_str)
{
    if (lws != NULL && lws->message_queue != NULL && json_str != NULL && lws->message_queue_size > 1)
    {
        if (!LWS_queue_full(lws))
        {
            int next_message_queue_end_idx = (lws->message_queue_end_idx + 1) % lws->message_queue_size;
            size_t json_str_len = strlen(json_str);
            if (json_str_len < LWS_MESSAGE_SIZE)
            {
                strcpy(lws->message_queue[lws->message_queue_end_idx], json_str);
                lws->message_queue_end_idx = next_message_queue_end_idx;
                return true;
            }
            else
            {
                // don't enqueue if you try to overflow the queue.
                return false;
            }
        }
        else 
        {
            // return false if the queue is full.
            return false;
        }
    }
    return false;
}

bool LWS_dequeue_message_json(LWS_interface_t* lws, char* out_json_str, size_t out_json_str_len)
{
    if (lws != NULL && lws->message_queue != NULL && lws->message_queue_size > 1 && out_json_str != NULL && out_json_str_len != 0)
    {
        if (!LWS_queue_empty(lws))
        {
            size_t message_len = strlen(lws->message_queue[lws->message_queue_start_idx]);
            if (message_len > out_json_str_len - 1) {
                // don't dequeue if you'd overflow the buffer given.
                return false;
            }
            else {
                int next_message_queue_start_idx = (lws->message_queue_start_idx + 1) % lws->message_queue_size;
                strcpy(out_json_str, lws->message_queue[lws->message_queue_start_idx]);
                lws->message_queue_start_idx = next_message_queue_start_idx;
                return true;
            }
        }
        else
        {
            // don't dequeue a message you don't have.
            return false;
        }
    }
    return false;
}

bool LWS_queue_empty(LWS_interface_t* lws)
{
    if (lws != NULL && lws->message_queue != NULL && lws->message_queue_size > 1)
    {
        return (lws->message_queue_start_idx == lws->message_queue_end_idx);
    }
    return true;
}

bool LWS_queue_full(LWS_interface_t* lws)
{
    if (lws != NULL && lws->message_queue != NULL && lws->message_queue_size > 1)
    {
        int next_message_queue_end_idx = (lws->message_queue_end_idx + 1) % lws->message_queue_size;
        return (next_message_queue_end_idx == lws->message_queue_start_idx);
    }
    return true;
}

bool LWS_lock_queue(LWS_interface_t* lws, bool block)
{
    if (lws && lws->lock_queue_callback) {
        return lws->lock_queue_callback(lws, lws->message_queue_lock, block);
    }
    else {
        return false;
    }
}

bool LWS_unlock_queue(LWS_interface_t* lws) {
    if (lws && lws->unlock_queue_callback) {
        return lws->unlock_queue_callback(lws, lws->message_queue_lock);
    }
    else {
        return false;
    }
}
