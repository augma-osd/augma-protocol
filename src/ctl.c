#include <augma/protocol/ctl.h>
#include <augma/protocol/plugin_ctl.h>
#include <augma/protocol/player_ctl.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#ifdef MSG_NOSIGNAL
#define AUGMA_SEND_FLAGS MSG_NOSIGNAL
#else
#define AUGMA_SEND_FLAGS 0
#endif

static void set_fd_cloexec(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0 && !(flags & FD_CLOEXEC)) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void augma_ctl_frame_close_fds(AugmaCtlFrame *f) {
    if (!f) return;
    for (size_t i = 0; i < AUGMA_CTL_MAX_FDS; i++) {
        if (f->fds[i] >= 0) {
            close(f->fds[i]);
            f->fds[i] = -1;
        }
    }
}

int augma_ctl_send(int fd, uint16_t type, uint32_t seq,
                   const void *payload, uint32_t size,
                   const int *fds, uint8_t n_fds) {
    if (fd < 0 || size > AUGMA_CTL_MAX_PAYLOAD || n_fds > AUGMA_CTL_MAX_FDS) {
        errno = EINVAL;
        return -1;
    }
    if ((size > 0 && !payload) || (n_fds > 0 && !fds)) {
        errno = EINVAL;
        return -1;
    }
    for (uint8_t i = 0; i < n_fds; i++) {
        if (fds[i] < 0) {
            errno = EBADF;
            return -1;
        }
    }

    AugmaCtlHdr hdr;
    hdr.magic   = AUGMA_CTL_MAGIC;
    hdr.version = AUGMA_CTL_VERSION;
    hdr.n_fds   = n_fds;
    hdr.type    = type;
    hdr.flags   = 0;
    hdr.seq     = seq;
    hdr.size    = size;

    const size_t total = sizeof(hdr) + (size_t)size;
    size_t sent = 0;
    bool fds_sent = (n_fds == 0);

    union {
        char buf[CMSG_SPACE(sizeof(int) * AUGMA_CTL_MAX_FDS)];
        struct cmsghdr align;
    } cbuf;

    while (sent < total) {
        struct iovec iov[2];
        int iovcnt = 0;

        if (sent < sizeof(hdr)) {
            iov[iovcnt].iov_base = (uint8_t *)&hdr + sent;
            iov[iovcnt].iov_len  = sizeof(hdr) - sent;
            iovcnt++;
            if (size > 0) {
                iov[iovcnt].iov_base = (void *)payload;
                iov[iovcnt].iov_len  = size;
                iovcnt++;
            }
        } else {
            size_t poff = sent - sizeof(hdr);
            iov[iovcnt].iov_base = (uint8_t *)payload + poff;
            iov[iovcnt].iov_len  = (size_t)size - poff;
            iovcnt++;
        }

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov    = iov;
        msg.msg_iovlen = iovcnt;

        if (!fds_sent) {
            memset(&cbuf, 0, sizeof(cbuf));
            msg.msg_control    = cbuf.buf;
            msg.msg_controllen = (socklen_t)CMSG_SPACE(sizeof(int) * (size_t)n_fds);

            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type  = SCM_RIGHTS;
            cmsg->cmsg_len   = (socklen_t)CMSG_LEN(sizeof(int) * (size_t)n_fds);
            memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * (size_t)n_fds);
        }

        ssize_t n = sendmsg(fd, &msg, AUGMA_SEND_FLAGS);
        if (n < 0 && errno == ENOTSOCK && n_fds == 0) {
            n = writev(fd, iov, iovcnt);
        }

        if (n > 0) {
            sent += (size_t)n;
            fds_sent = true;
            continue;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (sent == 0) {
                errno = EAGAIN;
                return -1;
            }
            /* Frame is partially written: wait briefly for POLLOUT to avoid stream corruption. */
            struct pollfd pfd;
            pfd.fd      = fd;
            pfd.events  = POLLOUT;
            pfd.revents = 0;
            int pr;
            do {
                pr = poll(&pfd, 1, 2000);
            } while (pr < 0 && errno == EINTR);
            if (pr == 0) {
                errno = ETIMEDOUT;
                return -1;
            }
            if (pr < 0) {
                return -1;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                errno = EPIPE;
                return -1;
            }
            continue;
        }
        return -1;
    }

    return 0;
}

void augma_ctl_reader_init(AugmaCtlReader *r) {
    if (!r) return;
    memset(r, 0, sizeof(*r));
    for (size_t i = 0; i < AUGMA_CTL_FD_QUEUE_CAP; i++) {
        r->fd_queue[i] = -1;
    }
}

