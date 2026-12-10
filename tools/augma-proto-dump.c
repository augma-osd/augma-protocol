#include <augma/protocol/ctl.h>
#include <augma/protocol/plugin_ctl.h>
#include <augma/protocol/player_ctl.h>
#include <augma/protocol/sideband.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *ctl_type_name(uint16_t type) {
    switch (type) {
    case AUGMA_PCTL_PLAY:           return "PCTL_PLAY";
    case AUGMA_PCTL_PLAY_URL:       return "PCTL_PLAY_URL";
    case AUGMA_PCTL_STOP:           return "PCTL_STOP";
    case AUGMA_PCTL_AUDIO_NEXT:     return "PCTL_AUDIO_NEXT";
    case AUGMA_PCTL_VIDEO_RECT:     return "PCTL_VIDEO_RECT";
    case AUGMA_PCTL_VOLUME:         return "PCTL_VOLUME";
    case AUGMA_PCTL_FEED_ATTACH:    return "PCTL_FEED_ATTACH";
    case AUGMA_PCTL_FEED_DETACH:    return "PCTL_FEED_DETACH";
    case AUGMA_PCTL_HELLO:          return "PCTL_HELLO";
    case AUGMA_PCTL_READY:          return "PCTL_READY";
    case AUGMA_PCTL_FIRST_FRAME:    return "PCTL_FIRST_FRAME";
    case AUGMA_PCTL_VIDEO_STALLED:  return "PCTL_VIDEO_STALLED";
    case AUGMA_PCTL_VIDEO_RESUMED:  return "PCTL_VIDEO_RESUMED";
    case AUGMA_PCTL_CLOCK:          return "PCTL_CLOCK";
    case AUGMA_PCTL_BYTES:          return "PCTL_BYTES";
    case AUGMA_PCTL_AUDIO_STATUS:   return "PCTL_AUDIO_STATUS";
    case AUGMA_PCTL_AUDIO_MONO:     return "PCTL_AUDIO_MONO";
    case AUGMA_PCTL_STREAM_ERROR:   return "PCTL_STREAM_ERROR";
    case AUGMA_PCTL_SESSION_ERROR:  return "PCTL_SESSION_ERROR";
    case AUGMA_PCTL_DESKTOP_CLOSED: return "PCTL_DESKTOP_CLOSED";
    case AUGMA_PLUGIN_CTL_OPEN:          return "PLUGIN_OPEN";
    case AUGMA_PLUGIN_CTL_KEY:           return "PLUGIN_KEY";
    case AUGMA_PLUGIN_CTL_CLOSE:         return "PLUGIN_CLOSE";
    case AUGMA_PLUGIN_CTL_READY:         return "PLUGIN_READY";
    case AUGMA_PLUGIN_CTL_VIDEO_RECT:    return "PLUGIN_VIDEO_RECT";
    case AUGMA_PLUGIN_CTL_EXITED:        return "PLUGIN_EXITED";
    default:                        return "UNKNOWN";
    }
}

static const char *sb_type_name(uint32_t type) {
    switch (type) {
    case AUGMA_SB_CLOCK:        return "SB_CLOCK";
    case AUGMA_SB_TLV_TRACK:    return "SB_TLV_TRACK";
    case AUGMA_SB_TLV_REMOVED:  return "SB_TLV_REMOVED";
    case AUGMA_SB_TLV_AU:       return "SB_TLV_AU";
    case AUGMA_SB_TS:           return "SB_TS";
    case AUGMA_SB_B24:          return "SB_B24";
    case AUGMA_SB_RESET:        return "SB_RESET";
    case AUGMA_SB_FILE:         return "SB_FILE";
    case AUGMA_SB_FILE_REMOVED: return "SB_FILE_REMOVED";
    case AUGMA_SB_FILES_RESET:  return "SB_FILES_RESET";
    case AUGMA_SB_APP_ENTRY:    return "SB_APP_ENTRY";
    case AUGMA_SB_DIR_READY:    return "SB_DIR_READY";
    case AUGMA_SB_DIR_REMOVE:   return "SB_DIR_REMOVE";
    default:                    return "SB_UNKNOWN";
    }
}

static const char *vrect_mode_name(uint8_t mode) {
    switch (mode) {
    case AUGMA_VRECT_RESET:  return "RESET";
    case AUGMA_VRECT_SET:    return "SET";
    case AUGMA_VRECT_HIDDEN: return "HIDDEN";
    default:                 return "UNKNOWN";
    }
}

