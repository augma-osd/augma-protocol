#include <augma/protocol/feed.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef MSG_NOSIGNAL
#define AUGMA_FEED_SEND_FLAGS (MSG_NOSIGNAL | MSG_DONTWAIT)
#else
#define AUGMA_FEED_SEND_FLAGS MSG_DONTWAIT
#endif

#define AUGMA_FEED_DIR_BUCKETS  64u
#define AUGMA_FEED_FILE_BUCKETS 256u
#define AUGMA_FEED_TS_FLUSH_AT  (188u * 64u)
#define AUGMA_FEED_TX_MAX_QUEUE (4u * 1024u * 1024u)

typedef struct FeedDirEntry {
    uint32_t             ctx;
    uint32_t             comp;
    char                *path;
    size_t               path_len;
    struct FeedDirEntry *hnext;
    struct FeedDirEntry *prev;
    struct FeedDirEntry *next;
} FeedDirEntry;

typedef struct FeedFileEntry {
    uint32_t              ctx;
    uint32_t              comp;
    char                 *path;
    size_t                path_len;
    char                 *mime;
    size_t                mime_len;
    uint8_t              *data;
    size_t                data_size;
    size_t                cache_size;
    struct FeedFileEntry *hnext;
    struct FeedFileEntry *prev;
    struct FeedFileEntry *next;
} FeedFileEntry;

typedef struct FeedCaptionTrack {
    AugmaSbCaptionTrack track;
    struct FeedCaptionTrack *next;
} FeedCaptionTrack;

struct AugmaFeed {
    pthread_mutex_t mu;
    size_t          max_cache_bytes;
    size_t          cache_bytes;

    FeedDirEntry   *dir_buckets[AUGMA_FEED_DIR_BUCKETS];
    FeedDirEntry   *dir_head;
    FeedDirEntry   *dir_tail;

    FeedFileEntry  *file_buckets[AUGMA_FEED_FILE_BUCKETS];
    FeedFileEntry  *file_head;
    FeedFileEntry  *file_tail;

    FeedCaptionTrack *caption_tracks;

    bool            has_entry;
    uint32_t        entry_ctx;
    uint32_t        entry_comp;
    char           *entry_path;
    size_t          entry_path_len;

    int             fd;
    uint8_t        *tx_buf;
    size_t          tx_cap;
    size_t          tx_head;
    size_t          tx_len;

    uint8_t         ts_ring[AUGMA_FEED_TS_RING_CAP];
    size_t          ts_head;
    size_t          ts_len;
};

static uint64_t hash_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool str_eq_len(const char *a, size_t alen, const char *b, size_t blen) {
    return alen == blen && (alen == 0 || memcmp(a, b, alen) == 0);
}

static void detach_locked(AugmaFeed *f) {
    if (f->fd >= 0) {
        close(f->fd);
        f->fd = -1;
    }
    f->tx_head = 0;
    f->tx_len  = 0;
    f->ts_head = 0;
    f->ts_len  = 0;
}

static int tx_append_locked(AugmaFeed *f, const void *data, size_t len) {
    if (len == 0) return 0;
    if (f->fd < 0) return 0;

    /* Compact existing bytes if head offset has grown. */
    if (f->tx_head > 0 && f->tx_head + f->tx_len + len > f->tx_cap) {
        if (f->tx_len > 0) {
            memmove(f->tx_buf, f->tx_buf + f->tx_head, f->tx_len);
        }
        f->tx_head = 0;
    }

    if (f->tx_head + f->tx_len + len > f->tx_cap) {
        size_t need = f->tx_len + len;
        size_t ncap = f->tx_cap ? f->tx_cap : 8192u;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2u) return -1;
            ncap *= 2u;
        }
        uint8_t *nbuf = (uint8_t *)realloc(f->tx_buf, ncap);
        if (!nbuf) return -1;
        f->tx_buf = nbuf;
        f->tx_cap = ncap;
    }

    memcpy(f->tx_buf + f->tx_head + f->tx_len, data, len);
    f->tx_len += len;
    return 0;
}

