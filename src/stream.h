#ifndef XREAL_STREAM_H
#define XREAL_STREAM_H

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum { STREAM_PAUSE = 1, STREAM_RESUME, STREAM_SEEK, STREAM_VOLUME, STREAM_STOP };
enum { STREAM_STARTING = 0, STREAM_PLAYING, STREAM_PAUSED, STREAM_ENDED, STREAM_STOPPED, STREAM_ERROR };
struct stream_command {
    int64_t value;
    int32_t operation, reserved;
};
struct stream_status {
    int64_t position_ms, duration_ms;
    int32_t phase, volume, width, height;
    int32_t seekable, reserved;
};
enum { STREAM_AUDIO_INFO = -1, STREAM_MAX_AUDIO_TRACKS = 32 };
enum { STREAM_NEEDS_SCALE = 1, STREAM_NEEDS_CODEC = 2 };
struct stream_audio_info {
    char language[8], title[24];
    int32_t ordinal, kind;
};

struct stream_link {
    int listener;
    struct in_addr local, peer;
};

struct stream_server {
    int client, control, status_fd;
    pid_t player;
    struct stream_link tether, direct, loop; /* loop: 127.0.0.1 via the USB Tunnel (xbulk) */
    struct in_addr client_peer, player_peer;
    char session[33], line[128];
    size_t received;
    int64_t next_check, next_beacon, client_deadline, last_contact, stop_deadline, stop_term_at;
    struct stream_status status;
    int64_t status_at; /* launcher time (ms) when status arrived from the player */
    struct stream_audio_info tracks[STREAM_MAX_AUDIO_TRACKS];
    int audio_count, audio_ready;
};

/* the phone is knocking (a control connection waits): menus close so the main loop serves it */
int stream_pending(struct stream_server *s, int64_t now);
void stream_tick(struct stream_server *server, int64_t now);
void stream_close(struct stream_server *server);

#endif