static void dump_ctl_frame(const AugmaCtlFrame *f) {
    printf("[ctl] type=0x%04x(%s) seq=%" PRIu32 " size=%" PRIu32 " n_fds=%u",
           f->hdr.type, ctl_type_name(f->hdr.type), f->hdr.seq, f->hdr.size, f->hdr.n_fds);

    switch (f->hdr.type) {
    case AUGMA_PCTL_HELLO:
        if (f->hdr.size == sizeof(AugmaPctlHello)) {
            AugmaPctlHello m;
            memcpy(&m, f->payload, sizeof(m));
            m.impl_name[sizeof(m.impl_name) - 1] = '\0';
            printf(" caps=0x%08" PRIx32 " impl=\"%s\"", m.caps, m.impl_name);
        }
        break;
    case AUGMA_PCTL_PLAY:
        if (f->hdr.size == sizeof(AugmaPctlPlay)) {
            AugmaPctlPlay m;
            memcpy(&m, f->payload, sizeof(m));
            printf(" fmt=%u sid=%u nid=%u", m.format, m.service_id, m.network_id);
        }
        break;
    case AUGMA_PCTL_PLAY_URL: {
        AugmaPctlPlayUrlHdr ph;
        const char *url = NULL, *mime = NULL;
        const char *hdrs[16];
        if (augma_pctl_parse_play_url(f->payload, f->hdr.size, &ph, &url, &mime, hdrs, 16) == 0) {
            printf(" fmt=%u sid=%u url=\"%s\" mime=\"%s\" n_headers=%u",
                   ph.format, ph.service_id, url, mime, ph.n_headers);
        } else {
            printf(" <malformed PLAY_URL>");
        }
        break;
    }
    case AUGMA_PCTL_VOLUME:
        if (f->hdr.size == sizeof(AugmaPctlVolume)) {
            AugmaPctlVolume m;
            memcpy(&m, f->payload, sizeof(m));
            printf(" volume=%u muted=%u gain_q15=%u", m.volume, m.muted, m.gain_q15);
        }
        break;
    case AUGMA_PCTL_VIDEO_RECT:
    case AUGMA_PLUGIN_CTL_VIDEO_RECT:
        if (f->hdr.size == sizeof(AugmaVideoRectMsg)) {
            AugmaVideoRectMsg m;
            memcpy(&m, f->payload, sizeof(m));
            printf(" mode=%s rect=%u,%u %ux%u canvas=%ux%u",
                   vrect_mode_name(m.mode), m.x, m.y, m.w, m.h, m.cw, m.ch);
        }
        break;
    case AUGMA_PCTL_CLOCK:
        if (f->hdr.size == sizeof(AugmaPctlClock)) {
            AugmaPctlClock m;
            memcpy(&m, f->payload, sizeof(m));
            printf(" pts_us=%" PRId64 " mono_us=%" PRId64 " using_audio=%u",
                   m.pts_us, m.mono_us, m.using_audio);
        }
        break;
    case AUGMA_PCTL_BYTES:
        if (f->hdr.size == sizeof(uint64_t)) {
            uint64_t bytes = 0;
            memcpy(&bytes, f->payload, sizeof(bytes));
            printf(" bytes_in=%" PRIu64, bytes);
        }
        break;
    case AUGMA_PCTL_AUDIO_STATUS:
        if (f->hdr.size == sizeof(AugmaPctlAudioStatus)) {
            AugmaPctlAudioStatus m;
            memcpy(&m, f->payload, sizeof(m));
            printf(" index=%u count=%u", m.index, m.count);
        }
        break;
    case AUGMA_PCTL_AUDIO_MONO:
        if (f->hdr.size == sizeof(uint32_t)) {
            uint32_t mode = 0;
            memcpy(&mode, f->payload, sizeof(mode));
            printf(" mode=%" PRIu32, mode);
        }
        break;
    case AUGMA_PCTL_STREAM_ERROR:
    case AUGMA_PCTL_SESSION_ERROR:
        if (f->hdr.size == sizeof(AugmaPctlError)) {
            AugmaPctlError m;
            memcpy(&m, f->payload, sizeof(m));
            m.code[sizeof(m.code) - 1]     = '\0';
            m.detail[sizeof(m.detail) - 1] = '\0';
            printf(" code=\"%s\" detail=\"%s\"", m.code, m.detail);
        }
        break;
    case AUGMA_PLUGIN_CTL_OPEN:
        if (f->hdr.size == sizeof(AugmaPluginSession)) {
            AugmaPluginSession m;
            memcpy(&m, f->payload, sizeof(m));
            m.title[sizeof(m.title) - 1] = '\0';
            printf(" mode=%u src=%u sid=%u nid=%u tsid=%" PRIu32 " title=\"%s\"",
                   m.stream_format, m.input_source, m.service_id, m.network_id,
                   m.transport_stream_id, m.title);
        }
        break;
    case AUGMA_PLUGIN_CTL_KEY:
        if (f->hdr.size == sizeof(uint32_t)) {
            uint32_t k = 0;
            memcpy(&k, f->payload, sizeof(k));
            const char *name = augma_plugin_key_name(k);
            printf(" key=%" PRIu32 "(%s)", k, name ? name : "invalid");
        }
        break;
    case AUGMA_PLUGIN_CTL_EXITED:
        if (f->hdr.size == sizeof(uint32_t)) {
            uint32_t reason = 0;
            memcpy(&reason, f->payload, sizeof(reason));
            printf(" reason=%" PRIu32, reason);
        }
        break;
    default:
        break;
    }
    putchar('\n');
    fflush(stdout);
}

