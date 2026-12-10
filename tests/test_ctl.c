#include <augma/protocol/ctl.h>
#include <augma/protocol/plugin_ctl.h>
#include <augma/protocol/player_ctl.h>
#include <augma/protocol/sideband.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void make_pair(int sv[2]) {
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
}

static void test_struct_sizes(void) {
    assert(sizeof(AugmaCtlHdr) == 16);
    assert(sizeof(AugmaVideoRectMsg) == 28);
    assert(sizeof(AugmaPctlPlay) == 8);
    assert(sizeof(AugmaPctlPlayUrlHdr) == 12);
    assert(sizeof(AugmaPctlVolume) == 4);
    assert(sizeof(AugmaPctlHello) == 36);
    assert(sizeof(AugmaPctlClock) == 24);
    assert(sizeof(AugmaPctlAudioStatus) == 4);
    assert(sizeof(AugmaPctlError) == 256);
    assert(sizeof(AugmaPluginSession) == 712);
    assert(sizeof(AugmaSidebandHdr) == 8);
    assert(sizeof(AugmaSbFile) == 20);
}

static void test_multi_frame_coalescing(void) {
    int sv[2];
    make_pair(sv);

    AugmaPctlHello hello = {0};
    hello.caps = AUGMA_CAP_RESIDENT | AUGMA_CAP_VOLUME | AUGMA_CAP_DBCAST_FEED;
    strcpy(hello.impl_name, "test-player");

    AugmaPctlVolume vol = { .volume = 75, .muted = 0, .gain_q15 = 24576 };
    AugmaVideoRectMsg rect = { .mode = AUGMA_VRECT_SET, .x = 100, .y = 50, .w = 960, .h = 540, .cw = 1920, .ch = 1080 };
    AugmaPctlClock clk = { .pts_us = 123456789LL, .mono_us = 987654321LL, .using_audio = 1 };

    assert(augma_ctl_send(sv[0], AUGMA_PCTL_HELLO, 0, &hello, sizeof(hello), NULL, 0) == 0);
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_VOLUME, 0, &vol, sizeof(vol), NULL, 0) == 0);
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_VIDEO_RECT, 7, &rect, sizeof(rect), NULL, 0) == 0);
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_FIRST_FRAME, 7, NULL, 0, NULL, 0) == 0);
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_CLOCK, 7, &clk, sizeof(clk), NULL, 0) == 0);

    AugmaCtlReader r;
    augma_ctl_reader_init(&r);
    AugmaCtlFrame f;

    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_HELLO && f.hdr.seq == 0 && f.hdr.size == sizeof(hello));
    AugmaPctlHello got_hello;
    memcpy(&got_hello, f.payload, sizeof(got_hello));
    assert(got_hello.caps == hello.caps && strcmp(got_hello.impl_name, "test-player") == 0);

    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_VOLUME && f.hdr.size == sizeof(vol));
    AugmaPctlVolume got_vol;
    memcpy(&got_vol, f.payload, sizeof(got_vol));
    assert(got_vol.volume == 75 && got_vol.muted == 0 && got_vol.gain_q15 == 24576);

    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_VIDEO_RECT && f.hdr.seq == 7 && f.hdr.size == sizeof(rect));
    AugmaVideoRectMsg got_rect;
    memcpy(&got_rect, f.payload, sizeof(got_rect));
    assert(got_rect.mode == AUGMA_VRECT_SET && got_rect.w == 960 && got_rect.cw == 1920);

    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_FIRST_FRAME && f.hdr.seq == 7 && f.hdr.size == 0 && f.payload == NULL);

    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_CLOCK && f.hdr.seq == 7 && f.hdr.size == sizeof(clk));
    AugmaPctlClock got_clk;
    memcpy(&got_clk, f.payload, sizeof(got_clk));
    assert(got_clk.pts_us == clk.pts_us && got_clk.mono_us == clk.mono_us && got_clk.using_audio == 1);

    /* Now empty -> EAGAIN (0) */
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 0);

    augma_ctl_reader_destroy(&r);
    close(sv[0]);
    close(sv[1]);
}

