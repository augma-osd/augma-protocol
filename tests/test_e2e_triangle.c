#include <augma/protocol/ctl.h>
#include <augma/protocol/plugin_ctl.h>
#include <augma/protocol/feed.h>
#include <augma/protocol/player_ctl.h>
#include <augma/protocol/sideband.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * Blocking-with-timeout helpers over real AF_UNIX SOCK_STREAM socketpairs
 * -------------------------------------------------------------------------- */

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    assert(fl >= 0);
    assert(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
}

static void set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    assert(fl >= 0);
    assert(fcntl(fd, F_SETFD, fl | FD_CLOEXEC) == 0);
}

static int recv_ctl_frame(AugmaCtlReader *r, int fd, AugmaCtlFrame *out, int timeout_ms) {
    for (;;) {
        int rc = augma_ctl_reader_step(r, fd, out);
        if (rc != 0) return rc;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
    }
}

static int send_ctl_retry(int fd, uint16_t type, uint32_t seq,
                          const void *payload, uint32_t size,
                          const int *fds, uint8_t n_fds) {
    for (int attempt = 0; attempt < 20; attempt++) {
        if (augma_ctl_send(fd, type, seq, payload, size, fds, n_fds) == 0) {
            return 0;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) return -1;
    }
    return -1;
}

typedef struct {
    uint32_t type;
    uint32_t size;
    uint8_t *payload;
} SbFrame;

static int recv_sb_frame(int fd, SbFrame *out, int timeout_ms) {
    uint8_t hbuf[sizeof(AugmaSidebandHdr)];
    size_t got = 0;
    while (got < sizeof(hbuf)) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) return 0;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = read(fd, hbuf + got, sizeof(hbuf) - got);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (n <= 0) return -1;
        got += (size_t)n;
    }

    AugmaSidebandHdr hdr;
    memcpy(&hdr, hbuf, sizeof(hdr));
    out->type = hdr.type;
    out->size = hdr.size;
    out->payload = NULL;

    if (hdr.size > 0) {
        out->payload = (uint8_t *)malloc(hdr.size);
        assert(out->payload != NULL);
        size_t pgot = 0;
        while (pgot < hdr.size) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, timeout_ms);
            assert(pr > 0);
            ssize_t n = read(fd, out->payload + pgot, hdr.size - pgot);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            assert(n > 0);
            pgot += (size_t)n;
        }
    }
    return 1;
}

/* --------------------------------------------------------------------------
 * Shared test fixtures for B60 zero-copy carousel replay
 * -------------------------------------------------------------------------- */

static const char TEST_DIR_PATH[]   = "/startup";
static const char TEST_HTML_PATH[]  = "/startup/index.html";
static const char TEST_HTML_MIME[]  = "text/html";
static const char TEST_HTML_BODY[]  = "<!doctype html><html><body>ARIB B60</body></html>";
static const char TEST_PNG_PATH[]   = "/startup/logo.png";
static const char TEST_PNG_MIME[]   = "image/png";
static const uint8_t TEST_PNG_BODY[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    0x00, 0x00, 0x00, 0x0D, 0xFF, 0xFE, 0x00, 0x42,
};
static const int64_t TEST_MEDIA_CLOCK_SEC = 1765000000LL;

static void assert_sb_file(const SbFrame *rf, uint32_t exp_type,
                           const char *exp_path, const char *exp_mime,
                           const void *exp_data, size_t exp_data_size) {
    assert(rf->type == exp_type);
    assert(rf->size >= sizeof(AugmaSbFile));
    AugmaSbFile sf;
    memcpy(&sf, rf->payload, sizeof(sf));
    size_t pl = exp_path ? strlen(exp_path) : 0;
    size_t ml = exp_mime ? strlen(exp_mime) : 0;
    assert(sf.path_size == pl);
    assert(sf.mime_size == ml);
    assert(sf.data_size == exp_data_size);
    assert(sizeof(sf) + pl + ml + exp_data_size == rf->size);

    const uint8_t *p = rf->payload + sizeof(sf);
    if (pl > 0) assert(memcmp(p, exp_path, pl) == 0);
    if (ml > 0) assert(memcmp(p + pl, exp_mime, ml) == 0);
    if (exp_data_size > 0) assert(memcmp(p + pl + ml, exp_data, exp_data_size) == 0);
}