static void flush_tx_locked(AugmaFeed *f) {
    while (f->fd >= 0 && f->tx_len > 0) {
        ssize_t n = send(f->fd, f->tx_buf + f->tx_head, f->tx_len, AUGMA_FEED_SEND_FLAGS);
        if (n < 0 && errno == ENOTSOCK) {
            n = write(f->fd, f->tx_buf + f->tx_head, f->tx_len);
        }
        if (n > 0) {
            f->tx_head += (size_t)n;
            f->tx_len  -= (size_t)n;
            if (f->tx_len == 0) {
                f->tx_head = 0;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        /* Peer closed or fatal write error (EPIPE/ECONNRESET): detach while keeping B60 cache. */
        detach_locked(f);
        break;
    }
}

static void enqueue_caption_locked(AugmaFeed *f, uint32_t type,
                                   const void *header, size_t header_size,
                                   const void *data, size_t size) {
    if (f->fd < 0) return;
    if (size > UINT32_MAX - header_size) return;
    AugmaSidebandHdr frame = { type, (uint32_t)(header_size + size) };
    if (tx_append_locked(f, &frame, sizeof(frame)) < 0 ||
        tx_append_locked(f, header, header_size) < 0 ||
        (size && tx_append_locked(f, data, size) < 0)) {
        detach_locked(f);
        return;
    }
    flush_tx_locked(f);
}

static void clear_caption_tracks_locked(AugmaFeed *f) {
    while (f->caption_tracks) {
        FeedCaptionTrack *next = f->caption_tracks->next;
        free(f->caption_tracks);
        f->caption_tracks = next;
    }
}

static void drain_ts_ring_locked(AugmaFeed *f) {
    if (f->fd < 0 || f->ts_len == 0) return;
    if (f->tx_len >= AUGMA_FEED_TX_MAX_QUEUE) return;

    AugmaSidebandHdr hdr;
    hdr.type = AUGMA_SB_TS;
    hdr.size = (uint32_t)f->ts_len;

    if (tx_append_locked(f, &hdr, sizeof(hdr)) < 0) {
        return;
    }

    size_t first = AUGMA_FEED_TS_RING_CAP - f->ts_head;
    if (first > f->ts_len) first = f->ts_len;
    if (tx_append_locked(f, f->ts_ring + f->ts_head, first) < 0) {
        detach_locked(f);
        return;
    }
    if (f->ts_len > first) {
        if (tx_append_locked(f, f->ts_ring, f->ts_len - first) < 0) {
            detach_locked(f);
            return;
        }
    }

    f->ts_head = 0;
    f->ts_len  = 0;
}

static void enqueue_sb_file_locked(AugmaFeed *f, uint32_t sb_type,
                                   uint32_t ctx, uint32_t comp,
                                   const char *path, size_t path_len,
                                   const char *mime, size_t mime_len,
                                   const void *data, size_t data_size) {
    if (f->fd < 0) return;
    uint64_t payload_len = (uint64_t)sizeof(AugmaSbFile) + path_len + mime_len + data_size;
    if (payload_len > UINT32_MAX) return;

    drain_ts_ring_locked(f);

    AugmaSidebandHdr hdr;
    hdr.type = sb_type;
    hdr.size = (uint32_t)payload_len;

    AugmaSbFile sf;
    sf.context   = ctx;
    sf.component = comp;
    sf.path_size = (uint32_t)path_len;
    sf.mime_size = (uint32_t)mime_len;
    sf.data_size = (uint32_t)data_size;

    if (tx_append_locked(f, &hdr, sizeof(hdr)) < 0 ||
        tx_append_locked(f, &sf, sizeof(sf)) < 0 ||
        (path_len > 0 && tx_append_locked(f, path, path_len) < 0) ||
        (mime_len > 0 && tx_append_locked(f, mime, mime_len) < 0) ||
        (data_size > 0 && tx_append_locked(f, data, data_size) < 0)) {
        detach_locked(f);
    }
}

static void dir_remove_locked(AugmaFeed *f, const char *path, size_t path_len) {
    size_t b = (size_t)(hash_bytes(path, path_len) % AUGMA_FEED_DIR_BUCKETS);
    FeedDirEntry **pp = &f->dir_buckets[b];
    while (*pp) {
        FeedDirEntry *e = *pp;
        if (str_eq_len(e->path, e->path_len, path, path_len)) {
            *pp = e->hnext;
            if (e->prev) e->prev->next = e->next;
            else         f->dir_head   = e->next;
            if (e->next) e->next->prev = e->prev;
            else         f->dir_tail   = e->prev;
            free(e->path);
            free(e);
            return;
        }
        pp = &e->hnext;
    }
}

static void dir_upsert_locked(AugmaFeed *f, uint32_t ctx, uint32_t comp,
                              const char *path, size_t path_len) {
    size_t b = (size_t)(hash_bytes(path, path_len) % AUGMA_FEED_DIR_BUCKETS);
    for (FeedDirEntry *e = f->dir_buckets[b]; e; e = e->hnext) {
        if (str_eq_len(e->path, e->path_len, path, path_len)) {
            e->ctx  = ctx;
            e->comp = comp;
            return;
        }
    }

    FeedDirEntry *e = (FeedDirEntry *)calloc(1, sizeof(*e));
    if (!e) return;
    e->path = (char *)malloc(path_len + 1u);
    if (!e->path) {
        free(e);
        return;
    }
    if (path_len > 0) memcpy(e->path, path, path_len);
    e->path[path_len] = '\0';
    e->path_len = path_len;
    e->ctx      = ctx;
    e->comp     = comp;

    e->hnext = f->dir_buckets[b];
    f->dir_buckets[b] = e;

    e->prev = f->dir_tail;
    e->next = NULL;
    if (f->dir_tail) f->dir_tail->next = e;
    else             f->dir_head       = e;
    f->dir_tail = e;
}

static void file_unlink_and_free_locked(AugmaFeed *f, FeedFileEntry *e) {
    size_t b = (size_t)(hash_bytes(e->path, e->path_len) % AUGMA_FEED_FILE_BUCKETS);
    FeedFileEntry **pp = &f->file_buckets[b];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hnext;
            break;
        }
        pp = &(*pp)->hnext;
    }

    if (e->prev) e->prev->next = e->next;
    else         f->file_head  = e->next;
    if (e->next) e->next->prev = e->prev;
    else         f->file_tail  = e->prev;

    f->cache_bytes -= e->cache_size;
    free(e->path);
    free(e->mime);
    free(e->data);
    free(e);
}