void augma_ctl_reader_reset(AugmaCtlReader *r) {
    if (!r) return;
    while (r->fd_count > 0) {
        int fd = r->fd_queue[r->fd_head];
        r->fd_queue[r->fd_head] = -1;
        if (fd >= 0) close(fd);
        r->fd_head = (r->fd_head + 1u) % AUGMA_CTL_FD_QUEUE_CAP;
        r->fd_count--;
    }
    r->fd_head   = 0;
    r->read_pos  = 0;
    r->write_pos = 0;
}

void augma_ctl_reader_destroy(AugmaCtlReader *r) {
    if (!r) return;
    augma_ctl_reader_reset(r);
    free(r->buf);
    r->buf = NULL;
    r->cap = 0;
}

static int reader_push_fd(AugmaCtlReader *r, int fd) {
    if (r->fd_count >= AUGMA_CTL_FD_QUEUE_CAP) {
        return -1;
    }
    size_t tail = (r->fd_head + r->fd_count) % AUGMA_CTL_FD_QUEUE_CAP;
    r->fd_queue[tail] = fd;
    r->fd_count++;
    return 0;
}

static int reader_pop_fd(AugmaCtlReader *r) {
    if (r->fd_count == 0) return -1;
    int fd = r->fd_queue[r->fd_head];
    r->fd_queue[r->fd_head] = -1;
    r->fd_head = (r->fd_head + 1u) % AUGMA_CTL_FD_QUEUE_CAP;
    r->fd_count--;
    return fd;
}

static int reader_try_pop_frame(AugmaCtlReader *r, AugmaCtlFrame *out) {
    size_t avail = r->write_pos - r->read_pos;
    if (avail < sizeof(AugmaCtlHdr)) {
        return 0;
    }

    AugmaCtlHdr hdr;
    memcpy(&hdr, r->buf + r->read_pos, sizeof(hdr));
    if (hdr.magic != AUGMA_CTL_MAGIC ||
        hdr.version != AUGMA_CTL_VERSION ||
        hdr.n_fds > AUGMA_CTL_MAX_FDS ||
        hdr.size > AUGMA_CTL_MAX_PAYLOAD) {
        augma_ctl_reader_reset(r);
        errno = EPROTO;
        return -1;
    }

    size_t frame_len = sizeof(AugmaCtlHdr) + (size_t)hdr.size;
    if (avail < frame_len) {
        return 0;
    }

    if (r->fd_count < (size_t)hdr.n_fds) {
        augma_ctl_reader_reset(r);
        errno = EPROTO;
        return -1;
    }

    out->hdr     = hdr;
    out->payload = (hdr.size > 0) ? (r->buf + r->read_pos + sizeof(AugmaCtlHdr)) : NULL;
    for (size_t i = 0; i < AUGMA_CTL_MAX_FDS; i++) {
        out->fds[i] = -1;
    }
    for (uint8_t i = 0; i < hdr.n_fds; i++) {
        out->fds[i] = reader_pop_fd(r);
    }

    r->read_pos += frame_len;
    return 1;
}

static int reader_ensure_space(AugmaCtlReader *r) {
    size_t avail = r->write_pos - r->read_pos;
    if (r->read_pos > 0) {
        if (avail > 0) {
            memmove(r->buf, r->buf + r->read_pos, avail);
        }
        r->read_pos  = 0;
        r->write_pos = avail;
    }

    const size_t max_buf = sizeof(AugmaCtlHdr) + AUGMA_CTL_MAX_PAYLOAD;
    size_t needed = 4096u;
    if (avail >= sizeof(AugmaCtlHdr)) {
        AugmaCtlHdr hdr;
        memcpy(&hdr, r->buf, sizeof(hdr));
        if (hdr.size <= AUGMA_CTL_MAX_PAYLOAD) {
            size_t frame_len = sizeof(AugmaCtlHdr) + (size_t)hdr.size;
            if (frame_len > needed) needed = frame_len;
        }
    }
    if (needed > max_buf) needed = max_buf;

    if (r->cap < needed) {
        size_t new_cap = (r->cap == 0) ? 4096u : r->cap;
        while (new_cap < needed) {
            new_cap *= 2u;
        }
        if (new_cap > max_buf) new_cap = max_buf;
        uint8_t *nbuf = (uint8_t *)realloc(r->buf, new_cap);
        if (!nbuf) {
            augma_ctl_reader_reset(r);
            errno = ENOMEM;
            return -1;
        }
        r->buf = nbuf;
        r->cap = new_cap;
    }

    if (r->write_pos >= r->cap) {
        /* Should never happen for valid frames; guard against zero-length read. */
        augma_ctl_reader_reset(r);
        errno = EPROTO;
        return -1;
    }
    return 0;
}

