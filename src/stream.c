#define _GNU_SOURCE
#include "stream.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef STREAM_INTERFACE
#define STREAM_INTERFACE "usb0"
#endif
#ifndef STREAM_LEASE
#define STREAM_LEASE "/tmp/tether.state"
#endif
#ifndef STREAM_PLAYER
#define STREAM_PLAYER "/usrdata/opt/packages/player/xreal_miniplay"
#endif
#ifndef PILOT_OFF
#define PILOT_OFF "/usrdata/opt/bin/pilot-off.sh"
#endif
#define DIRECT_INTERFACE "usb1"
#define DIRECT_SUBNET "169.254.1."
#define DIRECT_LEASE "/tmp/dhcpd.lease"
enum { CONTROL_PORT = 8764, MEDIA_PORT = 8765, DISCOVERY_PORT = 8766 };
_Static_assert(sizeof(struct stream_command) == 16, "stream control ABI");
_Static_assert(sizeof(struct stream_status) == 40, "stream status ABI");
_Static_assert(sizeof(struct stream_audio_info) == sizeof(struct stream_status), "stream audio ABI");

static int read_usb_lease(struct in_addr *local, struct in_addr *gateway) {
    FILE *lease = fopen(STREAM_LEASE, "r");
    if (!lease) return 0;
    int usb = 0;
    char line[96];
    while (fgets(line, sizeof(line), lease)) {
        char *end = strchr(line, '\n');
        if (end) *end = '\0';
        if (!strncmp(line, "IP=", 3)) (void)inet_pton(AF_INET, line + 3, local);
        else if (!strncmp(line, "ROUTER=", 7)) (void)inet_pton(AF_INET, line + 7, gateway);
        else if (!strcmp(line, "DEV=" STREAM_INTERFACE)) usb = 1;
    }
    fclose(lease);
    return usb && local->s_addr && gateway->s_addr && local->s_addr != gateway->s_addr;
}

static int read_direct_lease(struct in_addr *local, struct in_addr *peer) {
    FILE *lease = fopen(DIRECT_LEASE, "r");
    if (!lease) return 0;
    struct in_addr candidate = {0};
    char line[128];
    while (fgets(line, sizeof(line), lease)) {
        if (!strncmp(line, "lease ", 6)) {
            candidate.s_addr = 0;
            char *separator = strchr(line + 6, ' ');
            if (separator && !strncmp(line + 6, DIRECT_SUBNET, sizeof(DIRECT_SUBNET) - 1)) {
                *separator = '\0';
                (void)inet_pton(AF_INET, line + 6, &candidate);
            }
        } else if (candidate.s_addr && !strcmp(line, "  binding state active;\n")) {
            *peer = candidate;
        }
    }
    fclose(lease);
    return peer->s_addr && inet_pton(AF_INET, DIRECT_SUBNET "1", local) == 1;
}

static int usb_socket(int type, const char *dev) {
    int fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
#ifdef SO_BINDTODEVICE
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev) + 1) != 0) {
        close(fd);
        return -1;
    }
#endif
    return fd;
}

static void close_client(struct stream_server *s) {
    if (s->client >= 0) close(s->client);
    s->client = -1;
    s->received = 0;
}

static void close_listener(struct stream_link *link) {
    if (link->listener >= 0) close(link->listener);
    link->listener = -1;
}

static void maybe_open(struct stream_link *link, const char *dev, int direct) {
    struct in_addr local = {0}, gateway = {0};
    if (!(direct ? read_direct_lease(&local, &gateway) : read_usb_lease(&local, &gateway))) {
        close_listener(link);
        return;
    }
    if (link->listener >= 0 && link->local.s_addr == local.s_addr && link->peer.s_addr == gateway.s_addr)
        return;
    close_listener(link);
    int fd = usb_socket(SOCK_STREAM, dev);
    if (fd < 0) return;
    int enable = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(CONTROL_PORT), .sin_addr = local};
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return;
    }
    link->listener = fd;
    link->local = local;
    link->peer = gateway;
}