static FeedFileEntry *file_find_locked(AugmaFeed *f, const char *path, size_t path_len) {
    size_t b = (size_t)(hash_bytes(path, path_len) % AUGMA_FEED_FILE_BUCKETS);
    for (FeedFileEntry *e = f->file_buckets[b]; e; e = e->hnext) {
        if (str_eq_len(e->path, e->path_len, path, path_len)) {
            return e;
        }
    }
    return NULL;
}

static void file_remove_locked(AugmaFeed *f, const char *path, size_t path_len) {
    FeedFileEntry *e = file_find_locked(f, path, path_len);
    if (e) file_unlink_and_free_locked(f, e);
}

static bool is_entry_path_locked(const AugmaFeed *f, const char *path, size_t path_len) {
    return f->has_entry && str_eq_len(f->entry_path, f->entry_path_len, path, path_len);
}

static void file_upsert_locked(AugmaFeed *f, uint32_t ctx, uint32_t comp,
                               const char *path, size_t path_len,
                               const char *mime, size_t mime_len,
                               const void *data, size_t data_size) {
    size_t need_bytes = path_len + mime_len + data_size;
    FeedFileEntry *existing = file_find_locked(f, path, path_len);
    size_t base_bytes = existing ? (f->cache_bytes - existing->cache_size) : f->cache_bytes;

    if (need_bytes > f->max_cache_bytes) {
        /* Single file larger than entire cap: remove stale version if present, skip caching. */
        if (existing) file_unlink_and_free_locked(f, existing);
        return;
    }

    if (base_bytes + need_bytes > f->max_cache_bytes) {
        if (is_entry_path_locked(f, path, path_len)) {
            /* Protect the entry document by evicting oldest non-entry files until it fits. */
            if (existing) {
                file_unlink_and_free_locked(f, existing);
                existing = NULL;
            }
            FeedFileEntry *cur = f->file_head;
            while (cur && f->cache_bytes + need_bytes > f->max_cache_bytes) {
                FeedFileEntry *next = cur->next;
                if (!is_entry_path_locked(f, cur->path, cur->path_len)) {
                    file_unlink_and_free_locked(f, cur);
                }
                cur = next;
            }
            if (f->cache_bytes + need_bytes > f->max_cache_bytes) {
                return;
            }
        } else {
            /* Non-entry file exceeds 24 MiB hard cap: remove stale version if present and skip caching. */
            if (existing) file_unlink_and_free_locked(f, existing);
            return;
        }
    }

    char *new_mime = (char *)malloc(mime_len + 1u);
    uint8_t *new_data = (data_size > 0) ? (uint8_t *)malloc(data_size) : NULL;
    if (!new_mime || (data_size > 0 && !new_data)) {
        free(new_mime);
        free(new_data);
        return;
    }
    if (mime_len > 0) memcpy(new_mime, mime, mime_len);
    new_mime[mime_len] = '\0';
    if (data_size > 0 && data) memcpy(new_data, data, data_size);

    if (existing) {
        f->cache_bytes -= existing->cache_size;
        free(existing->mime);
        free(existing->data);
        existing->ctx        = ctx;
        existing->comp       = comp;
        existing->mime       = new_mime;
        existing->mime_len   = mime_len;
        existing->data       = new_data;
        existing->data_size  = data_size;
        existing->cache_size = need_bytes;
        f->cache_bytes      += need_bytes;
        return;
    }

    FeedFileEntry *e = (FeedFileEntry *)calloc(1, sizeof(*e));
    char *new_path = (char *)malloc(path_len + 1u);
    if (!e || !new_path) {
        free(e);
        free(new_path);
        free(new_mime);
        free(new_data);
        return;
    }
    if (path_len > 0) memcpy(new_path, path, path_len);
    new_path[path_len] = '\0';

    e->ctx        = ctx;
    e->comp       = comp;
    e->path       = new_path;
    e->path_len   = path_len;
    e->mime       = new_mime;
    e->mime_len   = mime_len;
    e->data       = new_data;
    e->data_size  = data_size;
    e->cache_size = need_bytes;

    size_t b = (size_t)(hash_bytes(path, path_len) % AUGMA_FEED_FILE_BUCKETS);
    e->hnext = f->file_buckets[b];
    f->file_buckets[b] = e;

    e->prev = f->file_tail;
    e->next = NULL;
    if (f->file_tail) f->file_tail->next = e;
    else              f->file_head       = e;
    f->file_tail = e;

    f->cache_bytes += need_bytes;
}

