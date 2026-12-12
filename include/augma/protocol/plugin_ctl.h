#ifndef AUGMA_PROTOCOL_PLUGIN_CTL_H
#define AUGMA_PROTOCOL_PLUGIN_CTL_H

#include <augma/protocol/ctl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Interactive plugin control messages (AugmaCtlHdr.type). */
typedef enum {
    /* OSD -> Host (0x03xx) */
    AUGMA_PLUGIN_CTL_OPEN       = 0x0301u,
    AUGMA_PLUGIN_CTL_KEY        = 0x0302u,
    AUGMA_PLUGIN_CTL_CLOSE      = 0x0303u,

    /* Host -> OSD (0x04xx) */
    AUGMA_PLUGIN_CTL_READY      = 0x0401u,
    AUGMA_PLUGIN_CTL_VIDEO_RECT = 0x0402u,
    AUGMA_PLUGIN_CTL_EXITED     = 0x0403u,
    AUGMA_PLUGIN_CTL_CAPTION_SUBSCRIPTION = 0x0404u,
} AugmaPluginCtlType;

typedef enum {
    AUGMA_PLUGIN_STREAM_TS = 1,
    AUGMA_PLUGIN_STREAM_TLV = 2,
} AugmaPluginStreamFormat;

typedef enum {
    AUGMA_PLUGIN_SOURCE_ONAIR    = 1,
    AUGMA_PLUGIN_SOURCE_RECORDED = 2,
} AugmaPluginInputSource;

/* OPEN carries one feed fd when the manifest requests broadcast-feed. */
typedef struct {
    uint8_t  stream_format; /* AugmaPluginStreamFormat */
    uint8_t  input_source;  /* AugmaPluginInputSource: 1 = onair, 2 = recorded */
    uint8_t  has_program;
    uint8_t  has_tsid;
    uint16_t service_id;
    uint16_t network_id;
    uint32_t transport_stream_id;
    uint32_t reserved;      /* explicit padding for 8-byte alignment */
    int64_t  event_id;
    int64_t  start_time_ms;
    int64_t  duration_ms;
    char     title[160];
    char     synopsis[512];
} AugmaPluginSession;           /* 712 bytes */

/* AUGMA_PLUGIN_CTL_KEY payload (uint32_t) — Japanese ARIB 12-key remote */
typedef enum {
    AUGMA_PLUGIN_KEY_UP       = 1,
    AUGMA_PLUGIN_KEY_DOWN     = 2,
    AUGMA_PLUGIN_KEY_LEFT     = 3,
    AUGMA_PLUGIN_KEY_RIGHT    = 4,
    AUGMA_PLUGIN_KEY_ENTER    = 5,
    AUGMA_PLUGIN_KEY_BACK     = 6,
    AUGMA_PLUGIN_KEY_DATA     = 7,
    AUGMA_PLUGIN_KEY_BLUE     = 8,
    AUGMA_PLUGIN_KEY_RED      = 9,
    AUGMA_PLUGIN_KEY_GREEN    = 10,
    AUGMA_PLUGIN_KEY_YELLOW   = 11,
    AUGMA_PLUGIN_KEY_0        = 12,
    AUGMA_PLUGIN_KEY_1        = 13,
    AUGMA_PLUGIN_KEY_2        = 14,
    AUGMA_PLUGIN_KEY_3        = 15,
    AUGMA_PLUGIN_KEY_4        = 16,
    AUGMA_PLUGIN_KEY_5        = 17,
    AUGMA_PLUGIN_KEY_6        = 18,
    AUGMA_PLUGIN_KEY_7        = 19,
    AUGMA_PLUGIN_KEY_8        = 20,
    AUGMA_PLUGIN_KEY_9        = 21,
    AUGMA_PLUGIN_KEY_10       = 22,
    AUGMA_PLUGIN_KEY_11       = 23,
    AUGMA_PLUGIN_KEY_12       = 24,

    /* Aliases */
    AUGMA_PLUGIN_KEY_DIGIT_0  = AUGMA_PLUGIN_KEY_0,
    AUGMA_PLUGIN_KEY_DIGIT_1  = AUGMA_PLUGIN_KEY_1,
    AUGMA_PLUGIN_KEY_DIGIT_2  = AUGMA_PLUGIN_KEY_2,
    AUGMA_PLUGIN_KEY_DIGIT_3  = AUGMA_PLUGIN_KEY_3,
    AUGMA_PLUGIN_KEY_DIGIT_4  = AUGMA_PLUGIN_KEY_4,
    AUGMA_PLUGIN_KEY_DIGIT_5  = AUGMA_PLUGIN_KEY_5,
    AUGMA_PLUGIN_KEY_DIGIT_6  = AUGMA_PLUGIN_KEY_6,
    AUGMA_PLUGIN_KEY_DIGIT_7  = AUGMA_PLUGIN_KEY_7,
    AUGMA_PLUGIN_KEY_DIGIT_8  = AUGMA_PLUGIN_KEY_8,
    AUGMA_PLUGIN_KEY_DIGIT_9  = AUGMA_PLUGIN_KEY_9,
    AUGMA_PLUGIN_KEY_DIGIT_10 = AUGMA_PLUGIN_KEY_10,
    AUGMA_PLUGIN_KEY_DIGIT_11 = AUGMA_PLUGIN_KEY_11,
    AUGMA_PLUGIN_KEY_DIGIT_12 = AUGMA_PLUGIN_KEY_12,
} AugmaPluginKey;

/* AUGMA_PLUGIN_CTL_EXITED payload (uint32_t) */
typedef enum {
    AUGMA_PLUGIN_EXIT_NORMAL   = 0,
    AUGMA_PLUGIN_EXIT_APP      = 1,
    AUGMA_PLUGIN_EXIT_FEED_EOF = 2,
    AUGMA_PLUGIN_EXIT_ERROR    = 3,
} AugmaPluginExitReason;

#if !defined(__cplusplus)
_Static_assert(sizeof(AugmaPluginSession) == 712, "AugmaPluginSession must be 712 bytes");
#endif

/* Returns canonical JS remote key name ("up", "enter", "data", "0".."9", etc.) or NULL if invalid. */
const char *augma_plugin_key_name(uint32_t key);

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_PLUGIN_CTL_H */