/* --------------------------------------------------------------------------
 * Mock Resident Player thread (models xcode6-player / augma-player)
 * -------------------------------------------------------------------------- */

typedef struct {
    int ctl_fd;
    int attach_count;
    int detach_count;
    int rect_set_seen;
    int rect_hidden_seen;
    int rect_reset_seen;
    size_t cache_bytes_after_detach;
} PlayerArgs;

static void *player_thread(void *arg) {
    PlayerArgs *pa = (PlayerArgs *)arg;
    AugmaCtlReader r;
    augma_ctl_reader_init(&r);

    /* 1. Emit HELLO/CAPS on startup */
    AugmaPctlHello hello;
    memset(&hello, 0, sizeof(hello));
    hello.caps = AUGMA_CAP_RESIDENT | AUGMA_CAP_PLAYER_URL |
                 AUGMA_CAP_AUDIO_NEXT | AUGMA_CAP_VIDEO_RECT |
                 AUGMA_CAP_VOLUME | AUGMA_CAP_DBCAST_FEED;
    snprintf(hello.impl_name, sizeof(hello.impl_name), "e2e-mock-player");
    assert(send_ctl_retry(pa->ctl_fd, AUGMA_PCTL_HELLO, 0, &hello, sizeof(hello), NULL, 0) == 0);

    AugmaFeed *feed = NULL;
    int media_fd = -1;
    uint32_t active_seq = 0;
    bool got_volume = false;

    for (;;) {
        if (feed && augma_feed_is_attached(feed)) {
            (void)augma_feed_pump(feed);
        }

        AugmaCtlFrame f;
        int rc = augma_ctl_reader_step(&r, pa->ctl_fd, &f);
        if (rc == 0) {
            struct pollfd pfd = { .fd = pa->ctl_fd, .events = POLLIN };
            int pr = poll(&pfd, 1, 20);
            if (pr < 0 && errno != EINTR) assert(0 && "player poll failed");
            continue;
        }
        if (rc < 0) {
            /* Clean EOF expected after OSD closes control socket */
            assert(errno == 0);
            break;
        }

        switch (f.hdr.type) {
        case AUGMA_PCTL_VOLUME: {
            assert(f.hdr.seq == 0);
            assert(f.hdr.size == sizeof(AugmaPctlVolume));
            AugmaPctlVolume v;
            memcpy(&v, f.payload, sizeof(v));
            assert(v.volume == 65 && v.muted == 0 && v.gain_q15 == 11234);
            got_volume = true;
            break;
        }

        case AUGMA_PCTL_PLAY_URL: {
            assert(got_volume);
            assert(f.hdr.n_fds == 1 && f.fds[0] >= 0);
            AugmaPctlPlayUrlHdr ph;
            const char *url = NULL;
            const char *mime = NULL;
            const char *hdrs[4] = {0};
            assert(augma_pctl_parse_play_url(f.payload, f.hdr.size, &ph,
                                             &url, &mime, hdrs, 4) == 0);
            assert(ph.format == AUGMA_STREAM_FMT_TLV);
            assert(ph.service_id == 101);
            assert(strcmp(url, "http://127.0.0.1:40772/api/services/101/stream") == 0);
            assert(strcmp(mime, "video/mp2t") == 0);
            assert(ph.n_headers == 2);
            assert(strcmp(hdrs[0], "X-Mirakurun-Priority: 0") == 0);
            assert(strcmp(hdrs[1], "User-Agent: augma-osd/test") == 0);

            if (media_fd >= 0) close(media_fd);
            media_fd = f.fds[0];
            f.fds[0] = -1;
            active_seq = f.hdr.seq;

            if (feed) augma_feed_free(feed);
            feed = augma_feed_new(0);
            assert(feed != NULL);

            /* Emit READY -> FIRST_FRAME -> CLOCK */
            assert(send_ctl_retry(pa->ctl_fd, AUGMA_PCTL_READY, active_seq, NULL, 0, NULL, 0) == 0);
            assert(send_ctl_retry(pa->ctl_fd, AUGMA_PCTL_FIRST_FRAME, active_seq, NULL, 0, NULL, 0) == 0);

            AugmaPctlClock clk;
            memset(&clk, 0, sizeof(clk));
            clk.pts_us = 9000000LL;
            clk.mono_us = 1234567LL;
            clk.using_audio = 1;
            assert(send_ctl_retry(pa->ctl_fd, AUGMA_PCTL_CLOCK, active_seq, &clk, sizeof(clk), NULL, 0) == 0);

            /* Emit AUGMA_SB_CLOCK over SCM_RIGHTS media_fd */
            AugmaSidebandHdr sh = { AUGMA_SB_CLOCK, sizeof(int64_t) };
            assert(augma_sideband_write(media_fd, &sh, sizeof(sh)) == 0);
            assert(augma_sideband_write(media_fd, &TEST_MEDIA_CLOCK_SEC, sizeof(TEST_MEDIA_CLOCK_SEC)) == 0);

            /* Populate B60 carousel while detached in scrambled order;
             * AugmaFeed must replay deterministically: DIR_READY -> FILE -> APP_ENTRY */
            augma_feed_push_file(feed, AUGMA_SB_APP_ENTRY, 1, 1, TEST_HTML_PATH, NULL, NULL, 0);
            augma_feed_push_file(feed, AUGMA_SB_FILE, 1, 1, TEST_HTML_PATH, TEST_HTML_MIME,
                                 TEST_HTML_BODY, strlen(TEST_HTML_BODY));
            augma_feed_push_file(feed, AUGMA_SB_FILE, 1, 1, TEST_PNG_PATH, TEST_PNG_MIME,
                                 TEST_PNG_BODY, sizeof(TEST_PNG_BODY));
            augma_feed_push_file(feed, AUGMA_SB_DIR_READY, 1, 1, TEST_DIR_PATH, NULL, NULL, 0);
            break;
        }

        case AUGMA_PCTL_FEED_ATTACH: {
            assert(feed != NULL);
            assert(f.hdr.seq == active_seq);
            assert(f.hdr.n_fds == 1 && f.fds[0] >= 0);
            int ffd = f.fds[0];
            f.fds[0] = -1;
            assert(augma_feed_attach(feed, ffd) == 0);
            pa->attach_count++;
            /* Pump replay immediately */
            (void)augma_feed_pump(feed);
            break;
        }

        case AUGMA_PCTL_FEED_DETACH: {
            assert(feed != NULL);
            assert(f.hdr.seq == active_seq);
            augma_feed_detach(feed);
            assert(!augma_feed_is_attached(feed));
            /* B60 cache MUST be retained across detach! */
            size_t cached = augma_feed_cache_bytes(feed);
            assert(cached > 0);
            pa->cache_bytes_after_detach = cached;
            pa->detach_count++;
            break;
        }

        case AUGMA_PCTL_VIDEO_RECT: {
            assert(f.hdr.seq == active_seq);
            assert(f.hdr.size == sizeof(AugmaVideoRectMsg));
            AugmaVideoRectMsg vr;
            memcpy(&vr, f.payload, sizeof(vr));
            if (vr.mode == AUGMA_VRECT_SET) {
                assert(vr.x == 120 && vr.y == 60 && vr.w == 960 && vr.h == 540 &&
                       vr.cw == 1920 && vr.ch == 1080);
                pa->rect_set_seen++;
            } else if (vr.mode == AUGMA_VRECT_HIDDEN) {
                pa->rect_hidden_seen++;
            } else if (vr.mode == AUGMA_VRECT_RESET) {
                pa->rect_reset_seen++;
            } else {
                assert(0 && "unexpected video rect mode");
            }
            break;
        }

        case AUGMA_PCTL_STOP: {
            if (feed) {
                augma_feed_free(feed);
                feed = NULL;
            }
            if (media_fd >= 0) {
                close(media_fd);
                media_fd = -1;
            }
            active_seq = 0;
            assert(send_ctl_retry(pa->ctl_fd, AUGMA_PCTL_READY, f.hdr.seq, NULL, 0, NULL, 0) == 0);
            break;
        }

        default:
            assert(0 && "unexpected player control frame");
        }

        augma_ctl_frame_close_fds(&f);
    }

    if (feed) augma_feed_free(feed);
    if (media_fd >= 0) close(media_fd);
    augma_ctl_reader_destroy(&r);
    close(pa->ctl_fd);
    return NULL;
}