static void clear_cache_locked(AugmaFeed *f) {
    FeedDirEntry *d = f->dir_head;
    while (d) {
        FeedDirEntry *next = d->next;
        free(d->path);
        free(d);
        d = next;
    }
    memset(f->dir_buckets, 0, sizeof(f->dir_buckets));
    f->dir_head = NULL;
    f->dir_tail = NULL;

    FeedFileEntry *fe = f->file_head;
    while (fe) {
        FeedFileEntry *next = fe->next;
        free(fe->path);
        free(fe->mime);
        free(fe->data);
        free(fe);
        fe = next;
    }
    memset(f->file_buckets, 0, sizeof(f->file_buckets));
    f->file_head   = NULL;
    f->file_tail   = NULL;
    f->cache_bytes = 0;

    free(f->entry_path);
    f->entry_path     = NULL;
    f->entry_path_len = 0;
    f->entry_ctx      = 0;
    f->entry_comp     = 0;
    f->has_entry      = false;
}

static void push_file_len_locked(AugmaFeed *f, uint32_t sb_type,
                                 uint32_t ctx, uint32_t comp,
                                 const char *path, size_t path_len,
                                 const char *mime, size_t mime_len,
                                 const void *data, size_t data_size) {
    switch (sb_type) {
    case AUGMA_SB_FILE:
        file_upsert_locked(f, ctx, comp, path, path_len, mime, mime_len, data, data_size);
        enqueue_sb_file_locked(f, sb_type, ctx, comp, path, path_len, mime, mime_len, data, data_size);
        break;
    case AUGMA_SB_FILE_REMOVED:
        file_remove_locked(f, path, path_len);
        enqueue_sb_file_locked(f, sb_type, ctx, comp, path, path_len, NULL, 0, NULL, 0);
        break;
    case AUGMA_SB_DIR_READY:
        dir_upsert_locked(f, ctx, comp, path, path_len);
        enqueue_sb_file_locked(f, sb_type, ctx, comp, path, path_len, NULL, 0, NULL, 0);
        break;
    case AUGMA_SB_DIR_REMOVE:
        dir_remove_locked(f, path, path_len);
        enqueue_sb_file_locked(f, sb_type, ctx, comp, path, path_len, NULL, 0, NULL, 0);
        break;
    case AUGMA_SB_APP_ENTRY: {
        char *copy = (char *)malloc(path_len + 1u);
        if (copy) {
            if (path_len > 0) memcpy(copy, path, path_len);
            copy[path_len] = '\0';
            free(f->entry_path);
            f->entry_path     = copy;
            f->entry_path_len = path_len;
            f->entry_ctx      = ctx;
            f->entry_comp     = comp;
            f->has_entry      = true;
        }
        enqueue_sb_file_locked(f, sb_type, ctx, comp, path, path_len, NULL, 0, NULL, 0);
        break;
    }
    default:
        return;
    }

    flush_tx_locked(f);
}