/* USB Tunnel (xreal-xbulk): while XREAL Stream holds a tunnel session, xbulkd creates XBULK_APP
 * and carries the phone's control connections to 127.0.0.1:8764; the player then fetches media
 * from 127.0.0.1:8765, which xbulkd forwards to the phone. Without the flag nothing listens here. */
#define XBULK_APP "/tmp/xbulk.app"
static void maybe_open_loop(struct stream_link *link) {
    if (access(XBULK_APP, F_OK) != 0) {
        close_listener(link);
        return;
    }
    if (link->listener >= 0) return;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int enable = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(CONTROL_PORT),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return;
    }
    link->listener = fd;
    link->local = addr.sin_addr;
    link->peer = addr.sin_addr;
}

static void announce(struct stream_link *link, const char *dev, const char *hello) {
    if (link->listener < 0) return;
    int fd = usb_socket(SOCK_DGRAM, dev);
    if (fd < 0) return;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr = link->local};
    struct sockaddr_in peer = {
        .sin_family = AF_INET, .sin_port = htons(DISCOVERY_PORT), .sin_addr = link->peer,
    };
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0)
        (void)sendto(fd, hello, strlen(hello), 0, (struct sockaddr *)&peer, sizeof(peer));
    close(fd);
}

static int valid_session(const char *id) {
    if (!id || strlen(id) != 32) return 0;
    for (const char *p = id; *p; ++p)
        if (!(*p >= '0' && *p <= '9') && !(*p >= 'a' && *p <= 'f')) return 0;
    return 1;
}

static int send_command(struct stream_server *s, int operation, int64_t value) {
    struct stream_command cmd = {.value = value, .operation = operation};
    return write(s->control, &cmd, sizeof(cmd)) == sizeof(cmd);
}

static void request_stop(struct stream_server *s, int64_t now) {
    if (s->player <= 0 || s->stop_deadline) return;
    if (!send_command(s, STREAM_STOP, 0)) kill(s->player, SIGTERM);
    /* SIGKILL leaks the player's MMZ (decoder + display pools) until reboot, so it is
     * the last step: STOP, then SIGTERM after 6 s (the player cleans up on it), KILL at 15 s. */
    s->stop_deadline = now + 15000;
    s->stop_term_at = now + 6000;
}

