#ifndef _STREAM_VIDEO_OUT_H_
#define _STREAM_VIDEO_OUT_H_

#include <linux/videodev2.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VI_STREAM_NUM_PLANES 1

typedef struct VI_buffer_s {
    struct v4l2_buffer _buf;
    struct v4l2_plane planes[VI_STREAM_NUM_PLANES];
    void *start;
    size_t length;
    int export_fd;
    int sequence;
} VI_buffer_t;

typedef struct _VI_stream_context_s VI_stream_context_t;

VI_stream_context_t*
VI_stream_init(const char *vd_name, int width, int height, int fmt, bool user_poll);

int8_t VI_stream_deinit(VI_stream_context_t* ctx);
int8_t VI_stream_start(VI_stream_context_t *ctx);
int8_t VI_stream_stop(VI_stream_context_t *ctx);
int VI_stream_get_fd(const VI_stream_context_t* ctx);
VI_buffer_t* VI_streama_dequeue_buf(VI_stream_context_t* ctx);
int8_t VI_streama_queue_buf(VI_stream_context_t* ctx, VI_buffer_t* buf);

#ifdef __cplusplus
}
#endif

#endif