static void test_partial_byte_reads(void) {
    int sv[2];
    make_pair(sv);

    AugmaPctlError err = {0};
    strcpy(err.code, "HTTP_404");
    strcpy(err.detail, "channel stream not found");

    AugmaCtlHdr hdr = {
        .magic = AUGMA_CTL_MAGIC,
        .version = AUGMA_CTL_VERSION,
        .n_fds = 0,
        .type = AUGMA_PCTL_STREAM_ERROR,
        .flags = 0,
        .seq = 42,
        .size = sizeof(err),
    };
    uint8_t wire[sizeof(hdr) + sizeof(err)];
    memcpy(wire, &hdr, sizeof(hdr));
    memcpy(wire + sizeof(hdr), &err, sizeof(err));

    AugmaCtlReader r;
    augma_ctl_reader_init(&r);
    AugmaCtlFrame f;

    size_t pos = 0;
    while (pos < sizeof(wire)) {
        size_t chunk = (sizeof(wire) - pos > 5) ? 5 : (sizeof(wire) - pos);
        assert(write(sv[0], wire + pos, chunk) == (ssize_t)chunk);
        pos += chunk;
        int rc = augma_ctl_reader_step(&r, sv[1], &f);
        if (pos < sizeof(wire)) {
            assert(rc == 0);
        } else {
            assert(rc == 1);
            assert(f.hdr.type == AUGMA_PCTL_STREAM_ERROR && f.hdr.seq == 42);
            AugmaPctlError got;
            memcpy(&got, f.payload, sizeof(got));
            assert(strcmp(got.code, "HTTP_404") == 0);
            assert(strcmp(got.detail, "channel stream not found") == 0);
        }
    }

    augma_ctl_reader_destroy(&r);
    close(sv[0]);
    close(sv[1]);
}

static void test_scm_rights_multi_fd(void) {
    int sv[2];
    make_pair(sv);

    int p1[2], p2[2], p3[2];
    assert(pipe(p1) == 0);
    assert(pipe(p2) == 0);
    assert(pipe(p3) == 0);
    assert(write(p1[1], "STRM", 4) == 4);
    assert(write(p2[1], "MEDI", 4) == 4);
    assert(write(p3[1], "FEED", 4) == 4);

    AugmaPctlPlay play = { .format = AUGMA_STREAM_FMT_TLV, .service_id = 101, .network_id = 4 };
    int play_fds[2] = { p1[0], p2[0] };
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_PLAY, 11, &play, sizeof(play), play_fds, 2) == 0);

    AugmaPctlVolume vol = { .volume = 50, .muted = 1, .gain_q15 = 0 };
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_VOLUME, 0, &vol, sizeof(vol), NULL, 0) == 0);

    int feed_fds[1] = { p3[0] };
    assert(augma_ctl_send(sv[0], AUGMA_PCTL_FEED_ATTACH, 11, NULL, 0, feed_fds, 1) == 0);

    AugmaCtlReader r;
    augma_ctl_reader_init(&r);
    AugmaCtlFrame f;

    /* Frame 1: PLAY with 2 fds */
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_PLAY && f.hdr.n_fds == 2 && f.hdr.seq == 11);
    assert(f.fds[0] >= 0 && f.fds[1] >= 0);
    assert((fcntl(f.fds[0], F_GETFD) & FD_CLOEXEC) != 0);
    assert((fcntl(f.fds[1], F_GETFD) & FD_CLOEXEC) != 0);
    char tok[5] = {0};
    assert(read(f.fds[0], tok, 4) == 4 && strcmp(tok, "STRM") == 0);
    assert(read(f.fds[1], tok, 4) == 4 && strcmp(tok, "MEDI") == 0);
    augma_ctl_frame_close_fds(&f);

    /* Frame 2: VOLUME with 0 fds */
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_VOLUME && f.hdr.n_fds == 0);
    assert(f.fds[0] == -1 && f.fds[1] == -1);

    /* Frame 3: FEED_ATTACH with 1 fd */
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_FEED_ATTACH && f.hdr.n_fds == 1 && f.hdr.seq == 11);
    assert(f.fds[0] >= 0 && f.fds[1] == -1);
    assert((fcntl(f.fds[0], F_GETFD) & FD_CLOEXEC) != 0);
    assert(read(f.fds[0], tok, 4) == 4 && strcmp(tok, "FEED") == 0);
    augma_ctl_frame_close_fds(&f);

    augma_ctl_reader_destroy(&r);
    close(p1[0]); close(p1[1]);
    close(p2[0]); close(p2[1]);
    close(p3[0]); close(p3[1]);
    close(sv[0]); close(sv[1]);
}