static int start_player(struct stream_server *s, const char *id, long position, long audio_track, int paused,
                        int live) {
    int commands[2], statuses[2];
    if (pipe2(commands, O_NONBLOCK) != 0) return 0;
    if (pipe2(statuses, O_NONBLOCK) != 0) {
        close(commands[0]);
        close(commands[1]);
        return 0;
    }
    if (fcntl(commands[1], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(statuses[0], F_SETFD, FD_CLOEXEC) < 0) {
        close(commands[0]);
        close(commands[1]);
        close(statuses[0]);
        close(statuses[1]);
        return 0;
    }
    char gateway[INET_ADDRSTRLEN], url[96], control[16], telemetry[16], seek[24], track[24];
    if (!inet_ntop(AF_INET, &s->client_peer, gateway, sizeof(gateway))) gateway[0] = '\0';
    snprintf(url, sizeof(url), "http://%s:%d/media/%s", gateway, MEDIA_PORT, id);
    snprintf(control, sizeof(control), "%d", commands[0]);
    snprintf(telemetry, sizeof(telemetry), "%d", statuses[1]);
    snprintf(seek, sizeof(seek), "%ld", position);
    snprintf(track, sizeof(track), "%ld", audio_track - 1);
    pid_t pid = fork();
    if (pid == 0) {
        close(commands[1]);
        close(statuses[0]);
        /* Release the large VB pools before the decoder starts: 1080p does not fit in the
         * ~40 MB MMZ left otherwise. Pilot keeps running (see pilot-off.sh). */
        pid_t helper = fork();
        if (helper == 0) {
            execl("/bin/sh", "sh", PILOT_OFF, (char *)NULL);
            _exit(127);
        }
        if (helper > 0) (void)waitpid(helper, NULL, 0);
        setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
        /* LIVE: the phone mirrors an app as raw H.264; the player shows each frame on arrival. */
        if (live) setenv("XREAL_LIVE", "1", 1);
        /* No XREAL_DISPLAY_POOL=4: the firmware still writes into the DP-input pool
         * without a DP signal and the video flickered with white stripes (seen on a
         * phone, 1080p and 720p). The player's own display pool fits after pool 6 is
         * released and falls back to one buffer otherwise. */
        /* Android decodes streamed audio and sends it to the selected output. */
        char *args[14] = {"xreal_miniplay", "--control-fd", control, "--status-fd",
                          telemetry, "--start-ms", seek, "--report-audio", "--no-audio"};
        int argc = 9;
        if (audio_track) {
            args[argc++] = "--audio-track";
            args[argc++] = track;
        }
        if (paused) args[argc++] = "--start-paused";
        args[argc++] = url;
        args[argc] = NULL;
        execv(STREAM_PLAYER, args);
        _exit(127);
    }
    close(commands[0]);
    close(statuses[1]);
    if (pid < 0) {
        close(commands[1]);
        close(statuses[0]);
        return 0;
    }
    s->control = commands[1];
    s->status_fd = statuses[0];
    s->player = pid;
    s->player_peer = s->client_peer;
    s->stop_deadline = s->stop_term_at = 0;
    memcpy(s->session, id, sizeof(s->session));
    s->status = (struct stream_status){.phase = STREAM_STARTING, .volume = 80};
    s->status_at = 0;
    s->audio_count = s->audio_ready = 0;
    return 1;
}

static int parse_value(const char *arg, long max, long *out) {
    if (!arg || !*arg) return 0;
    long n = 0;
    for (const char *p = arg; *p; ++p) {
        if (*p < '0' || *p > '9' || n > (max - (*p - '0')) / 10) return 0;
        n = n * 10 + (*p - '0');
    }
    *out = n;
    return 1;
}

static void encode_label(char *out, const char *label, size_t size) {
    static const char hex[] = "0123456789abcdef";
    size_t i = 0;
    for (; i < size && label[i]; i++) {
        unsigned char c = (unsigned char)label[i];
        *out++ = hex[c >> 4];
        *out++ = hex[c & 15];
    }
    if (!i) *out++ = '-';
    *out = '\0';
}

static void answer(struct stream_server *s, int64_t now) {
    char reply[96] = "ERR invalid\n";
    char *save = NULL;
    char *operation = strtok_r(s->line, " \r\n", &save);
    char *id = strtok_r(NULL, " \r\n", &save);
    char *argument = strtok_r(NULL, " \r\n", &save);
    if (!operation || !valid_session(id)) goto send_reply;

    long value = 0;
    if (!strcmp(operation, "START")) {
        char *track = strtok_r(NULL, " \r\n", &save);
        char *paused = strtok_r(NULL, " \r\n", &save);
        char *mode = strtok_r(NULL, " \r\n", &save);
        long audio_track = 0;
        if (!parse_value(argument, INT32_MAX, &value) ||
            (track && !parse_value(track, INT32_MAX, &audio_track)) ||
            (paused && strcmp(paused, "0") && strcmp(paused, "1")) ||
            (mode && strcmp(mode, "LIVE")) ||
            strtok_r(NULL, " \r\n", &save)) goto send_reply;
        if (s->player > 0 && strcmp(id, s->session)) {
            snprintf(reply, sizeof(reply), "ERR busy\n");
            goto send_reply;
        }
        if (strcmp(id, s->session) && !start_player(s, id, value, audio_track, paused && *paused == '1',
                                                   mode != NULL)) {
            snprintf(reply, sizeof(reply), "ERR player\n");
            goto send_reply;
        }
    } else if (strtok_r(NULL, " \r\n", &save)) {
        goto send_reply;
    } else if (strcmp(id, s->session)) {
        snprintf(reply, sizeof(reply), "ERR session\n");
        goto send_reply;
    } else if (!strcmp(operation, "RETRY") && !argument) {
        if (s->status.reserved == STREAM_NEEDS_SCALE) snprintf(reply, sizeof(reply), "RETRY SCALE\n");
        if (s->status.reserved == STREAM_NEEDS_CODEC) snprintf(reply, sizeof(reply), "RETRY CODEC\n");
        goto send_reply;
    } else if (!strcmp(operation, "TRACKS") && parse_value(argument, STREAM_MAX_AUDIO_TRACKS, &value)) {
        s->last_contact = now;
        if (!s->audio_ready) snprintf(reply, sizeof(reply), "TRACKS WAIT\n");
        else if (value >= s->audio_count) snprintf(reply, sizeof(reply), "TRACKS END\n");
        else {
            const struct stream_audio_info *track = &s->tracks[value];
            char language[sizeof(track->language) * 2 + 1], title[sizeof(track->title) * 2 + 1];
            encode_label(language, track->language, sizeof(track->language));
            encode_label(title, track->title, sizeof(track->title));
            snprintf(reply, sizeof(reply), "TRACKS %d %s %s\n", track->ordinal, language, title);
        }
        goto send_reply;
    } else if (!strcmp(operation, "STOP") && !argument) {
        request_stop(s, now);
    } else if (strcmp(operation, "STATUS") || argument) {
        int command = 0;
        if (!strcmp(operation, "PAUSE") && !argument) command = STREAM_PAUSE;
        if (!strcmp(operation, "RESUME") && !argument) command = STREAM_RESUME;
        if (!strcmp(operation, "SEEK") && parse_value(argument, INT32_MAX, &value) &&
            s->status.seekable) command = STREAM_SEEK;
        if (!strcmp(operation, "VOLUME") && parse_value(argument, 100, &value)) command = STREAM_VOLUME;
        if (!command || s->player <= 0 || s->status.phase >= STREAM_ENDED ||
            !send_command(s, command, value)) goto send_reply;
    }

    s->last_contact = now;
    /* The player reports at most every 250 ms; the phone syncs its audio to this position,
     * so give the position as of now, not as of the last report. */
    int64_t position = s->status.position_ms;
    if (s->status.phase == STREAM_PLAYING && s->status_at && now > s->status_at) {
        int64_t age = now - s->status_at;
        position += age < 1000 ? age : 1000;
        if (s->status.duration_ms > 0 && position > s->status.duration_ms) position = s->status.duration_ms;
    }
    snprintf(reply, sizeof(reply), "OK %d %lld %lld %d %d %d %d\n", s->status.phase,
             (long long)position, (long long)s->status.duration_ms, s->status.volume,
             s->status.width, s->status.height, s->status.seekable);
send_reply:
    (void)send(s->client, reply, strlen(reply), MSG_NOSIGNAL);
    close_client(s);
}

static void accept_client(struct stream_server *s, const struct stream_link *link, int64_t now) {
    if (s->client >= 0 || link->listener < 0) return;
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    int fd = accept4(link->listener, (struct sockaddr *)&peer, &length, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    if (peer.sin_addr.s_addr != link->peer.s_addr) {
        close(fd);
        return;
    }
    s->client = fd;
    s->client_peer = peer.sin_addr;
    s->client_deadline = now + 1800;
}

static void poll_client(struct stream_server *s, int64_t now) {
    if (s->client < 0) return;
    if (now >= s->client_deadline) {
        close_client(s);
        return;
    }
    ssize_t count = read(s->client, s->line + s->received, sizeof(s->line) - s->received - 1);
    if (count < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (count <= 0) {
        close_client(s);
        return;
    }
    s->received += (size_t)count;
    s->line[s->received] = '\0';
    if (strchr(s->line, '\n')) answer(s, now);
    else if (s->received == sizeof(s->line) - 1) close_client(s);
}

static void listen_refresh(struct stream_server *s, int64_t now) {
    if (now >= s->next_check) {
        /* The DHCP lease appears ~0.4 s after the USB link: until the direct listener is
         * open, look every 200 ms instead of every second, so the phone finds us sooner. */
        s->next_check = now + (s->direct.listener < 0 ? 200 : 1000);
        maybe_open(&s->tether, STREAM_INTERFACE, 0);
        maybe_open(&s->direct, DIRECT_INTERFACE, 1);
        maybe_open_loop(&s->loop);
    }
}

int stream_pending(struct stream_server *s, int64_t now) {
    listen_refresh(s, now);
    struct pollfd p[3];
    int n = 0;
    if (s->tether.listener >= 0) p[n++] = (struct pollfd){.fd = s->tether.listener, .events = POLLIN};
    if (s->direct.listener >= 0) p[n++] = (struct pollfd){.fd = s->direct.listener, .events = POLLIN};
    if (s->loop.listener >= 0) p[n++] = (struct pollfd){.fd = s->loop.listener, .events = POLLIN};
    return n > 0 && poll(p, (nfds_t)n, 0) > 0;
}

void stream_tick(struct stream_server *s, int64_t now) {
    if (s->player > 0) {
        struct stream_status pending;
        while (read(s->status_fd, &pending, sizeof(pending)) == sizeof(pending)) {
            if (pending.reserved == STREAM_AUDIO_INFO) {
                struct stream_audio_info track;
                memcpy(&track, &pending, sizeof(track));
                if (!track.ordinal) s->audio_ready = 1;
                else if (s->audio_count < STREAM_MAX_AUDIO_TRACKS) s->tracks[s->audio_count++] = track;
            } else {
                if (s->status.phase == STREAM_PAUSED && pending.phase == STREAM_PLAYING)
                    s->last_contact = now;
                s->status = pending;
                s->status_at = now;
            }
        }
        int status;
        if (waitpid(s->player, &status, WNOHANG) > 0) {
            if (s->status.phase < STREAM_ENDED)
                s->status.phase = s->stop_deadline ? STREAM_STOPPED : STREAM_ERROR;
            close(s->control);
            close(s->status_fd);
            s->player = 0;
            s->control = s->status_fd = -1;
            s->stop_deadline = s->stop_term_at = 0;
        } else {
            /* Android can suspend on pause. Keep the session resumable while USB is attached. */
            if (s->status.phase != STREAM_PAUSED && now - s->last_contact > 12000) request_stop(s, now);
            if (s->stop_term_at && now > s->stop_term_at) {
                s->stop_term_at = 0;
                kill(s->player, SIGTERM);
            }
            if (s->stop_deadline && now > s->stop_deadline) kill(s->player, SIGKILL);
        }
    }
    listen_refresh(s, now);
    if (s->player > 0 && s->status.phase == STREAM_PAUSED &&
        (s->tether.listener < 0 || s->player_peer.s_addr != s->tether.peer.s_addr) &&
        (s->direct.listener < 0 || s->player_peer.s_addr != s->direct.peer.s_addr) &&
        (s->loop.listener < 0 || s->player_peer.s_addr != s->loop.peer.s_addr))
        request_stop(s, now);
    if (now >= s->next_beacon) {
        s->next_beacon = now + 1000;
        announce(&s->tether, STREAM_INTERFACE, "XREAL-STREAM/1");
        announce(&s->direct, DIRECT_INTERFACE, "XREAL-STREAM/1 direct");
    }
    accept_client(s, &s->tether, now);
    accept_client(s, &s->direct, now);
    accept_client(s, &s->loop, now);
    poll_client(s, now);
}

void stream_close(struct stream_server *s) {
    close_client(s);
    close_listener(&s->tether);
    close_listener(&s->direct);
    close_listener(&s->loop);
    if (s->player > 0) {
        kill(s->player, SIGTERM);
        close(s->control);
        close(s->status_fd);
    }
}