static void push_ts_bytes_locked(AugmaFeed *f, const uint8_t *data, size_t size) {
    if (f->fd < 0 || !data || size == 0) {
        /* Never buffer AUGMA_SB_TS while detached. */
        return;
    }

    while (size > 0) {
        size_t chunk = size;
        if (chunk > AUGMA_FEED_TS_RING_CAP) {
            /* Keep the newest ring-sized tail if an oversized chunk is pushed at once. */
            data += (chunk - AUGMA_FEED_TS_RING_CAP);
            chunk = AUGMA_FEED_TS_RING_CAP;
            size  = chunk;
        }

        if (f->ts_len + chunk > AUGMA_FEED_TS_RING_CAP) {
            drain_ts_ring_locked(f);
            flush_tx_locked(f);
            if (f->fd < 0) return;

            /* If tx queue is backed up, drop oldest bytes from ts_ring to stay bounded at 32 KiB. */
            if (f->ts_len + chunk > AUGMA_FEED_TS_RING_CAP) {
                size_t drop = (f->ts_len + chunk) - AUGMA_FEED_TS_RING_CAP;
                /* Align drop up to 188-byte packet boundary when possible. */
                if (drop < f->ts_len && (drop % 188u) != 0) {
                    size_t aligned = ((drop + 187u) / 188u) * 188u;
                    if (aligned <= f->ts_len) drop = aligned;
                }
                if (drop >= f->ts_len) {
                    f->ts_head = 0;
                    f->ts_len  = 0;
                } else {
                    f->ts_head = (f->ts_head + drop) % AUGMA_FEED_TS_RING_CAP;
                    f->ts_len -= drop;
                }
            }
        }

        size_t tail = (f->ts_head + f->ts_len) % AUGMA_FEED_TS_RING_CAP;
        size_t first = AUGMA_FEED_TS_RING_CAP - tail;
        if (first > chunk) first = chunk;
        memcpy(f->ts_ring + tail, data, first);
        if (chunk > first) {
            memcpy(f->ts_ring, data + first, chunk - first);
        }
        f->ts_len += chunk;
        data += chunk;
        size -= chunk;

        if (f->ts_len >= AUGMA_FEED_TS_FLUSH_AT) {
            drain_ts_ring_locked(f);
            flush_tx_locked(f);
            if (f->fd < 0) return;
        }
    }
}

static void reset_locked(AugmaFeed *f, bool files_only) {
    clear_cache_locked(f);
    if (!files_only) {
        clear_caption_tracks_locked(f);
        f->ts_head = 0;
        f->ts_len  = 0;
    } else {
        drain_ts_ring_locked(f);
    }
    if (f->fd >= 0) {
        AugmaSidebandHdr hdr;
        hdr.type = files_only ? AUGMA_SB_FILES_RESET : AUGMA_SB_RESET;
        hdr.size = 0;
        if (tx_append_locked(f, &hdr, sizeof(hdr)) < 0) {
            detach_locked(f);
            return;
        }
        flush_tx_locked(f);
    }
}