/* --------------------------------------------------------------------------
 * Mock interactive plugin thread
 * -------------------------------------------------------------------------- */

typedef struct {
    int ctl_fd;
    uint32_t expected_seq;
    bool exercise_keys_and_rects; /* true for session #1, false for session #2 (instant replay + CLOSE) */
    int replayed_frames;
    int keys_received;
    bool got_close;
} DbHostArgs;

static void verify_b60_replay(int feed_fd, uint32_t seq, int *out_count) {
    SbFrame rf;
    int rc = recv_sb_frame(feed_fd, &rf, 2000);
    if (rc != 1) {
        fprintf(stderr, "verify_b60_replay seq=%u frame0 rc=%d errno=%d (%s)\n",
                seq, rc, errno, strerror(errno));
    }
    assert(rc == 1);
    assert_sb_file(&rf, AUGMA_SB_DIR_READY, TEST_DIR_PATH, NULL, NULL, 0);
    free(rf.payload);

    assert(recv_sb_frame(feed_fd, &rf, 2000) == 1);
    assert_sb_file(&rf, AUGMA_SB_FILE, TEST_HTML_PATH, TEST_HTML_MIME,
                   TEST_HTML_BODY, strlen(TEST_HTML_BODY));
    free(rf.payload);

    assert(recv_sb_frame(feed_fd, &rf, 2000) == 1);
    assert_sb_file(&rf, AUGMA_SB_FILE, TEST_PNG_PATH, TEST_PNG_MIME,
                   TEST_PNG_BODY, sizeof(TEST_PNG_BODY));
    free(rf.payload);

    assert(recv_sb_frame(feed_fd, &rf, 2000) == 1);
    assert_sb_file(&rf, AUGMA_SB_APP_ENTRY, TEST_HTML_PATH, NULL, NULL, 0);
    free(rf.payload);

    *out_count = 4;
}