static int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            return (got == 0) ? 0 : -1;
        }
        got += (size_t)n;
    }
    return 1;
}

static int run_sideband_dump(int fd) {
    for (;;) {
        AugmaSidebandHdr hdr;
        int rc = read_exact(fd, &hdr, sizeof(hdr));
        if (rc == 0) return 0;
        if (rc < 0) {
            fprintf(stderr, "augma-proto-dump: truncated sideband header\n");
            return 1;
        }
        uint8_t *payload = NULL;
        if (hdr.size > 0) {
            if (hdr.size > 64u * 1024u * 1024u) {
                fprintf(stderr, "augma-proto-dump: oversized sideband frame (%" PRIu32 " bytes)\n", hdr.size);
                return 1;
            }
            payload = (uint8_t *)malloc(hdr.size);
            if (!payload) return 1;
            if (read_exact(fd, payload, hdr.size) != 1) {
                free(payload);
                fprintf(stderr, "augma-proto-dump: truncated sideband payload\n");
                return 1;
            }
        }

        printf("[sb] type=%" PRIu32 "(%s) size=%" PRIu32,
               hdr.type, sb_type_name(hdr.type), hdr.size);
        if ((hdr.type == AUGMA_SB_FILE || hdr.type == AUGMA_SB_FILE_REMOVED ||
             hdr.type == AUGMA_SB_APP_ENTRY || hdr.type == AUGMA_SB_DIR_READY ||
             hdr.type == AUGMA_SB_DIR_REMOVE) &&
            hdr.size >= sizeof(AugmaSbFile)) {
            AugmaSbFile sf;
            memcpy(&sf, payload, sizeof(sf));
            if ((uint64_t)sizeof(sf) + sf.path_size + sf.mime_size + sf.data_size == hdr.size) {
                const char *p = (const char *)payload + sizeof(sf);
                printf(" ctx=%" PRIu32 " comp=%" PRIu32 " path=\"%.*s\" mime=\"%.*s\" data=%" PRIu32,
                       sf.context, sf.component,
                       (int)sf.path_size, p,
                       (int)sf.mime_size, p + sf.path_size,
                       sf.data_size);
            }
        } else if (hdr.type == AUGMA_SB_TS) {
            printf(" packets=%" PRIu32, hdr.size / 188u);
        }
        putchar('\n');
        fflush(stdout);
        free(payload);
    }
}

static int run_ctl_dump(int fd) {
    AugmaCtlReader reader;
    augma_ctl_reader_init(&reader);

    for (;;) {
        AugmaCtlFrame frame;
        int rc = augma_ctl_reader_step(&reader, fd, &frame);
        if (rc == 1) {
            dump_ctl_frame(&frame);
            augma_ctl_frame_close_fds(&frame);
            continue;
        }
        if (rc == 0) {
            struct pollfd pfd;
            pfd.fd      = fd;
            pfd.events  = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, -1) < 0 && errno != EINTR) {
                augma_ctl_reader_destroy(&reader);
                return 1;
            }
            continue;
        }
        int err = errno;
        augma_ctl_reader_destroy(&reader);
        if (err == 0) return 0;
        fprintf(stderr, "augma-proto-dump: ctl read error: %s\n", strerror(err));
        return 1;
    }
}

static void usage(void) {
    fprintf(stderr,
            "Usage: augma-proto-dump [--ctl | --sideband] [--file PATH | --connect UNIX_SOCK]\n");
}

int main(int argc, char **argv) {
    bool sideband = false;
    const char *file_path = NULL;
    const char *sock_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ctl") == 0) {
            sideband = false;
        } else if (strcmp(argv[i], "--sideband") == 0) {
            sideband = true;
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file_path = argv[++i];
        } else if (strcmp(argv[i], "--connect") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    int fd = STDIN_FILENO;
    bool close_fd = false;

    if (file_path && sock_path) {
        fprintf(stderr, "augma-proto-dump: cannot specify both --file and --connect\n");
        return 2;
    } else if (file_path) {
        fd = open(file_path, O_RDONLY);
        if (fd < 0) {
            perror("open");
            return 1;
        }
        close_fd = true;
    } else if (sock_path) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            perror("socket");
            return 1;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(sock_path) >= sizeof(addr.sun_path)) {
            fprintf(stderr, "augma-proto-dump: socket path too long\n");
            close(fd);
            return 2;
        }
        strcpy(addr.sun_path, sock_path);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("connect");
            close(fd);
            return 1;
        }
        close_fd = true;
    }

    int rc = sideband ? run_sideband_dump(fd) : run_ctl_dump(fd);
    if (close_fd) close(fd);
    return rc;
}
