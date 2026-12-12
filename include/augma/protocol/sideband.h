#ifndef AUGMA_PROTOCOL_SIDEBAND_H
#define AUGMA_PROTOCOL_SIDEBAND_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AUGMA_SB_CLOCK        = 1,
    AUGMA_SB_TLV_TRACK    = 2,
    AUGMA_SB_TLV_REMOVED  = 3,
    AUGMA_SB_TLV_AU       = 4,
    AUGMA_SB_TS           = 5,
    AUGMA_SB_B24          = 6,
    AUGMA_SB_RESET        = 7,
    AUGMA_SB_FILE         = 8,
    AUGMA_SB_FILE_REMOVED = 9,
    AUGMA_SB_FILES_RESET  = 10,
    AUGMA_SB_APP_ENTRY    = 11,
    AUGMA_SB_DIR_READY    = 12,
    AUGMA_SB_DIR_REMOVE   = 13,
    AUGMA_SB_CAPTION_TRACK = 14,
    AUGMA_SB_CAPTION_DATA  = 15,
} AugmaSidebandType;

typedef struct {
    uint32_t type; /* AugmaSidebandType */
    uint32_t size; /* payload byte count */
} AugmaSidebandHdr;

typedef struct {
    uint32_t context;
    uint32_t component;
    uint32_t path_size;
    uint32_t mime_size;
    uint32_t data_size;
} AugmaSbFile;

typedef struct {
    int64_t pts_ms;
} AugmaSbB24;

typedef struct {
    uint64_t id;
    char     language[48];
} AugmaSbTrack;

typedef struct {
    uint64_t id;
    uint16_t component_tag;
    uint8_t removed;
} AugmaSbCaptionTrack;

typedef struct {
    uint16_t component_tag;
    uint8_t timing_mode;
    uint8_t data_type;
    uint8_t text;
} AugmaSbCaptionData;

typedef struct {
    uint64_t id;
    int64_t  pts;
    int64_t  reference_pts;
    uint32_t timescale;
    uint32_t reference_timescale;
    uint32_t data_size;
    uint32_t resource_count;
    uint8_t  discontinuity;
    uint8_t  has_timing;
    uint8_t  timing;
    uint8_t  has_operation;
    uint8_t  operation;
    uint8_t  has_reference;
} AugmaSbAu;

typedef struct {
    uint32_t number;
    uint32_t type;
    uint32_t size;
} AugmaSbResource;

#if !defined(__cplusplus)
_Static_assert(sizeof(AugmaSidebandHdr) == 8, "AugmaSidebandHdr must be 8 bytes");
_Static_assert(sizeof(AugmaSbFile) == 20, "AugmaSbFile must be 20 bytes");
_Static_assert(sizeof(AugmaSbB24) == 8, "AugmaSbB24 must be 8 bytes");
_Static_assert(sizeof(AugmaSbTrack) == 56, "AugmaSbTrack must be 56 bytes");
_Static_assert(sizeof(AugmaSbResource) == 12, "AugmaSbResource must be 12 bytes");
#endif

static inline int augma_sideband_write(int fd, const void *data, size_t size) {
    const unsigned char *p = (const unsigned char *)data;
    while (size > 0) {
        ssize_t n = write(fd, p, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        p += (size_t)n;
        size -= (size_t)n;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_SIDEBAND_H */