static void *dbcast_thread(void *arg) {
    DbHostArgs *da = (DbHostArgs *)arg;
    AugmaCtlReader r;
    augma_ctl_reader_init(&r);

    /* 1. Receive AUGMA_PLUGIN_CTL_OPEN (+ SCM_RIGHTS feed_fd) */
    AugmaCtlFrame open_f;
    assert(recv_ctl_frame(&r, da->ctl_fd, &open_f, 2000) == 1);
    assert(open_f.hdr.type == AUGMA_PLUGIN_CTL_OPEN);
    assert(open_f.hdr.seq == da->expected_seq);
    assert(open_f.hdr.size == sizeof(AugmaPluginSession));
    assert(open_f.hdr.n_fds == 1 && open_f.fds[0] >= 0);

    AugmaPluginSession open_msg;
    memcpy(&open_msg, open_f.payload, sizeof(open_msg));
    assert(open_msg.stream_format == AUGMA_PLUGIN_STREAM_TLV);
    assert(open_msg.input_source == AUGMA_PLUGIN_SOURCE_ONAIR);
    assert(open_msg.service_id == 101);
    assert(open_msg.network_id == 4);
    assert(open_msg.has_tsid == 1 && open_msg.transport_stream_id == 0x4010u);
    assert(open_msg.has_program == 1 && open_msg.event_id == 4242);
    assert(strcmp(open_msg.title, "News 4K") == 0);
    assert(strcmp(open_msg.synopsis, "Evening news broadcast") == 0);

    int feed_fd = open_f.fds[0];
    open_f.fds[0] = -1;
    augma_ctl_frame_close_fds(&open_f);
    set_nonblock(feed_fd);

    /* 2. Receive zero-copy B60 replay directly from Player over brokered feed_fd */
    verify_b60_replay(feed_fd, da->expected_seq, &da->replayed_frames);

    /* 3. Emit AUGMA_PLUGIN_CTL_READY */
    assert(send_ctl_retry(da->ctl_fd, AUGMA_PLUGIN_CTL_READY, da->expected_seq, NULL, 0, NULL, 0) == 0);

    if (da->exercise_keys_and_rects) {
        /* 4. Receive 12-key sequence: KEY_11 -> KEY_12 -> KEY_DATA */
        const uint32_t expected_keys[3] = {
            AUGMA_PLUGIN_KEY_11,
            AUGMA_PLUGIN_KEY_12,
            AUGMA_PLUGIN_KEY_DATA,
        };
        const char *expected_names[3] = { "11", "12", "data" };

        for (int i = 0; i < 3; i++) {
            AugmaCtlFrame kf;
            assert(recv_ctl_frame(&r, da->ctl_fd, &kf, 2000) == 1);
            assert(kf.hdr.type == AUGMA_PLUGIN_CTL_KEY);
            assert(kf.hdr.seq == da->expected_seq);
            assert(kf.hdr.size == sizeof(uint32_t));
            uint32_t key = 0;
            memcpy(&key, kf.payload, sizeof(key));
            assert(key == expected_keys[i]);
            const char *kname = augma_plugin_key_name(key);
            assert(kname != NULL && strcmp(kname, expected_names[i]) == 0);
            augma_ctl_frame_close_fds(&kf);
            da->keys_received++;
        }

        /* 5. Emit VIDEO_RECT: SET -> HIDDEN -> RESET */
        AugmaVideoRectMsg v_set = {
            .mode = AUGMA_VRECT_SET,
            .x = 120, .y = 60, .w = 960, .h = 540, .cw = 1920, .ch = 1080,
        };
        AugmaVideoRectMsg v_hidden = { .mode = AUGMA_VRECT_HIDDEN };
        AugmaVideoRectMsg v_reset  = { .mode = AUGMA_VRECT_RESET };

        assert(send_ctl_retry(da->ctl_fd, AUGMA_PLUGIN_CTL_VIDEO_RECT, da->expected_seq,
                              &v_set, sizeof(v_set), NULL, 0) == 0);
        assert(send_ctl_retry(da->ctl_fd, AUGMA_PLUGIN_CTL_VIDEO_RECT, da->expected_seq,
                              &v_hidden, sizeof(v_hidden), NULL, 0) == 0);
        assert(send_ctl_retry(da->ctl_fd, AUGMA_PLUGIN_CTL_VIDEO_RECT, da->expected_seq,
                              &v_reset, sizeof(v_reset), NULL, 0) == 0);

        /* 6. Emit EXITED(APP) to trigger OSD detach while retaining B60 cache */
        uint32_t reason = AUGMA_PLUGIN_EXIT_APP;
        assert(send_ctl_retry(da->ctl_fd, AUGMA_PLUGIN_CTL_EXITED, da->expected_seq,
                              &reason, sizeof(reason), NULL, 0) == 0);
    } else {
        /* Session #2: wait for OSD AUGMA_PLUGIN_CTL_CLOSE */
        AugmaCtlFrame cf;
        assert(recv_ctl_frame(&r, da->ctl_fd, &cf, 2000) == 1);
        assert(cf.hdr.type == AUGMA_PLUGIN_CTL_CLOSE);
        assert(cf.hdr.seq == da->expected_seq);
        assert(cf.hdr.size == 0);
        augma_ctl_frame_close_fds(&cf);
        da->got_close = true;
    }

    close(feed_fd);
    augma_ctl_reader_destroy(&r);
    close(da->ctl_fd);
    return NULL;
}

