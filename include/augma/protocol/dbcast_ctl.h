#ifndef AUGMA_PROTOCOL_DBCAST_CTL_H
#define AUGMA_PROTOCOL_DBCAST_CTL_H

#include <augma/protocol/ctl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Data broadcast control protocol message types (AugmaCtlHdr.type) */
typedef enum {
    /* OSD -> Host (0x03xx) */
    AUGMA_DBCTL_OPEN       = 0x0301u,
    AUGMA_DBCTL_KEY        = 0x0302u,
    AUGMA_DBCTL_CLOSE      = 0x0303u,

    /* Host -> OSD (0x04xx) */
    AUGMA_DBCTL_READY      = 0x0401u,
    AUGMA_DBCTL_VIDEO_RECT = 0x0402u,
    AUGMA_DBCTL_EXITED     = 0x0403u,
} AugmaDbctlType;

typedef enum {
    AUGMA_DB_MODE_B24 = 1, /* ARIB STD-B24 (TS) */
    AUGMA_DB_MODE_B60 = 2, /* ARIB STD-B60 (TLV/MMT) */
} AugmaDbMode;

typedef enum {
    AUGMA_DB_SRC_ONAIR    = 1,
    AUGMA_DB_SRC_RECORDED = 2,
} AugmaDbInputSource;

/* AUGMA_DBCTL_OPEN (n_fds=1 [feed_fd]) */
typedef struct {
    uint8_t  mode;          /* AugmaDbMode: 1 = B24 (TS), 2 = B60 (TLV/MMT) */
    uint8_t  input_source;  /* AugmaDbInputSource: 1 = onair, 2 = recorded */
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
} AugmaDbctlOpen;           /* 712 bytes */

/* AUGMA_DBCTL_KEY payload (uint32_t) — Japanese ARIB 12-key remote */
typedef enum {
    AUGMA_DB_KEY_UP       = 1,
    AUGMA_DB_KEY_DOWN     = 2,
    AUGMA_DB_KEY_LEFT     = 3,
    AUGMA_DB_KEY_RIGHT    = 4,
    AUGMA_DB_KEY_ENTER    = 5,
    AUGMA_DB_KEY_BACK     = 6,
    AUGMA_DB_KEY_DATA     = 7,
    AUGMA_DB_KEY_BLUE     = 8,
    AUGMA_DB_KEY_RED      = 9,
    AUGMA_DB_KEY_GREEN    = 10,
    AUGMA_DB_KEY_YELLOW   = 11,
    AUGMA_DB_KEY_0        = 12,
    AUGMA_DB_KEY_1        = 13,
    AUGMA_DB_KEY_2        = 14,
    AUGMA_DB_KEY_3        = 15,
    AUGMA_DB_KEY_4        = 16,
    AUGMA_DB_KEY_5        = 17,
    AUGMA_DB_KEY_6        = 18,
    AUGMA_DB_KEY_7        = 19,
    AUGMA_DB_KEY_8        = 20,
    AUGMA_DB_KEY_9        = 21,
    AUGMA_DB_KEY_10       = 22,
    AUGMA_DB_KEY_11       = 23,
    AUGMA_DB_KEY_12       = 24,

    /* Aliases */
    AUGMA_DB_KEY_DIGIT_0  = AUGMA_DB_KEY_0,
    AUGMA_DB_KEY_DIGIT_1  = AUGMA_DB_KEY_1,
    AUGMA_DB_KEY_DIGIT_2  = AUGMA_DB_KEY_2,
    AUGMA_DB_KEY_DIGIT_3  = AUGMA_DB_KEY_3,
    AUGMA_DB_KEY_DIGIT_4  = AUGMA_DB_KEY_4,
    AUGMA_DB_KEY_DIGIT_5  = AUGMA_DB_KEY_5,
    AUGMA_DB_KEY_DIGIT_6  = AUGMA_DB_KEY_6,
    AUGMA_DB_KEY_DIGIT_7  = AUGMA_DB_KEY_7,
    AUGMA_DB_KEY_DIGIT_8  = AUGMA_DB_KEY_8,
    AUGMA_DB_KEY_DIGIT_9  = AUGMA_DB_KEY_9,
    AUGMA_DB_KEY_DIGIT_10 = AUGMA_DB_KEY_10,
    AUGMA_DB_KEY_DIGIT_11 = AUGMA_DB_KEY_11,
    AUGMA_DB_KEY_DIGIT_12 = AUGMA_DB_KEY_12,
} AugmaDbKey;

/* AUGMA_DBCTL_EXITED payload (uint32_t) */
typedef enum {
    AUGMA_DB_EXIT_NORMAL   = 0,
    AUGMA_DB_EXIT_APP      = 1,
    AUGMA_DB_EXIT_FEED_EOF = 2,
    AUGMA_DB_EXIT_ERROR    = 3,
} AugmaDbExitReason;

#if !defined(__cplusplus)
_Static_assert(sizeof(AugmaDbctlOpen) == 712, "AugmaDbctlOpen must be 712 bytes");
#endif

/* Returns canonical JS remote key name ("up", "enter", "data", "0".."9", etc.) or NULL if invalid. */
const char *augma_db_key_name(uint32_t key);

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_DBCAST_CTL_H */
