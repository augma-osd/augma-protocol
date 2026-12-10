#ifndef AUGMA_PROTOCOL_CTL_H
#define AUGMA_PROTOCOL_CTL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUGMA_CTL_MAGIC       0x4143u /* "AC" host-endian (local IPC) */
#define AUGMA_CTL_VERSION     1u
#define AUGMA_CTL_MAX_PAYLOAD (64u * 1024u)
#define AUGMA_CTL_MAX_FDS     2u

typedef struct {
    uint16_t magic;    /* AUGMA_CTL_MAGIC */
    uint8_t  version;  /* AUGMA_CTL_VERSION */
    uint8_t  n_fds;    /* 0..2 SCM_RIGHTS fds attached to this frame */
    uint16_t type;     /* AugmaPctlType or AugmaPluginCtlType */
    uint16_t flags;    /* reserved = 0 */
    uint32_t seq;      /* session sequence (0 if global/unsequenced) */
    uint32_t size;     /* payload byte count */
} AugmaCtlHdr;         /* 16 bytes, zero implicit padding */

typedef enum {
    AUGMA_VRECT_RESET  = 0, /* fullscreen */
    AUGMA_VRECT_SET    = 1, /* x,y,w,h within cw,ch */
    AUGMA_VRECT_HIDDEN = 2, /* media plane invisible (visible:false) */
} AugmaVideoRectMode;

typedef struct {
    uint8_t  mode;     /* AugmaVideoRectMode */
    uint8_t  reserved[3];
    uint32_t x, y, w, h, cw, ch;
} AugmaVideoRectMsg;   /* 28 bytes */

#if !defined(__cplusplus)
_Static_assert(sizeof(AugmaCtlHdr) == 16, "AugmaCtlHdr must be 16 bytes");
_Static_assert(sizeof(AugmaVideoRectMsg) == 28, "AugmaVideoRectMsg must be 28 bytes");
#endif

typedef struct {
    AugmaCtlHdr    hdr;
    const uint8_t *payload;                  /* valid until next step/reset/destroy */
    int            fds[AUGMA_CTL_MAX_FDS];   /* caller owns fds[0..hdr.n_fds-1]; unused = -1 */
} AugmaCtlFrame;

#define AUGMA_CTL_FD_QUEUE_CAP 32u

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   read_pos;
    size_t   write_pos;
    int      fd_queue[AUGMA_CTL_FD_QUEUE_CAP];
    size_t   fd_head;
    size_t   fd_count;
} AugmaCtlReader;

/* Send a framed control message over an AF_UNIX SOCK_STREAM socket (or pipe/file when n_fds == 0).
 * Returns 0 on success, -1 on error (with errno set). */
int augma_ctl_send(int fd, uint16_t type, uint32_t seq,
                   const void *payload, uint32_t size,
                   const int *fds, uint8_t n_fds);

/* Initialize a streaming control frame reader. Never allocates until first step. */
void augma_ctl_reader_init(AugmaCtlReader *r);

/* Clear buffered bytes and close any queued orphan SCM_RIGHTS fds; keeps buffer allocation. */
void augma_ctl_reader_reset(AugmaCtlReader *r);

/* Reset and release internal buffer allocation. */
void augma_ctl_reader_destroy(AugmaCtlReader *r);

/* Non-blocking streaming frame step:
 *   1 : a complete frame is ready in *out (caller owns out->fds[0..out->hdr.n_fds-1])
 *   0 : would block (EAGAIN/EWOULDBLOCK); call again when fd is readable
 *  -1 : EOF (errno == 0) or protocol/IO error (errno != 0); any queued orphan fds are closed */
int augma_ctl_reader_step(AugmaCtlReader *r, int fd, AugmaCtlFrame *out);

/* Alias matching blueprint capitalization */
#define augma_ctl_reader_Step augma_ctl_reader_step

/* Close any open fds stored in a frame and reset them to -1. */
void augma_ctl_frame_close_fds(AugmaCtlFrame *f);

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_CTL_H */