/* --------------------------------------------------------------------------
 * OSD Coordinator (main thread) driving the full triangle
 * -------------------------------------------------------------------------- */

static AugmaPluginSession make_open_msg(void) {
    AugmaPluginSession m;
    memset(&m, 0, sizeof(m));
    m.stream_format = AUGMA_PLUGIN_STREAM_TLV;
    m.input_source = AUGMA_PLUGIN_SOURCE_ONAIR;
    m.has_program = 1;
    m.has_tsid = 1;
    m.service_id = 101;
    m.network_id = 4;
    m.transport_stream_id = 0x4010u;
    m.event_id = 4242;
    m.start_time_ms = 1765000000000LL;
    m.duration_ms = 1800000LL;
    snprintf(m.title, sizeof(m.title), "News 4K");
    snprintf(m.synopsis, sizeof(m.synopsis), "Evening news broadcast");
    return m;
}

static void open_db_session(int player_ctl_fd, uint32_t player_seq,
                            int db_ctl_fd, uint32_t db_seq) {
    /* OSD-brokered unidirectional pipe: sv[0] (read) -> DB host, sv[1] (write) -> Player;
     * close BOTH in OSD immediately for zero OSD data copy (avoids Darwin XNU unp_gc
     * socketpair teardown when both AF_UNIX ends are simultaneously in-flight in SCM_RIGHTS). */
    int feed_sv[2];
    assert(pipe(feed_sv) == 0);
    set_cloexec(feed_sv[0]);
    set_cloexec(feed_sv[1]);

    AugmaPluginSession open_msg = make_open_msg();
    int db_fds[1] = { feed_sv[0] };
    assert(send_ctl_retry(db_ctl_fd, AUGMA_PLUGIN_CTL_OPEN, db_seq,
                          &open_msg, sizeof(open_msg), db_fds, 1) == 0);
    close(feed_sv[0]);

    int player_fds[1] = { feed_sv[1] };
    assert(send_ctl_retry(player_ctl_fd, AUGMA_PCTL_FEED_ATTACH, player_seq,
                          NULL, 0, player_fds, 1) == 0);
    close(feed_sv[1]);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int p_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, p_sv) == 0);
    set_nonblock(p_sv[0]);
    set_cloexec(p_sv[0]);

    PlayerArgs pa;
    memset(&pa, 0, sizeof(pa));
    pa.ctl_fd = p_sv[1];

    pthread_t p_th;
    assert(pthread_create(&p_th, NULL, player_thread, &pa) == 0);

    AugmaCtlReader p_reader;
    augma_ctl_reader_init(&p_reader);
    AugmaCtlFrame pf;

    /* 1. Receive HELLO/CAPS from Player */
    assert(recv_ctl_frame(&p_reader, p_sv[0], &pf, 2000) == 1);
    assert(pf.hdr.type == AUGMA_PCTL_HELLO && pf.hdr.seq == 0 && pf.hdr.size == sizeof(AugmaPctlHello));
    AugmaPctlHello hello;
    memcpy(&hello, pf.payload, sizeof(hello));
    assert((hello.caps & (AUGMA_CAP_RESIDENT | AUGMA_CAP_PLAYER_URL | AUGMA_CAP_AUDIO_NEXT |
                          AUGMA_CAP_VIDEO_RECT | AUGMA_CAP_VOLUME | AUGMA_CAP_DBCAST_FEED)) == 0x3fu);
    assert(strcmp(hello.impl_name, "e2e-mock-player") == 0);
    augma_ctl_frame_close_fds(&pf);

    /* 2. Send VOLUME */
    AugmaPctlVolume vol = { .volume = 65, .muted = 0, .gain_q15 = 11234 };
    assert(send_ctl_retry(p_sv[0], AUGMA_PCTL_VOLUME, 0, &vol, sizeof(vol), NULL, 0) == 0);

    /* 3. Send PLAY_URL (+ SCM_RIGHTS media_fd) */
    int media_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, media_sv) == 0);
    set_cloexec(media_sv[0]);
    set_cloexec(media_sv[1]);
    set_nonblock(media_sv[1]);

    const char *hdrs[2] = {
        "X-Mirakurun-Priority: 0",
        "User-Agent: augma-osd/test",
    };
    const uint32_t play_seq = 1;
    assert(augma_pctl_send_play_url(p_sv[0], play_seq, media_sv[0],
                                    AUGMA_STREAM_FMT_TLV, 101,
                                    "http://127.0.0.1:40772/api/services/101/stream",
                                    "video/mp2t", hdrs, 2) == 0);
    close(media_sv[0]);

    /* 4. Receive READY -> FIRST_FRAME -> CLOCK + media_fd AUGMA_SB_CLOCK */
    assert(recv_ctl_frame(&p_reader, p_sv[0], &pf, 2000) == 1);
    assert(pf.hdr.type == AUGMA_PCTL_READY && pf.hdr.seq == play_seq && pf.hdr.size == 0);
    augma_ctl_frame_close_fds(&pf);

    assert(recv_ctl_frame(&p_reader, p_sv[0], &pf, 2000) == 1);
    assert(pf.hdr.type == AUGMA_PCTL_FIRST_FRAME && pf.hdr.seq == play_seq && pf.hdr.size == 0);
    augma_ctl_frame_close_fds(&pf);

    assert(recv_ctl_frame(&p_reader, p_sv[0], &pf, 2000) == 1);
    assert(pf.hdr.type == AUGMA_PCTL_CLOCK && pf.hdr.seq == play_seq && pf.hdr.size == sizeof(AugmaPctlClock));
    AugmaPctlClock clk;
    memcpy(&clk, pf.payload, sizeof(clk));
    assert(clk.pts_us == 9000000LL && clk.mono_us == 1234567LL && clk.using_audio == 1);
    augma_ctl_frame_close_fds(&pf);

    SbFrame mf;
    assert(recv_sb_frame(media_sv[1], &mf, 2000) == 1);
    assert(mf.type == AUGMA_SB_CLOCK && mf.size == sizeof(int64_t));
    int64_t got_sec = 0;
    memcpy(&got_sec, mf.payload, sizeof(got_sec));
    assert(got_sec == TEST_MEDIA_CLOCK_SEC);
    free(mf.payload);

    /* 5. Session #1: DBCTL_OPEN + PCTL_FEED_ATTACH (OSD-brokered, zero OSD copy) */
    int db1_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, db1_sv) == 0);
    set_nonblock(db1_sv[0]);
    set_cloexec(db1_sv[0]);

    DbHostArgs da1;
    memset(&da1, 0, sizeof(da1));
    da1.ctl_fd = db1_sv[1];
    da1.expected_seq = 1;
    da1.exercise_keys_and_rects = true;

    pthread_t db1_th;
    assert(pthread_create(&db1_th, NULL, dbcast_thread, &da1) == 0);

    open_db_session(p_sv[0], play_seq, db1_sv[0], 1);

    AugmaCtlReader db1_reader;
    augma_ctl_reader_init(&db1_reader);
    AugmaCtlFrame dbf;

    /* 6. Receive DBCTL_READY after DB host completes zero-copy B60 replay */
    assert(recv_ctl_frame(&db1_reader, db1_sv[0], &dbf, 2000) == 1);
    assert(dbf.hdr.type == AUGMA_PLUGIN_CTL_READY && dbf.hdr.seq == 1 && dbf.hdr.size == 0);
    augma_ctl_frame_close_fds(&dbf);

    /* 7. Send 12-key sequence: KEY_11 -> KEY_12 -> KEY_DATA */
    const uint32_t keys[3] = { AUGMA_PLUGIN_KEY_11, AUGMA_PLUGIN_KEY_12, AUGMA_PLUGIN_KEY_DATA };
    for (int i = 0; i < 3; i++) {
        assert(send_ctl_retry(db1_sv[0], AUGMA_PLUGIN_CTL_KEY, 1, &keys[i], sizeof(keys[i]), NULL, 0) == 0);
    }

    /* 8. Receive DBCTL_VIDEO_RECT(SET -> HIDDEN -> RESET) and forward to Player as PCTL_VIDEO_RECT */
    const uint8_t expected_modes[3] = {
        AUGMA_VRECT_SET,
        AUGMA_VRECT_HIDDEN,
        AUGMA_VRECT_RESET,
    };
    for (int i = 0; i < 3; i++) {
        assert(recv_ctl_frame(&db1_reader, db1_sv[0], &dbf, 2000) == 1);
        assert(dbf.hdr.type == AUGMA_PLUGIN_CTL_VIDEO_RECT && dbf.hdr.seq == 1 &&
               dbf.hdr.size == sizeof(AugmaVideoRectMsg));
        AugmaVideoRectMsg vr;
        memcpy(&vr, dbf.payload, sizeof(vr));
        assert(vr.mode == expected_modes[i]);
        if (vr.mode == AUGMA_VRECT_SET) {
            assert(vr.x == 120 && vr.y == 60 && vr.w == 960 && vr.h == 540 &&
                   vr.cw == 1920 && vr.ch == 1080);
        }
        augma_ctl_frame_close_fds(&dbf);

        assert(send_ctl_retry(p_sv[0], AUGMA_PCTL_VIDEO_RECT, play_seq,
                              &vr, sizeof(vr), NULL, 0) == 0);
    }

    /* 9. Receive DBCTL_EXITED(APP) -> send PCTL_FEED_DETACH (B60 cache retained!) */
    assert(recv_ctl_frame(&db1_reader, db1_sv[0], &dbf, 2000) == 1);
    assert(dbf.hdr.type == AUGMA_PLUGIN_CTL_EXITED && dbf.hdr.seq == 1 && dbf.hdr.size == sizeof(uint32_t));
    uint32_t exit_reason = 0;
    memcpy(&exit_reason, dbf.payload, sizeof(exit_reason));
    assert(exit_reason == AUGMA_PLUGIN_EXIT_APP);
    augma_ctl_frame_close_fds(&dbf);

    assert(send_ctl_retry(p_sv[0], AUGMA_PCTL_FEED_DETACH, play_seq, NULL, 0, NULL, 0) == 0);
    augma_ctl_reader_destroy(&db1_reader);
    close(db1_sv[0]);
    assert(pthread_join(db1_th, NULL) == 0);
    assert(da1.replayed_frames == 4);
    assert(da1.keys_received == 3);

    /* 10. Session #2: 2nd DBCTL_OPEN + PCTL_FEED_ATTACH -> instant B60 cache replay! */
    int db2_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, db2_sv) == 0);
    set_nonblock(db2_sv[0]);
    set_cloexec(db2_sv[0]);

    DbHostArgs da2;
    memset(&da2, 0, sizeof(da2));
    da2.ctl_fd = db2_sv[1];
    da2.expected_seq = 2;
    da2.exercise_keys_and_rects = false;

    pthread_t db2_th;
    assert(pthread_create(&db2_th, NULL, dbcast_thread, &da2) == 0);

    open_db_session(p_sv[0], play_seq, db2_sv[0], 2);

    AugmaCtlReader db2_reader;
    augma_ctl_reader_init(&db2_reader);

    assert(recv_ctl_frame(&db2_reader, db2_sv[0], &dbf, 2000) == 1);
    assert(dbf.hdr.type == AUGMA_PLUGIN_CTL_READY && dbf.hdr.seq == 2 && dbf.hdr.size == 0);
    augma_ctl_frame_close_fds(&dbf);

    /* 11. DBCTL_CLOSE -> PCTL_FEED_DETACH -> STOP -> clean EOF */
    assert(send_ctl_retry(db2_sv[0], AUGMA_PLUGIN_CTL_CLOSE, 2, NULL, 0, NULL, 0) == 0);
    assert(send_ctl_retry(p_sv[0], AUGMA_PCTL_FEED_DETACH, play_seq, NULL, 0, NULL, 0) == 0);

    augma_ctl_reader_destroy(&db2_reader);
    close(db2_sv[0]);
    assert(pthread_join(db2_th, NULL) == 0);
    assert(da2.replayed_frames == 4);
    assert(da2.got_close);

    const uint32_t stop_seq = 2;
    assert(send_ctl_retry(p_sv[0], AUGMA_PCTL_STOP, stop_seq, NULL, 0, NULL, 0) == 0);
    assert(recv_ctl_frame(&p_reader, p_sv[0], &pf, 2000) == 1);
    assert(pf.hdr.type == AUGMA_PCTL_READY && pf.hdr.seq == stop_seq && pf.hdr.size == 0);
    augma_ctl_frame_close_fds(&pf);

    /* Close OSD side of player control socket -> Player observes clean EOF and exits */
    close(media_sv[1]);
    augma_ctl_reader_destroy(&p_reader);
    close(p_sv[0]);
    assert(pthread_join(p_th, NULL) == 0);

    assert(pa.attach_count == 2);
    assert(pa.detach_count == 2);
    assert(pa.rect_set_seen == 1);
    assert(pa.rect_hidden_seen == 1);
    assert(pa.rect_reset_seen == 1);
    assert(pa.cache_bytes_after_detach > 0);

    puts("test_e2e_triangle: all tests passed");
    return 0;
}