static void test_play_url_codec(void) {
    int sv[2];
    make_pair(sv);

    int mp[2];
    assert(pipe(mp) == 0);
    assert(write(mp[1], "M", 1) == 1);

    const char *hdrs[] = {
        "X-Mirakurun-Priority: 0",
        "Accept: video/MP2T",
        "User-Agent: augma/1"
    };
    assert(augma_pctl_send_play_url(sv[0], 99, mp[0], AUGMA_STREAM_FMT_TS, 1024,
                                    "http://127.0.0.1:40772/api/services/1024/stream",
                                    "video/MP2T", hdrs, 3) == 0);

    AugmaCtlReader r;
    augma_ctl_reader_init(&r);
    AugmaCtlFrame f;
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PCTL_PLAY_URL && f.hdr.seq == 99 && f.hdr.n_fds == 1);
    char ch = 0;
    assert(read(f.fds[0], &ch, 1) == 1 && ch == 'M');

    AugmaPctlPlayUrlHdr ph;
    const char *url = NULL, *mime = NULL;
    const char *out_hdrs[4] = {0};
    assert(augma_pctl_parse_play_url(f.payload, f.hdr.size, &ph, &url, &mime, out_hdrs, 4) == 0);
    assert(ph.format == AUGMA_STREAM_FMT_TS && ph.service_id == 1024 && ph.n_headers == 3);
    assert(strcmp(url, "http://127.0.0.1:40772/api/services/1024/stream") == 0);
    assert(strcmp(mime, "video/MP2T") == 0);
    assert(strcmp(out_hdrs[0], hdrs[0]) == 0);
    assert(strcmp(out_hdrs[1], hdrs[1]) == 0);
    assert(strcmp(out_hdrs[2], hdrs[2]) == 0);
    augma_ctl_frame_close_fds(&f);

    /* Test empty mime + 0 headers + no media_fd */
    assert(augma_pctl_send_play_url(sv[0], 100, -1, AUGMA_STREAM_FMT_TLV, 101,
                                    "http://example.invalid/tlv", NULL, NULL, 0) == 0);
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.n_fds == 0);
    assert(augma_pctl_parse_play_url(f.payload, f.hdr.size, &ph, &url, &mime, NULL, 0) == 0);
    assert(strcmp(url, "http://example.invalid/tlv") == 0 && strcmp(mime, "") == 0 && ph.n_headers == 0);

    /* Malformed payload rejection */
    assert(augma_pctl_parse_play_url(f.payload, 4, &ph, &url, &mime, NULL, 0) == -1);
    assert(errno == EPROTO);

    augma_ctl_reader_destroy(&r);
    close(mp[0]); close(mp[1]);
    close(sv[0]); close(sv[1]);
}

static void test_dbctl_and_key_names(void) {
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_UP), "up") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_ENTER), "enter") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_DATA), "data") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_0), "0") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_DIGIT_0), "0") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_9), "9") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_10), "10") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_11), "11") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_12), "12") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_DIGIT_11), "11") == 0);
    assert(strcmp(augma_plugin_key_name(AUGMA_PLUGIN_KEY_DIGIT_12), "12") == 0);
    assert(augma_plugin_key_name(0) == NULL);
    assert(augma_plugin_key_name(999) == NULL);

    int sv[2];
    make_pair(sv);
    int fp[2];
    make_pair(fp);

    AugmaPluginSession open_msg = {0};
    open_msg.stream_format = AUGMA_PLUGIN_STREAM_TLV;
    open_msg.input_source = AUGMA_PLUGIN_SOURCE_ONAIR;
    open_msg.has_program = 1;
    open_msg.has_tsid = 1;
    open_msg.service_id = 101;
    open_msg.network_id = 4;
    open_msg.transport_stream_id = 0x4010;
    open_msg.event_id = 12345;
    open_msg.start_time_ms = 1700000000000LL;
    open_msg.duration_ms = 1800000LL;
    strcpy(open_msg.title, "News");
    strcpy(open_msg.synopsis, "Evening news");

    int fds[1] = { fp[0] };
    assert(augma_ctl_send(sv[0], AUGMA_PLUGIN_CTL_OPEN, 3, &open_msg, sizeof(open_msg), fds, 1) == 0);

    AugmaCtlReader r;
    augma_ctl_reader_init(&r);
    AugmaCtlFrame f;
    assert(augma_ctl_reader_Step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PLUGIN_CTL_OPEN && f.hdr.n_fds == 1 && f.hdr.size == sizeof(open_msg));
    AugmaPluginSession got;
    memcpy(&got, f.payload, sizeof(got));
    assert(got.stream_format == AUGMA_PLUGIN_STREAM_TLV && got.service_id == 101 && strcmp(got.title, "News") == 0);
    augma_ctl_frame_close_fds(&f);

    assert(augma_ctl_send(sv[0], AUGMA_PLUGIN_CTL_OPEN, 4, &open_msg, sizeof(open_msg), NULL, 0) == 0);
    assert(augma_ctl_reader_step(&r, sv[1], &f) == 1);
    assert(f.hdr.type == AUGMA_PLUGIN_CTL_OPEN && f.hdr.n_fds == 0 && f.hdr.seq == 4);
    memcpy(&got, f.payload, sizeof(got));
    assert(got.service_id == 101 && got.event_id == 12345);
    augma_ctl_frame_close_fds(&f);

    augma_ctl_reader_destroy(&r);
    close(fp[0]); close(fp[1]);
    close(sv[0]); close(sv[1]);
}

