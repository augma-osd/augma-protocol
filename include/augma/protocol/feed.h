#ifndef AUGMA_PROTOCOL_FEED_H
#define AUGMA_PROTOCOL_FEED_H

#include <augma/protocol/sideband.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default hard cap on cached B60 carousel files per session: 24 MiB */
#define AUGMA_FEED_DEFAULT_CAP (24u * 1024u * 1024u)

/* Default TS coalescing ring buffer size when attached: 32 KiB */
#define AUGMA_FEED_TS_RING_CAP (32u * 1024u)

typedef struct AugmaFeed AugmaFeed;

/* Create a thread-safe binary broadcast feed cache and non-blocking stream writer.
 * If max_cache_bytes == 0, defaults to AUGMA_FEED_DEFAULT_CAP (24 MiB). */
AugmaFeed *augma_feed_new(size_t max_cache_bytes);

/* Close any attached fd and free all cached files, directories, entry, and buffers. */
void augma_feed_free(AugmaFeed *f);

/* Attach a SOCK_STREAM feed_fd (takes ownership of fd).
 * If another fd is already attached, closes it first.
 * Sets O_NONBLOCK, enqueues binary snapshot in deterministic order
 * (DIR_READY -> FILE -> APP_ENTRY), and attempts a non-blocking flush.
 * Returns 0 on success, -1 on error (and closes fd if fd >= 0). */
int augma_feed_attach(AugmaFeed *f, int fd);

/* Detach and close the active feed_fd (if any) WITHOUT clearing cached B60
 * directories, files, or app entry so re-attaching on the same service is instant. */
void augma_feed_detach(AugmaFeed *f);

/* Returns true if a feed_fd is currently attached. */
bool augma_feed_is_attached(AugmaFeed *f);

/* Returns the currently attached fd, or -1 if detached. */
int augma_feed_fd(AugmaFeed *f);

/* Returns true if there are buffered bytes pending write to feed_fd. */
bool augma_feed_has_pending_write(AugmaFeed *f);

/* Flush queued binary frames and coalesced TS packets non-blockingly.
 * Automatically detaches (closing fd while preserving B60 cache) on peer EOF/EPIPE.
 * Returns 1 if still attached, 0 if detached. */
int augma_feed_pump(AugmaFeed *f);

/* Push a single 188-byte MPEG-TS packet.
 * Never buffers TS when detached. When attached, coalesces in a 32 KiB ring buffer
 * and flushes non-blockingly. */
void augma_feed_push_ts(AugmaFeed *f, const uint8_t *pkt188);

/* Push raw MPEG-TS bytes (typically a multiple of 188 bytes).
 * Never buffers when detached. */
void augma_feed_push_ts_bytes(AugmaFeed *f, const uint8_t *data, size_t size);

/* Caption tracks are cached across attach; caption data is live only. */
void augma_feed_caption_track(AugmaFeed *f, uint64_t id, uint16_t component_tag, bool removed);
void augma_feed_caption_data(AugmaFeed *f, uint64_t id, uint8_t timing_mode,
                             uint8_t data_type, bool text, const void *data, size_t size);

/* Push a B60 file/directory/entry event:
 *   sb_type in { AUGMA_SB_FILE, AUGMA_SB_FILE_REMOVED, AUGMA_SB_APP_ENTRY,
 *                AUGMA_SB_DIR_READY, AUGMA_SB_DIR_REMOVE }.
 * path and mime are NUL-terminated (NULL treated as "").
 * Updates raw binary cache (enforcing max_cache_bytes for non-entry files) and
 * streams the binary AugmaSidebandHdr + AugmaSbFile frame live if attached. */
void augma_feed_push_file(AugmaFeed *f, uint32_t sb_type,
                          uint32_t ctx, uint32_t comp,
                          const char *path, const char *mime,
                          const void *data, size_t size);

/* Convenience dispatcher accepting a raw sideband payload buffer (matching AugmaSidebandType):
 * handles AUGMA_SB_RESET, AUGMA_SB_FILES_RESET, AUGMA_SB_TS, AUGMA_SB_FILE,
 * AUGMA_SB_FILE_REMOVED, AUGMA_SB_APP_ENTRY, AUGMA_SB_DIR_READY, AUGMA_SB_DIR_REMOVE. */
void augma_feed_push_event(AugmaFeed *f, uint32_t sb_type,
                           const void *payload, size_t size);

/* Clear cached B60 directories, files, and app entry (and TS ring when !files_only).
 * If attached, streams AUGMA_SB_FILES_RESET (files_only == true) or AUGMA_SB_RESET. */
void augma_feed_reset(AugmaFeed *f, bool files_only);

/* Return current cached B60 file bytes. */
size_t augma_feed_cache_bytes(AugmaFeed *f);

#ifdef __cplusplus
}
#endif

#endif /* AUGMA_PROTOCOL_FEED_H */