int augma_ctl_reader_step(AugmaCtlReader *r, int fd, AugmaCtlFrame *out) {
    if (!r || !out || fd < 0) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < AUGMA_CTL_MAX_FDS; i++) {
        out->fds[i] = -1;
    }

    for (;;) {
        int rc = reader_try_pop_frame(r, out);
        if (rc != 0) {
            return rc;
        }

        if (reader_ensure_space(r) < 0) {
            return -1;
        }

        struct iovec iov;
        iov.iov_base = r->buf + r->write_pos;
        iov.iov_len  = r->cap - r->write_pos;

        union {
            char buf[CMSG_SPACE(sizeof(int) * 16u)];
            struct cmsghdr align;
        } cbuf;
        memset(&cbuf, 0, sizeof(cbuf));

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov        = &iov;
        msg.msg_iovlen     = 1;
        msg.msg_control    = cbuf.buf;
        msg.msg_controllen = sizeof(cbuf.buf);

        int rflags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
        rflags |= MSG_CMSG_CLOEXEC;
#endif

        ssize_t n = recvmsg(fd, &msg, rflags);
        bool used_read_fallback = false;
        if (n < 0 && errno == ENOTSOCK) {
            used_read_fallback = true;
            n = read(fd, iov.iov_base, iov.iov_len);
        }

        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            int saved = errno;
            augma_ctl_reader_reset(r);
            errno = saved;
            return -1;
        }

        /* Always harvest any SCM_RIGHTS fds so none leak even on error/EOF. */
        bool fd_overflow = false;
        if (!used_read_fallback) {
            for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
                 cmsg != NULL;
                 cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                    if (cmsg->cmsg_len < CMSG_LEN(0)) continue;
                    size_t data_len = (size_t)cmsg->cmsg_len - CMSG_LEN(0);
                    size_t count    = data_len / sizeof(int);
                    const unsigned char *raw = CMSG_DATA(cmsg);
                    for (size_t i = 0; i < count; i++) {
                        int rfd = -1;
                        memcpy(&rfd, raw + i * sizeof(int), sizeof(int));
#ifndef MSG_CMSG_CLOEXEC
                        set_fd_cloexec(rfd);
#endif
                        if (!fd_overflow && reader_push_fd(r, rfd) == 0) {
                            /* queued */
                        } else {
                            fd_overflow = true;
                            if (rfd >= 0) close(rfd);
                        }
                    }
                }
            }
            if (fd_overflow || (msg.msg_flags & MSG_CTRUNC)) {
                augma_ctl_reader_reset(r);
                errno = EPROTO;
                return -1;
            }
        }

        if (n == 0) {
            bool clean_eof = (r->write_pos == r->read_pos) && (r->fd_count == 0);
            augma_ctl_reader_reset(r);
            errno = clean_eof ? 0 : EPROTO;
            return -1;
        }

        r->write_pos += (size_t)n;
    }
}

int augma_pctl_send_play_url(int fd, uint32_t seq, int media_fd,
                             uint8_t format, uint16_t service_id,
                             const char *url, const char *expect_mime,
                             const char *const *headers, uint16_t n_headers) {
    if (!url || !url[0]) {
        errno = EINVAL;
        return -1;
    }
    if (n_headers > 0 && !headers) {
        errno = EINVAL;
        return -1;
    }
    if (!expect_mime) expect_mime = "";

    size_t url_len  = strlen(url);
    size_t mime_len = strlen(expect_mime);
    size_t hdr_blob = 0;
    for (uint16_t i = 0; i < n_headers; i++) {
        if (!headers[i]) {
            errno = EINVAL;
            return -1;
        }
        hdr_blob += strlen(headers[i]) + 1u;
    }

    if (url_len > UINT16_MAX || mime_len > UINT16_MAX || hdr_blob > UINT16_MAX) {
        errno = EMSGSIZE;
        return -1;
    }

    size_t total = sizeof(AugmaPctlPlayUrlHdr) + (url_len + 1u) + (mime_len + 1u) + hdr_blob;
    if (total > AUGMA_CTL_MAX_PAYLOAD) {
        errno = EMSGSIZE;
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }

    AugmaPctlPlayUrlHdr ph;
    ph.format           = format;
    ph.reserved         = 0;
    ph.service_id       = service_id;
    ph.url_len          = (uint16_t)url_len;
    ph.mime_len         = (uint16_t)mime_len;
    ph.n_headers        = n_headers;
    ph.headers_blob_len = (uint16_t)hdr_blob;

    size_t off = 0;
    memcpy(buf + off, &ph, sizeof(ph));
    off += sizeof(ph);
    memcpy(buf + off, url, url_len + 1u);
    off += url_len + 1u;
    memcpy(buf + off, expect_mime, mime_len + 1u);
    off += mime_len + 1u;
    for (uint16_t i = 0; i < n_headers; i++) {
        size_t len = strlen(headers[i]) + 1u;
        memcpy(buf + off, headers[i], len);
        off += len;
    }

    int send_fds[1] = { media_fd };
    uint8_t nfds = (media_fd >= 0) ? 1u : 0u;
    int rc = augma_ctl_send(fd, AUGMA_PCTL_PLAY_URL, seq, buf, (uint32_t)total,
                            nfds ? send_fds : NULL, nfds);
    int saved = errno;
    free(buf);
    errno = saved;
    return rc;
}

