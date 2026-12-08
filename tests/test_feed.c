#include <augma/protocol/feed.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    uint32_t type;
    uint32_t size;
    uint8_t *payload;
} RecvFrame;

static int read_sb_frame(int fd, AugmaFeed *pump_feed, RecvFrame *out, int timeout_ms) {
    uint8_t hdr_buf[sizeof(AugmaSidebandHdr)];
    size_t got = 0;

    while (got < sizeof(hdr_buf)) {
        if (pump_feed) augma_feed_pump(pump_feed);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) return 0; /* timeout / no data */
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = recv(fd, hdr_buf + got, sizeof(hdr_buf) - got, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (n <= 0) return -1;
        got += (size_t)n;
    }

    AugmaSidebandHdr hdr;
    memcpy(&hdr, hdr_buf, sizeof(hdr));
    out->type = hdr.type;
    out->size = hdr.size;
    out->payload = NULL;

    if (hdr.size > 0) {
        out->payload = (uint8_t *)malloc(hdr.size);
        assert(out->payload != NULL);
        size_t pgot = 0;
        while (pgot < hdr.size) {
            if (pump_feed) augma_feed_pump(pump_feed);
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, timeout_ms);
            assert(pr > 0);
            ssize_t n = recv(fd, out->payload + pgot, hdr.size - pgot, MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            assert(n > 0);
            pgot += (size_t)n;
        }
    }
    return 1;
}