static void test_malformed_and_orphan_fd_cleanup(void) {
    /* 1. Oversized frame rejection */
    {
        int sv[2];
        make_pair(sv);
        AugmaCtlHdr bad = {
            .magic = AUGMA_CTL_MAGIC,
            .version = AUGMA_CTL_VERSION,
            .n_fds = 0,
            .type = AUGMA_PCTL_STOP,
            .flags = 0,
            .seq = 1,
            .size = AUGMA_CTL_MAX_PAYLOAD + 1u,
        };
        assert(write(sv[0], &bad, sizeof(bad)) == (ssize_t)sizeof(bad));
        AugmaCtlReader r;
        augma_ctl_reader_init(&r);
        AugmaCtlFrame f;
        assert(augma_ctl_reader_step(&r, sv[1], &f) == -1);
        assert(errno == EPROTO);
        augma_ctl_reader_destroy(&r);
        close(sv[0]); close(sv[1]);
    }

    /* 2. Bad magic with attached SCM_RIGHTS fd -> must auto-close orphan fd */
    {
        int sv[2];
        make_pair(sv);
        int orphan_pipe[2];
        assert(pipe(orphan_pipe) == 0);

        AugmaCtlHdr bad = {
            .magic = 0xDEADu,
            .version = AUGMA_CTL_VERSION,
            .n_fds = 1,
            .type = AUGMA_PCTL_FEED_ATTACH,
            .flags = 0,
            .seq = 1,
            .size = 0,
        };
        struct iovec iov = { .iov_base = &bad, .iov_len = sizeof(bad) };
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cbuf;
        memset(&cbuf, 0, sizeof(cbuf));
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf.buf;
        msg.msg_controllen = sizeof(cbuf.buf);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &orphan_pipe[0], sizeof(int));
        assert(sendmsg(sv[0], &msg, 0) == (ssize_t)sizeof(bad));

        /* Close sender's copy of read end so ONLY the in-flight/received fd keeps pipe alive */
        close(orphan_pipe[0]);

        AugmaCtlReader r;
        augma_ctl_reader_init(&r);
        AugmaCtlFrame f;
        assert(augma_ctl_reader_step(&r, sv[1], &f) == -1);
        assert(errno == EPROTO);

        /* Because reader auto-closed the orphan read fd, polling write end must see POLLERR/POLLHUP */
        struct pollfd pfd = { .fd = orphan_pipe[1], .events = POLLOUT };
        assert(poll(&pfd, 1, 100) == 1);
        assert((pfd.revents & (POLLERR | POLLHUP)) != 0);

        augma_ctl_reader_destroy(&r);
        close(orphan_pipe[1]);
        close(sv[0]); close(sv[1]);
    }

    /* 3. Header claims n_fds=1 without SCM_RIGHTS -> EPROTO */
    {
        int sv[2];
        make_pair(sv);
        AugmaCtlHdr bad = {
            .magic = AUGMA_CTL_MAGIC,
            .version = AUGMA_CTL_VERSION,
            .n_fds = 1,
            .type = AUGMA_PCTL_FEED_ATTACH,
            .flags = 0,
            .seq = 1,
            .size = 0,
        };
        assert(write(sv[0], &bad, sizeof(bad)) == (ssize_t)sizeof(bad));
        AugmaCtlReader r;
        augma_ctl_reader_init(&r);
        AugmaCtlFrame f;
        assert(augma_ctl_reader_step(&r, sv[1], &f) == -1);
        assert(errno == EPROTO);
        augma_ctl_reader_destroy(&r);
        close(sv[0]); close(sv[1]);
    }
}

static void test_clean_and_truncated_eof(void) {
    /* Clean EOF */
    {
        int sv[2];
        make_pair(sv);
        close(sv[0]);
        AugmaCtlReader r;
        augma_ctl_reader_init(&r);
        AugmaCtlFrame f;
        assert(augma_ctl_reader_step(&r, sv[1], &f) == -1);
        assert(errno == 0);
        augma_ctl_reader_destroy(&r);
        close(sv[1]);
    }

    /* Truncated EOF */
    {
        int sv[2];
        make_pair(sv);
        uint8_t partial[6] = { 0x43, 0x41, 1, 0, 1, 1 };
        assert(write(sv[0], partial, sizeof(partial)) == (ssize_t)sizeof(partial));
        close(sv[0]);
        AugmaCtlReader r;
        augma_ctl_reader_init(&r);
        AugmaCtlFrame f;
        assert(augma_ctl_reader_step(&r, sv[1], &f) == -1);
        assert(errno == EPROTO);
        augma_ctl_reader_destroy(&r);
        close(sv[1]);
    }
}

int main(void) {
    test_struct_sizes();
    test_multi_frame_coalescing();
    test_partial_byte_reads();
    test_scm_rights_multi_fd();
    test_play_url_codec();
    test_dbctl_and_key_names();
    test_malformed_and_orphan_fd_cleanup();
    test_clean_and_truncated_eof();
    printf("test_ctl: all tests passed\n");
    return 0;
}
