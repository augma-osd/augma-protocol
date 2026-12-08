#ifndef AUGMA_PROTOCOL_PLAYER_CTL_H
#define AUGMA_PROTOCOL_PLAYER_CTL_H

#include <augma/protocol/ctl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Player capability bits reported in AUGMA_PCTL_HELLO */
typedef enum {
    AUGMA_CAP_RESIDENT    = 1u << 0,
    AUGMA_CAP_PLAYER_URL  = 1u << 1,
    AUGMA_CAP_AUDIO_NEXT  = 1u << 2,
    AUGMA_CAP_VIDEO_RECT  = 1u << 3,
    AUGMA_CAP_VOLUME      = 1u << 4,
    AUGMA_CAP_DBCAST_FEED = 1u << 5,
} AugmaPlayerCaps;

/* Stream container format for PLAY / PLAY_URL */
typedef enum {
    AUGMA_STREAM_FMT_UNKNOWN = 0,
    AUGMA_STREAM_FMT_TS      = 1,
    AUGMA_STREAM_FMT_TLV     = 2,
} AugmaStreamFormat;

/* Player control protocol message types (AugmaCtlHdr.type) */
typedef enum {
    /* OSD -> Player (0x01xx) */
    AUGMA_PCTL_PLAY           = 0x0101u,
    AUGMA_PCTL_PLAY_URL       = 0x0102u,
    AUGMA_PCTL_STOP           = 0x0103u,
    AUGMA_PCTL_AUDIO_NEXT     = 0x0104u,
    AUGMA_PCTL_VIDEO_RECT     = 0x0105u,
    AUGMA_PCTL_VOLUME         = 0x0106u,
    AUGMA_PCTL_FEED_ATTACH    = 0x0107u,
    AUGMA_PCTL_FEED_DETACH    = 0x0108u,

    /* Player -> OSD (0x02xx) */
    AUGMA_PCTL_HELLO          = 0x0201u,
    AUGMA_PCTL_READY          = 0x0202u,
    AUGMA_PCTL_FIRST_FRAME    = 0x0203u,
    AUGMA_PCTL_VIDEO_STALLED  = 0x0204u,
    AUGMA_PCTL_VIDEO_RESUMED  = 0x0205u,
    AUGMA_PCTL_CLOCK          = 0x0206u,
    AUGMA_PCTL_BYTES          = 0x0207u,
    AUGMA_PCTL_AUDIO_STATUS   = 0x0208u,
    AUGMA_PCTL_AUDIO_MONO     = 0x0209u,
    AUGMA_PCTL_STREAM_ERROR   = 0x020Au,
    AUGMA_PCTL_SESSION_ERROR  = 0x020Bu,
    AUGMA_PCTL_DESKTOP_CLOSED = 0x020Cu,
} AugmaPctlType;

/* AUGMA_PCTL_PLAY (n_fds=1 [stream_fd] or n_fds=2 [stream_fd, media_fd]) */
typedef struct {
    uint8_t  format;      /* AugmaStreamFormat: 1=TS, 2=TLV */
    uint8_t  reserved[3];
    uint16_t service_id;
    uint16_t network_id;
} AugmaPctlPlay;          /* 8 bytes */

/* AUGMA_PCTL_PLAY_URL (n_fds=1 [media_fd] or n_fds=0)
 * Wire layout after AugmaPctlPlayUrlHdr:
 *   char url[url_len + 1];               (NUL-terminated)
 *   char expect_mime[mime_len + 1];      (NUL-terminated; 1 NUL byte when mime_len == 0)
 *   char headers[headers_blob_len];      (n_headers NUL-terminated strings; 0 bytes when n_headers == 0)
 */
typedef struct {
    uint8_t  format;           /* AugmaStreamFormat: 1=TS, 2=TLV */
    uint8_t  reserved;
    uint16_t service_id;
    uint16_t url_len;
    uint16_t mime_len;
    uint16_t n_headers;
    uint16_t headers_blob_len;
} AugmaPctlPlayUrlHdr;         /* 12 bytes */

/* AUGMA_PCTL_VOLUME (seq=0) */
typedef struct {
    uint8_t  volume;   /* 0..100 */
    uint8_t  muted;    /* 0|1 */
    uint16_t gain_q15; /* 0..32768 */
} AugmaPctlVolume;     /* 4 bytes */

/* AUGMA_PCTL_HELLO (seq=0) */
typedef struct {
    uint32_t caps;          /* bitmask of AugmaPlayerCaps */
    char     impl_name[32]; /* NUL-terminated implementation name */
} AugmaPctlHello;           /* 36 bytes */

/* AUGMA_PCTL_CLOCK */
typedef struct {
    int64_t pts_us;
    int64_t mono_us;
    uint8_t using_audio;
    uint8_t reserved[7];
} AugmaPctlClock;           /* 24 bytes */

/* AUGMA_PCTL_AUDIO_STATUS */
typedef struct {
    uint16_t index;
    uint16_t count;
} AugmaPctlAudioStatus;     /* 4 bytes */

/* AUGMA_PCTL_STREAM_ERROR / AUGMA_PCTL_SESSION_ERROR */
typedef struct {
    char code[64];
    char detail[192];
} AugmaPctlError;           /* 256 bytes */

#if !defined(__cplusplus)
_Static_assert(sizeof(AugmaPctlPlay) == 8, "AugmaPctlPlay must be 8 bytes");
_Static_assert(sizeof(AugmaPctlPlayUrlHdr) == 12, "AugmaPctlPlayUrlHdr must be 12 bytes");
_Static_assert(sizeof(AugmaPctlVolume) == 4, "AugmaPctlVolume must be 4 bytes");
_Static_assert(sizeof(AugmaPctlHello) == 36, "AugmaPctlHello must be 36 bytes");
_Static_assert(sizeof(AugmaPctlClock) == 24, "AugmaPctlClock must be 24 bytes");
_Static_assert(sizeof(AugmaPctlAudioStatus) == 4, "AugmaPctlAudioStatus must be 4 bytes");
_Static_assert(sizeof(AugmaPctlError) == 256, "AugmaPctlError must be 256 bytes");
#endif

/* Helper to encode and send AUGMA_PCTL_PLAY_URL.
 * If media_fd >= 0, attaches it via SCM_RIGHTS (n_fds=1); if media_fd < 0, sends n_fds=0.
 * Returns 0 on success, -1 on error (errno set). */
int augma_pctl_send_play_url(int fd, uint32_t seq, int media_fd,
                             uint8_t format, uint16_t service_id,
                             const char *url, const char *expect_mime,
                             const char *const *headers, uint16_t n_headers);

/* Helper to validate and parse an AUGMA_PCTL_PLAY_URL payload in-place.
 * Outputs point into `payload` (NUL-terminated strings).
 * headers_out may be NULL or hold up to max_headers pointers.
 * Returns 0 on success, -1 on malformed payload (errno = EPROTO). */
int augma_pctl_parse_play_url(const void *payload, uint32_t size,
                              AugmaPctlPlayUrlHdr *hdr_out,
                              const char **url_out,
                              const char **mime_out,
                              const char **headers_out,
                              uint16_t max_headers);

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_PLAYER_CTL_H */