AugmaFeed *augma_feed_new(size_t max_cache_bytes) {
    AugmaFeed *f = (AugmaFeed *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    if (pthread_mutex_init(&f->mu, NULL) != 0) {
        free(f);
        return NULL;
    }
    f->max_cache_bytes = (max_cache_bytes == 0) ? AUGMA_FEED_DEFAULT_CAP : max_cache_bytes;
    f->fd = -1;
    return f;
}

void augma_feed_free(AugmaFeed *f) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    detach_locked(f);
    clear_cache_locked(f);
    clear_caption_tracks_locked(f);
    free(f->tx_buf);
    f->tx_buf = NULL;
    f->tx_cap = 0;
    pthread_mutex_unlock(&f->mu);
    pthread_mutex_destroy(&f->mu);
    free(f);
}

int augma_feed_attach(AugmaFeed *f, int fd) {
    if (!f || fd < 0) {
        if (fd >= 0) close(fd);
        errno = EINVAL;
        return -1;
    }

    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    pthread_mutex_lock(&f->mu);
    if (f->fd >= 0) {
        detach_locked(f);
    }
    f->fd = fd;

    for (FeedCaptionTrack *t = f->caption_tracks; t && f->fd >= 0; t = t->next)
        enqueue_caption_locked(f, AUGMA_SB_CAPTION_TRACK, &t->track, sizeof(t->track), NULL, 0);

    /* Deterministic snapshot replay order: DIR_READY -> FILE -> APP_ENTRY */
    for (FeedDirEntry *d = f->dir_head; d && f->fd >= 0; d = d->next) {
        enqueue_sb_file_locked(f, AUGMA_SB_DIR_READY, d->ctx, d->comp,
                               d->path, d->path_len, NULL, 0, NULL, 0);
    }
    for (FeedFileEntry *fe = f->file_head; fe && f->fd >= 0; fe = fe->next) {
        enqueue_sb_file_locked(f, AUGMA_SB_FILE, fe->ctx, fe->comp,
                               fe->path, fe->path_len,
                               fe->mime, fe->mime_len,
                               fe->data, fe->data_size);
    }
    if (f->has_entry && f->fd >= 0) {
        enqueue_sb_file_locked(f, AUGMA_SB_APP_ENTRY, f->entry_ctx, f->entry_comp,
                               f->entry_path, f->entry_path_len, NULL, 0, NULL, 0);
    }

    flush_tx_locked(f);
    pthread_mutex_unlock(&f->mu);
    return 0;
}

void augma_feed_detach(AugmaFeed *f) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    detach_locked(f);
    pthread_mutex_unlock(&f->mu);
}

bool augma_feed_is_attached(AugmaFeed *f) {
    if (!f) return false;
    pthread_mutex_lock(&f->mu);
    bool attached = (f->fd >= 0);
    pthread_mutex_unlock(&f->mu);
    return attached;
}

int augma_feed_fd(AugmaFeed *f) {
    if (!f) return -1;
    pthread_mutex_lock(&f->mu);
    int fd = f->fd;
    pthread_mutex_unlock(&f->mu);
    return fd;
}

bool augma_feed_has_pending_write(AugmaFeed *f) {
    if (!f) return false;
    pthread_mutex_lock(&f->mu);
    bool pending = (f->fd >= 0) && (f->tx_len > 0 || f->ts_len > 0);
    pthread_mutex_unlock(&f->mu);
    return pending;
}

int augma_feed_pump(AugmaFeed *f) {
    if (!f) return 0;
    pthread_mutex_lock(&f->mu);
    if (f->fd < 0) {
        pthread_mutex_unlock(&f->mu);
        return 0;
    }

    drain_ts_ring_locked(f);
    flush_tx_locked(f);

    if (f->fd >= 0) {
        /* Detect peer close/hangup even when idle. */
        struct pollfd pfd;
        pfd.fd      = f->fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 0);
        if (pr > 0) {
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                detach_locked(f);
            } else if (pfd.revents & POLLIN) {
                char probe;
                ssize_t rn = recv(f->fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
                if (rn == 0 || (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                                errno != EINTR && errno != ENOTSOCK)) {
                    detach_locked(f);
                }
            }
        }
    }

    int attached = (f->fd >= 0) ? 1 : 0;
    pthread_mutex_unlock(&f->mu);
    return attached;
}