int augma_pctl_parse_play_url(const void *payload, uint32_t size,
                              AugmaPctlPlayUrlHdr *hdr_out,
                              const char **url_out,
                              const char **mime_out,
                              const char **headers_out,
                              uint16_t max_headers) {
    if (!payload || size < sizeof(AugmaPctlPlayUrlHdr)) {
        errno = EPROTO;
        return -1;
    }

    AugmaPctlPlayUrlHdr ph;
    memcpy(&ph, payload, sizeof(ph));

    size_t expected = sizeof(ph) + ((size_t)ph.url_len + 1u) +
                      ((size_t)ph.mime_len + 1u) + (size_t)ph.headers_blob_len;
    if (expected != (size_t)size) {
        errno = EPROTO;
        return -1;
    }
    if (ph.n_headers == 0 && ph.headers_blob_len != 0) {
        errno = EPROTO;
        return -1;
    }

    const char *p = (const char *)payload + sizeof(ph);
    const char *url = p;
    if (url[ph.url_len] != '\0') {
        errno = EPROTO;
        return -1;
    }
    p += (size_t)ph.url_len + 1u;

    const char *mime = p;
    if (mime[ph.mime_len] != '\0') {
        errno = EPROTO;
        return -1;
    }
    p += (size_t)ph.mime_len + 1u;

    const char *hend = p + ph.headers_blob_len;
    for (uint16_t i = 0; i < ph.n_headers; i++) {
        if (p >= hend) {
            errno = EPROTO;
            return -1;
        }
        const char *nul = (const char *)memchr(p, '\0', (size_t)(hend - p));
        if (!nul) {
            errno = EPROTO;
            return -1;
        }
        if (headers_out && i < max_headers) {
            headers_out[i] = p;
        }
        p = nul + 1;
    }
    if (p != hend) {
        errno = EPROTO;
        return -1;
    }

    if (hdr_out)  *hdr_out  = ph;
    if (url_out)  *url_out  = url;
    if (mime_out) *mime_out = mime;
    return 0;
}

const char *augma_plugin_key_name(uint32_t key) {
    switch (key) {
    case AUGMA_PLUGIN_KEY_UP:      return "up";
    case AUGMA_PLUGIN_KEY_DOWN:    return "down";
    case AUGMA_PLUGIN_KEY_LEFT:    return "left";
    case AUGMA_PLUGIN_KEY_RIGHT:   return "right";
    case AUGMA_PLUGIN_KEY_ENTER:   return "enter";
    case AUGMA_PLUGIN_KEY_BACK:    return "back";
    case AUGMA_PLUGIN_KEY_DATA:    return "data";
    case AUGMA_PLUGIN_KEY_BLUE:    return "blue";
    case AUGMA_PLUGIN_KEY_RED:     return "red";
    case AUGMA_PLUGIN_KEY_GREEN:   return "green";
    case AUGMA_PLUGIN_KEY_YELLOW:  return "yellow";
    case AUGMA_PLUGIN_KEY_0:       return "0";
    case AUGMA_PLUGIN_KEY_1:       return "1";
    case AUGMA_PLUGIN_KEY_2:       return "2";
    case AUGMA_PLUGIN_KEY_3:       return "3";
    case AUGMA_PLUGIN_KEY_4:       return "4";
    case AUGMA_PLUGIN_KEY_5:       return "5";
    case AUGMA_PLUGIN_KEY_6:       return "6";
    case AUGMA_PLUGIN_KEY_7:       return "7";
    case AUGMA_PLUGIN_KEY_8:       return "8";
    case AUGMA_PLUGIN_KEY_9:       return "9";
    case AUGMA_PLUGIN_KEY_10:      return "10";
    case AUGMA_PLUGIN_KEY_11:      return "11";
    case AUGMA_PLUGIN_KEY_12:      return "12";
    default:                   return NULL;
    }
}