static void assert_sb_file_frame(const RecvFrame *rf, uint32_t exp_type,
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

static void test_replay_order_and_detach_retention(void) {
    AugmaFeed *f = augma_feed_new(0); /* defaults to 24 MiB */
    assert(f != NULL);
    assert(!augma_feed_is_attached(f));

    /* Push in deliberately scrambled order while detached: APP_ENTRY -> FILE -> DIR_READY -> FILE -> DIR_READY */
    augma_feed_push_file(f, AUGMA_SB_APP_ENTRY, 1, 2, "/app/startup.html", NULL, NULL, 0);
    const char *html = "<html><body>B60</body></html>";
    const uint8_t png[] = { 0x89, 0x50, 0x4E, 0x47, 0x00, 0xFF, 0x01 };
    augma_feed_push_file(f, AUGMA_SB_FILE, 1, 2, "/app/startup.html", "text/html", html, strlen(html));
    augma_feed_push_file(f, AUGMA_SB_DIR_READY, 1, 2, "/app", NULL, NULL, 0);
    augma_feed_push_file(f, AUGMA_SB_FILE, 1, 2, "/app/img/logo.png", "image/png", png, sizeof(png));
    augma_feed_push_file(f, AUGMA_SB_DIR_READY, 1, 2, "/app/img", NULL, NULL, 0);

    size_t expected_cache = strlen("/app/startup.html") + strlen("text/html") + strlen(html) +
                            strlen("/app/img/logo.png") + strlen("image/png") + sizeof(png);
    assert(augma_feed_cache_bytes(f) == expected_cache);

    /* Attach #1: verify deterministic DIR_READY -> FILE -> APP_ENTRY replay order */
    for (int round = 0; round < 2; round++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        assert(augma_feed_attach(f, sv[0]) == 0);
        assert(augma_feed_is_attached(f));

        RecvFrame rf;
        assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
        assert_sb_file_frame(&rf, AUGMA_SB_DIR_READY, "/app", NULL, NULL, 0);
        free(rf.payload);

        assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
        assert_sb_file_frame(&rf, AUGMA_SB_DIR_READY, "/app/img", NULL, NULL, 0);
        free(rf.payload);

        assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
        assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/app/startup.html", "text/html", html, strlen(html));
        free(rf.payload);

        assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
        assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/app/img/logo.png", "image/png", png, sizeof(png));
        free(rf.payload);

        assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
        assert_sb_file_frame(&rf, AUGMA_SB_APP_ENTRY, "/app/startup.html", NULL, NULL, 0);
        free(rf.payload);

        assert(read_sb_frame(sv[1], f, &rf, 20) == 0);

        if (round == 0) {
            /* Explicit FEED_DETACH must preserve cache */
            augma_feed_detach(f);
            assert(!augma_feed_is_attached(f));
            assert(augma_feed_cache_bytes(f) == expected_cache);
            close(sv[1]);
        } else {
            /* Peer close must auto-detach on pump while preserving cache */
            close(sv[1]);
            assert(augma_feed_pump(f) == 0);
            assert(!augma_feed_is_attached(f));
            assert(augma_feed_cache_bytes(f) == expected_cache);
        }
    }

    augma_feed_free(f);
}

static void test_cap_skipping_and_entry_protection(void) {
    /* Use a small 256-byte cap to exercise cap enforcement cleanly */
    AugmaFeed *f = augma_feed_new(256);
    assert(f != NULL);

    uint8_t blob120[120];
    memset(blob120, 0xAB, sizeof(blob120));
    uint8_t blob180[180];
    memset(blob180, 0xCD, sizeof(blob180));

    /* Fits: 4 + 4 + 120 = 128 bytes <= 256 */
    augma_feed_push_file(f, AUGMA_SB_FILE, 0, 0, "/f1", "bin", blob120, sizeof(blob120));
    assert(augma_feed_cache_bytes(f) == 126);

    /* Attach so we can confirm over-cap non-entry file is STILL streamed live */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);

    RecvFrame rf;
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/f1", "bin", blob120, sizeof(blob120));
    free(rf.payload);

    /* Over-cap non-entry file: 126 + (3 + 3 + 180) = 312 > 256 -> skip cache, stream live! */
    augma_feed_push_file(f, AUGMA_SB_FILE, 0, 0, "/f2", "bin", blob180, sizeof(blob180));
    assert(augma_feed_cache_bytes(f) == 126);

    /* Must still arrive live on attached socket */
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/f2", "bin", blob180, sizeof(blob180));
    free(rf.payload);

    augma_feed_detach(f);
    close(sv[1]);

    /* Re-attach: /f2 must NOT be replayed since it was skipped from cache */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/f1", "bin", blob120, sizeof(blob120));
    free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 20) == 0);
    augma_feed_detach(f);
    close(sv[1]);

    /* Now declare /entry as APP_ENTRY and push /entry (180 bytes): evicts /f1 so /entry fits! */
    augma_feed_push_file(f, AUGMA_SB_APP_ENTRY, 0, 0, "/entry", NULL, NULL, 0);
    augma_feed_push_file(f, AUGMA_SB_FILE, 0, 0, "/entry", "html", blob180, sizeof(blob180));
    assert(augma_feed_cache_bytes(f) == strlen("/entry") + strlen("html") + sizeof(blob180));
    assert(augma_feed_cache_bytes(f) <= 256);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert_sb_file_frame(&rf, AUGMA_SB_FILE, "/entry", "html", blob180, sizeof(blob180));
    free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert_sb_file_frame(&rf, AUGMA_SB_APP_ENTRY, "/entry", NULL, NULL, 0);
    free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 20) == 0);

    augma_feed_detach(f);
    close(sv[1]);
    augma_feed_free(f);
}

static void test_ts_not_buffered_when_detached(void) {
    AugmaFeed *f = augma_feed_new(0);
    uint8_t pkt[188];
    memset(pkt, 0x47, sizeof(pkt));

    /* Push 500 TS packets while detached -> must NOT be buffered */
    for (int i = 0; i < 500; i++) {
        pkt[1] = (uint8_t)(i & 0xFF);
        augma_feed_push_ts(f, pkt);
    }
    assert(augma_feed_cache_bytes(f) == 0);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);
    assert(augma_feed_pump(f) == 1);

    /* Zero stale TS frames should arrive on attach */
    RecvFrame rf;
    assert(read_sb_frame(sv[1], f, &rf, 30) == 0);

    /* Push 10 TS packets while attached -> coalesced and flushed by pump */
    for (int i = 0; i < 10; i++) {
        pkt[1] = (uint8_t)i;
        augma_feed_push_ts(f, pkt);
    }
    assert(augma_feed_pump(f) == 1);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert(rf.type == AUGMA_SB_TS && rf.size == 10u * 188u);
    for (int i = 0; i < 10; i++) {
        assert(rf.payload[i * 188u] == 0x47);
        assert(rf.payload[i * 188u + 1u] == (uint8_t)i);
    }
    free(rf.payload);

    /* Push 70 TS packets (> 64 threshold) -> auto-flushes without waiting for pump */
    for (int i = 0; i < 70; i++) {
        pkt[1] = (uint8_t)(i + 100);
        augma_feed_push_ts(f, pkt);
    }
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert(rf.type == AUGMA_SB_TS && rf.size == 64u * 188u);
    free(rf.payload);
    /* Remaining 6 flushed on pump */
    assert(augma_feed_pump(f) == 1);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1);
    assert(rf.type == AUGMA_SB_TS && rf.size == 6u * 188u);
    free(rf.payload);

    augma_feed_detach(f);
    close(sv[1]);
    augma_feed_free(f);
}