void augma_feed_push_ts(AugmaFeed *f, const uint8_t *pkt188) {
    if (!f || !pkt188) return;
    pthread_mutex_lock(&f->mu);
    push_ts_bytes_locked(f, pkt188, 188u);
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_push_ts_bytes(AugmaFeed *f, const uint8_t *data, size_t size) {
    if (!f || !data || size == 0) return;
    pthread_mutex_lock(&f->mu);
    push_ts_bytes_locked(f, data, size);
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_caption_track(AugmaFeed *f, uint64_t id, uint16_t tag, bool removed) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    FeedCaptionTrack **slot = &f->caption_tracks;
    while (*slot && (*slot)->track.id != id) slot = &(*slot)->next;
    if (removed) {
        if (*slot) {
            FeedCaptionTrack *old = *slot;
            *slot = old->next;
            old->track.removed = 1;
            enqueue_caption_locked(f, AUGMA_SB_CAPTION_TRACK, &old->track, sizeof(old->track), NULL, 0);
            free(old);
        }
    } else {
        if (!*slot) *slot = calloc(1, sizeof(**slot));
        if (*slot) {
            (*slot)->track = (AugmaSbCaptionTrack){ .id = id, .component_tag = tag };
            enqueue_caption_locked(f, AUGMA_SB_CAPTION_TRACK, &(*slot)->track, sizeof((*slot)->track), NULL, 0);
        }
    }
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_caption_data(AugmaFeed *f, uint64_t id, uint8_t timing_mode,
                             uint8_t data_type, bool text, const void *data, size_t size) {
    if (!f || !data) return;
    pthread_mutex_lock(&f->mu);
    for (FeedCaptionTrack *t = f->caption_tracks; t; t = t->next) {
        if (t->track.id != id) continue;
        AugmaSbCaptionData header = { t->track.component_tag, timing_mode, data_type, text };
        enqueue_caption_locked(f, AUGMA_SB_CAPTION_DATA, &header, sizeof(header), data, size);
        break;
    }
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_push_file(AugmaFeed *f, uint32_t sb_type,
                          uint32_t ctx, uint32_t comp,
                          const char *path, const char *mime,
                          const void *data, size_t size) {
    if (!f) return;
    if (!path) path = "";
    if (!mime) mime = "";
    size_t path_len = strlen(path);
    size_t mime_len = strlen(mime);
    if (!data) size = 0;

    pthread_mutex_lock(&f->mu);
    push_file_len_locked(f, sb_type, ctx, comp, path, path_len, mime, mime_len, data, size);
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_push_event(AugmaFeed *f, uint32_t sb_type,
                           const void *payload, size_t size) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    if (sb_type == AUGMA_SB_RESET) {
        reset_locked(f, false);
    } else if (sb_type == AUGMA_SB_FILES_RESET) {
        reset_locked(f, true);
    } else if (sb_type == AUGMA_SB_TS) {
        if (payload && size > 0) {
            push_ts_bytes_locked(f, (const uint8_t *)payload, size);
        }
    } else if (sb_type == AUGMA_SB_FILE || sb_type == AUGMA_SB_FILE_REMOVED ||
               sb_type == AUGMA_SB_APP_ENTRY || sb_type == AUGMA_SB_DIR_READY ||
               sb_type == AUGMA_SB_DIR_REMOVE) {
        if (payload && size >= sizeof(AugmaSbFile)) {
            AugmaSbFile sf;
            memcpy(&sf, payload, sizeof(sf));
            if ((uint64_t)sizeof(sf) + sf.path_size + sf.mime_size + sf.data_size == size) {
                const char *base = (const char *)payload + sizeof(sf);
                const char *path = base;
                const char *mime = base + sf.path_size;
                const void *data = base + sf.path_size + sf.mime_size;
                push_file_len_locked(f, sb_type, sf.context, sf.component,
                                     path, sf.path_size, mime, sf.mime_size,
                                     data, sf.data_size);
            }
        }
    }
    pthread_mutex_unlock(&f->mu);
}

void augma_feed_reset(AugmaFeed *f, bool files_only) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    reset_locked(f, files_only);
    pthread_mutex_unlock(&f->mu);
}

size_t augma_feed_cache_bytes(AugmaFeed *f) {
    if (!f) return 0;
    pthread_mutex_lock(&f->mu);
    size_t bytes = f->cache_bytes;
    pthread_mutex_unlock(&f->mu);
    return bytes;
}
