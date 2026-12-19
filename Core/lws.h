#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdalign.h>
#include <time.h>

#include "defs.h"
#include "gb.h"

#ifdef GB_INTERNAL
#define STRUCT_VERSION 15
#endif

#define LWS_MESSAGE_QUEUE_LENGTH 1024
#define LWS_MESSAGE_SIZE 1024

typedef enum {
    LWS_LOG_BOLD = 1,
    LWS_LOG_DASHED_UNDERLINE = 2,
    LWS_LOG_UNDERLINE = 4,
    LWS_LOG_UNDERLINE_MASK = LWS_LOG_DASHED_UNDERLINE | LWS_LOG_UNDERLINE,
    LWS_LOG_ERROR = 8,    // This log line represents an error message for the currently executing API
    LWS_LOG_WARNING = 0x10, // This log line represents an warning message for the currently executing API
} LWS_log_attributes_t;

typedef void (*LWS_log_callback_t)(LWS_interface_t* lws, const char* string, LWS_log_attributes_t attributes);
typedef bool (*LWS_timer_callback_t)(LWS_interface_t* lws);
typedef bool (*LWS_lock_queue_callback_t)(LWS_interface_t* lws, void * lock, bool block);
typedef bool (*LWS_unlock_queue_callback_t)(LWS_interface_t* lws, void * lock);
typedef void* (*LWS_allocate_queue_lock_callback_t)(LWS_interface_t* lws);
typedef void (*LWS_free_queue_lock_callback_t)(LWS_interface_t* lws, void * queue_lock_ptr);
typedef bool (*LWS_push_event_callback_t)(LWS_interface_t* lws, void* msg, size_t len);

/* When state saving, each section is dumped independently of other sections.
   This allows adding data to the end of the section without worrying about future compatibility.
   Some other changes might be "safe" as well.
   This struct is not packed, but dumped sections exclusively use types that have the same alignment in both 32 and 64
   bit platforms. */

#ifdef GB_INTERNAL
struct LWS_interface_s {
#else
struct LWS_interface_internal_s {
#endif
        int magic;

        struct lws_context* lws_cx;
        char* mount_origin;
        char* index_path;
        char (*message_queue)[LWS_MESSAGE_SIZE];
        int message_queue_start_idx;
        int message_queue_end_idx;
        int message_queue_size;
        void* message_queue_lock;

        /* Callbacks */
        LWS_log_callback_t log_callback;
        LWS_timer_callback_t timer_callback;
        LWS_lock_queue_callback_t lock_queue_callback;
        LWS_unlock_queue_callback_t unlock_queue_callback;
        LWS_allocate_queue_lock_callback_t queue_lock_allocate_callback;
        LWS_free_queue_lock_callback_t queue_lock_free_callback;
        LWS_push_event_callback_t push_event_callback;

        GB_gameboy_t* gb;

#if defined(LWS_WITH_SYS_METRICS)
        struct lws_http_mount *mount_metrics;
#endif
        struct lws_http_mount* mount;
};
    
#ifndef GB_INTERNAL
struct LWS_interface_s {
    alignas(struct LWS_interface_internal_s) uint8_t __internal[sizeof(struct LWS_interface_internal_s)];
};
#endif


#ifndef __printflike
/* Missing from Linux headers. */
#define __printflike(fmtarg, firstvararg) \
__attribute__((__format__ (__printf__, fmtarg, firstvararg)))
#endif

/*
    There are two instance allocation styles – one where you manage your
    own instance allocation, and one where you use provided allocators.
 
    Managing allocations yourself:
    GB_gameboy_t gb;
    GB_init(&gb, model);
    ...
    GB_free(&gb);
 
    Using the provided allocators:
    GB_gameboy_t *gb = GB_init(GB_alloc(), model);
    ...
    GB_free(gb); // optional
    GB_dealloc(gb);
 
*/
LWS_interface_t* LWS_init(LWS_interface_t* lws, LWS_lock_queue_callback_t queue_lock_callback, LWS_unlock_queue_callback_t queue_unlock_calback, LWS_allocate_queue_lock_callback_t queue_lock_allocate_callback, LWS_free_queue_lock_callback_t queue_lock_free_callback);
void LWS_free(LWS_interface_t* lws);
LWS_interface_t*LWS_alloc(void);
void LWS_dealloc(LWS_interface_t* lws);

// For when you want to use your own malloc implementation without having to rely on the header struct
size_t LWS_allocation_size(void);
    
bool LWS_is_inited(LWS_interface_t* lws);
void LWS_reset(LWS_interface_t* lws);
    
void LWS_log(LWS_interface_t* lws, const char *fmt, ...) __printflike(2, 3);
void LWS_attributed_log(LWS_interface_t* lws, LWS_log_attributes_t attributes, const char *fmt, ...) __printflike(3, 4);

void LWS_set_log_callback(LWS_interface_t* lws, LWS_log_callback_t callback);
void LWS_set_timer_callback(LWS_interface_t* lws, LWS_timer_callback_t callback);
void LWS_set_push_event_callback(LWS_interface_t* lws, LWS_push_event_callback_t callback);

LWS_log_callback_t LWS_get_log_callback(LWS_interface_t* lws);
LWS_timer_callback_t LWS_get_timer_callback(LWS_interface_t* lws);
LWS_push_event_callback_t LWS_get_push_event_callback(LWS_interface_t* lws);

void LWS_set_gb(LWS_interface_t* lws, GB_gameboy_t* gb);
GB_gameboy_t* LWS_get_gb(LWS_interface_t* lws);

bool LWS_queue_message_json(LWS_interface_t* lws, char* json_str);
bool LWS_dequeue_message_json(LWS_interface_t* lws, char* out_json_str, size_t out_json_str_len);
bool LWS_queue_empty(LWS_interface_t* lws);
bool LWS_queue_full(LWS_interface_t* lws);
bool LWS_lock_queue(LWS_interface_t* lws, bool block);
bool LWS_unlock_queue(LWS_interface_t* lws);

/* Libwebsockets event handlers. */
bool LWS_service(LWS_interface_t* lws);

#ifdef __cplusplus
}
#endif