static void test_resets_and_removals(void) {
    AugmaFeed *f = augma_feed_new(0);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);

    augma_feed_push_file(f, AUGMA_SB_DIR_READY, 1, 1, "/d", NULL, NULL, 0);
    augma_feed_push_file(f, AUGMA_SB_FILE, 1, 1, "/d/a", "text/plain", "hi", 2);
    augma_feed_push_file(f, AUGMA_SB_FILE_REMOVED, 1, 1, "/d/a", NULL, NULL, 0);
    augma_feed_push_file(f, AUGMA_SB_DIR_REMOVE, 1, 1, "/d", NULL, NULL, 0);
    assert(augma_feed_cache_bytes(f) == 0);

    RecvFrame rf;
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_DIR_READY); free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_FILE); free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_FILE_REMOVED); free(rf.payload);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_DIR_REMOVE); free(rf.payload);

    /* Test push_event + FILES_RESET + RESET */
    augma_feed_push_file(f, AUGMA_SB_FILE, 1, 1, "/x", "text/plain", "1234", 4);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_FILE); free(rf.payload);
    assert(augma_feed_cache_bytes(f) > 0);

    augma_feed_push_event(f, AUGMA_SB_FILES_RESET, NULL, 0);
    assert(augma_feed_cache_bytes(f) == 0);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_FILES_RESET && rf.size == 0);

    augma_feed_push_file(f, AUGMA_SB_FILE, 1, 1, "/y", "text/plain", "5678", 4);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_FILE); free(rf.payload);

    augma_feed_reset(f, false);
    assert(augma_feed_cache_bytes(f) == 0);
    assert(read_sb_frame(sv[1], f, &rf, 200) == 1 && rf.type == AUGMA_SB_RESET && rf.size == 0);

    augma_feed_detach(f);
    close(sv[1]);

    /* Re-attach after reset -> nothing replayed */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(augma_feed_attach(f, sv[0]) == 0);
    assert(read_sb_frame(sv[1], f, &rf, 20) == 0);
    augma_feed_detach(f);
    close(sv[1]);
    augma_feed_free(f);
}

typedef struct {
    AugmaFeed *feed;
    volatile int stop;
} ProducerCtx;

static void *producer_thread(void *arg) {
    ProducerCtx *ctx = (ProducerCtx *)arg;
    uint8_t pkt[188];
    memset(pkt, 0x47, sizeof(pkt));
    for (int i = 0; i < 400 && !ctx->stop; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/mt/f%d", i % 16);
        augma_feed_push_file(ctx->feed, AUGMA_SB_FILE, 0, 0, path, "application/octet-stream", pkt, 64);
        augma_feed_push_ts(ctx->feed, pkt);
    }
    return NULL;
}

static void test_thread_safety(void) {
    AugmaFeed *f = augma_feed_new(64 * 1024);
    ProducerCtx ctx = { .feed = f, .stop = 0 };
    pthread_t th;
    assert(pthread_create(&th, NULL, producer_thread, &ctx) == 0);

    for (int i = 0; i < 10; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        assert(augma_feed_attach(f, sv[0]) == 0);
        augma_feed_pump(f);
        uint8_t drain[4096];
        while (recv(sv[1], drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
        augma_feed_detach(f);
        close(sv[1]);
    }

    ctx.stop = 1;
    pthread_join(th, NULL);
    assert(augma_feed_cache_bytes(f) <= 64 * 1024);
    augma_feed_free(f);
}

int main(void) {
    test_replay_order_and_detach_retention();
    test_cap_skipping_and_entry_protection();
    test_ts_not_buffered_when_detached();
    test_resets_and_removals();
    test_thread_safety();
    printf("test_feed: all tests passed\n");
    return 0;
}
