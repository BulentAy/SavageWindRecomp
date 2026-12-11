// Native co-op transport. Only the worker touches sockets or wire bytes.
#include "coop_net.h"
#include "update_crypto.h"
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET Sock;
#define BAD_SOCKET INVALID_SOCKET
#define net_close closesocket
#define SEND_FLAGS 0
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int Sock;
#define BAD_SOCKET (-1)
#define net_close close
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif
#endif

enum { LINE_MAX_BYTES = 400, ACTION_MAX_BYTES = 6144, QUEUE_SIZE = 32, TIMEOUT_MS = 5000, POSE_MS = 100, STALE_MS = 2000, KEEP_MS = 1000, HOLD_MS = 60000, WORLD_MS = 500, PING_MS = 3000, SILENT_MS = 10000 };
typedef struct {
    atomic_uint head, tail;
    CoopNetEvent data[QUEUE_SIZE];
} Queue;

static struct {
    pthread_mutex_t lifecycle;
    pthread_t thread;
    atomic_bool running, connected;
    atomic_uint sent, received;
    struct sockaddr_in address;
    char password[1025], build[17];
    atomic_int rejection;
    Queue tx, rx;
} net = {.lifecycle = PTHREAD_MUTEX_INITIALIZER};

static unsigned room(Queue *q) {
    unsigned head = atomic_load_explicit(&q->head, memory_order_relaxed);
    return QUEUE_SIZE - (head - atomic_load_explicit(&q->tail, memory_order_acquire));
}

static void enqueue(Queue *q, const CoopNetEvent *event) {
    unsigned head = atomic_load_explicit(&q->head, memory_order_relaxed);
    q->data[head % QUEUE_SIZE] = *event;
    atomic_store_explicit(&q->head, head + 1, memory_order_release);
}

static bool dequeue(Queue *q, CoopNetEvent *event) {
    unsigned tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    if (tail == atomic_load_explicit(&q->head, memory_order_acquire)) return false;
    *event = q->data[tail % QUEUE_SIZE];
    atomic_store_explicit(&q->tail, tail + 1, memory_order_release);
    return true;
}

static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

bool coop_net_connected(void) { return atomic_load(&net.connected); }

enum { INCOMPATIBLE = 1, BAD_PASSWORD };
const char *coop_net_error(void) {
    switch (atomic_load(&net.rejection)) {
    case INCOMPATIBLE: return "Incompatible co-op version or game build";
    case BAD_PASSWORD: return "Co-op password rejected";
    default: return NULL;
    }
}

static bool refuse(int reason) {
    atomic_store(&net.rejection, reason);
    fprintf(stderr, "[coop] %s\n", coop_net_error());
    return false;
}

void coop_net_counts(unsigned *sent, unsigned *received) {
    *sent = atomic_load(&net.sent);
    *received = atomic_load(&net.received);
}

static void copy_local_gear(CoopGear out[COOP_GEAR_SLOTS]);

bool coop_net_push(const float m[12], CoopAnim anim, const CoopClip clips[COOP_CLIP_LAYERS]) {
    if (!atomic_load(&net.running) || !room(&net.tx)) return false;
    CoopNetEvent event = {.received_ms = now_ms(), .anim = anim};
    memcpy(event.m, m, sizeof event.m);
    if (clips) memcpy(event.clips, clips, sizeof event.clips);
    copy_local_gear(event.gear);
    enqueue(&net.tx, &event);
    return true;
}

bool coop_net_pop(CoopNetEvent *event) { return dequeue(&net.rx, event); }

// Worn weapons: the latest table each way (newest wins, nothing queued), under a lock held only for a copy.
static struct {
    pthread_mutex_t lock;
    CoopGear out[COOP_GEAR_SLOTS], in[COOP_GEAR_SLOTS];
    uint32_t in_peer;
} gear = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void copy_local_gear(CoopGear out[COOP_GEAR_SLOTS]) {
    pthread_mutex_lock(&gear.lock);
    memcpy(out, gear.out, sizeof gear.out);
    pthread_mutex_unlock(&gear.lock);
}

void coop_net_set_gear(const CoopGear g[COOP_GEAR_SLOTS]) {
    pthread_mutex_lock(&gear.lock);
    memcpy(gear.out, g, sizeof gear.out);
    pthread_mutex_unlock(&gear.lock);
}

uint32_t coop_net_peer_gear(CoopGear g[COOP_GEAR_SLOTS]) {
    pthread_mutex_lock(&gear.lock);
    memcpy(g, gear.in, sizeof gear.in);
    uint32_t peer = gear.in_peer;
    pthread_mutex_unlock(&gear.lock);
    return peer;
}

static void gear_reset(bool out) {
    pthread_mutex_lock(&gear.lock);
    memset(gear.in, 0, sizeof gear.in);
    gear.in_peer = 0;
    if (out) memset(gear.out, 0, sizeof gear.out);
    pthread_mutex_unlock(&gear.lock);
}

static struct {
    pthread_mutex_t lock;
    bool enabled, host;
    CoopWorld in, out;
} world = {.lock = PTHREAD_MUTEX_INITIALIZER};

bool coop_net_world(CoopWorld *sample, bool *host) {
    uint64_t now = now_ms();
    pthread_mutex_lock(&world.lock);
    *sample = world.in;
    *host = world.host;
    bool enabled = world.enabled;
    pthread_mutex_unlock(&world.lock);
    if (!*host && now - sample->received_ms > STALE_MS) sample->received_ms = 0;
    return enabled;
}

void coop_net_publish_world(const CoopWorld *sample) {
    pthread_mutex_lock(&world.lock);
    if (world.host) {
        world.out = *sample;
        world.out.received_ms = now_ms();
    }
    pthread_mutex_unlock(&world.lock);
}

static void world_role(bool enabled, bool host) {
    pthread_mutex_lock(&world.lock);
    world.enabled = enabled;
    world.host = host;
    world.in.received_ms = world.out.received_ms = 0;
    pthread_mutex_unlock(&world.lock);
}

static bool digits(const char *s) { return *s && s[strspn(s, "0123456789")] == 0; }

static uint32_t id_of(const char *s) {
    if (!digits(s) || strlen(s) > 10) return 0;
    unsigned long long v = strtoull(s, NULL, 10);
    return v <= UINT32_MAX ? (uint32_t)v : 0;
}

static bool valid_pose(const float m[12]) {
    for (int i = 0; i < 12; i++)
        if (!(fabsf(m[i]) <= (i % 4 == 3 ? 100000.0f : 1.1f))) return false;
    for (int i = 0; i < 12; i += 4) {
        for (int j = 0; j <= i; j += 4) {
            float dot = m[i]*m[j] + m[i+1]*m[j+1] + m[i+2]*m[j+2];
            if (fabsf(dot - (i == j)) > 0.25f) return false;
        }
    }
    return m[0]*(m[5]*m[10] - m[6]*m[9]) + m[1]*(m[6]*m[8] - m[4]*m[10]) +
           m[2]*(m[4]*m[9] - m[5]*m[8]) > 0;
}

typedef struct {
    enum { CONNECTING, HELLO, WELCOME, ONLINE } phase;
    uint32_t self, peer, host;
    bool present, action, world_enabled;
    uint64_t deadline, last_pose, next_tx, tx_deadline, next_gear, next_world, next_ping, last_rx;
    unsigned used, sent, pending, gear_turn;
    CoopGear gear_sent[COOP_GEAR_SLOTS];
    // The last pose sent, sent again every KEEP_MS while the game makes none (a menu stops its updates) for up to
    // HOLD_MS after it was made: the peer's ghost stays, still, instead of leaving after STALE_MS.
    CoopNetEvent held;
    uint64_t held_ms, last_send;
    char line[ACTION_MAX_BYTES + 1], out[ACTION_MAX_BYTES + 2];
#ifdef _WIN32
    _locale_t numeric;
#endif
} Session;

static void leave(Session *s, uint64_t now) {
    if (!s->present) return;
    CoopNetEvent event = {.type = COOP_NET_LEFT, .id = s->peer, .received_ms = now};
    enqueue(&net.rx, &event);
    s->present = false;
    gear_reset(false);
}

// "Weapon_" and 1..16 letters, digits or _ (the game's weapon, sheath, bow and shield actor names).
static bool gear_name(const char *name) {
    size_t n = strlen(name);
    return n > 7 && n < COOP_GEAR_NAME && !strncmp(name, "Weapon_", 7) &&
           strspn(name + 7, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == n - 7;
}

// (the hand joints and the wrists they hang from: a hand item is sent against its wrist)
static bool gear_bone(unsigned bone) {
    return bone == 10 || bone == 26 || bone == 34 || bone == 50 || bone == 92 || bone == 104;
}

static bool gear_pose(const float m[12]) {
    return valid_pose(m) && fabsf(m[3]) <= COOP_GEAR_REACH && fabsf(m[7]) <= COOP_GEAR_REACH &&
           fabsf(m[11]) <= COOP_GEAR_REACH;
}

static bool wire_float(Session *s, const char *num, float *out) {
    if (num[strspn(num, "0123456789.eE+-")]) return false;
    char *end;
#ifdef _WIN32
    double v = _strtod_l(num, &end, s->numeric);
#else
    (void)s;
    double v = strtod(num, &end);
#endif
    if (*end || end == num || !(fabs(v) <= 100000.0)) return false;
    *out = (float)v;
    return true;
}

static bool small_int(const char *s, int max, int *out) {
    if (!strcmp(s, "-1")) { *out = -1; return true; }
    if (!digits(s) || strlen(s) > 2 || (*out = atoi(s)) > max) return false;
    return true;
}

static void world_record(Session *s, char **f, uint64_t now) {
    CoopWorld sample = {.received_ms = now};
    if (!s->world_enabled || !s->host || id_of(f[1]) != s->host ||
        !wire_float(s, f[2], &sample.time) || sample.time < 0 || sample.time >= 360 ||
        !small_int(f[3], 8, &sample.weather) || !small_int(f[4], 63, &sample.climate) ||
        !wire_float(s, f[5], &sample.moon_timer) || (sample.moon_timer != -1 && sample.moon_timer < 0) ||
        !small_int(f[6], 1, &sample.moon)) return;
    pthread_mutex_lock(&world.lock);
    world.in = sample;
    pthread_mutex_unlock(&world.lock);
}

static unsigned read_gear(Session *s, CoopGear *g, char **f, unsigned n) {
    if (!n) return 0;
    if (!strcmp(f[0], "-")) return 1;
    if (n < 13 || !gear_name(f[0])) return 0;
    for (unsigned i = 0; i < 12; i++)
        if (!wire_float(s, f[i + 1], &g->m[i])) return 0;
    if (!gear_pose(g->m)) return 0;
    strcpy(g->name, f[0]);
    return 13;
}

// WPN <id> <slot> - | WPN <id> <slot> <name> <12 numbers>, from the remote whose poses we follow.
static void gear_record(Session *s, char **f, unsigned n) {
    // shortcut: one remote at a time, like MTX; a peer table comes with multiple ghosts.
    if ((n != 4 && n != 16) || !s->peer || id_of(f[1]) != s->peer || strlen(f[2]) != 1 || f[2][0] < '0' ||
        f[2][0] >= '0' + COOP_GEAR_SLOTS) return;
    CoopGear g = {0};
    if (read_gear(s, &g, f + 3, n - 3) != n - 3) return;
    pthread_mutex_lock(&gear.lock);
    if (gear.in_peer != s->peer) {
        memset(gear.in, 0, sizeof gear.in);
        gear.in_peer = s->peer;
    }
    gear.in[f[2][0] - '0'] = g;
    pthread_mutex_unlock(&gear.lock);
}

static bool gear_moved(const CoopGear *a, const CoopGear *b) {
    if (strcmp(a->name, b->name)) return true;
    for (int i = 0; a->name[0] && i < 12; i++)
        if (fabsf(a->m[i] - b->m[i]) > (i % 4 == 3 ? 0.02f : 0.03f)) return true;
    return false;
}

// One WPN record into s->out: a changed slot first, else the next worn one in turn (a late peer's refresh).
// Returns the length (0: nothing to send, < 0: error) and whether a slot had changed.
static int gear_line(Session *s, bool *changed) {
    CoopGear now[COOP_GEAR_SLOTS];
    copy_local_gear(now);
    int slot = -1;
    for (unsigned k = 0; k < COOP_GEAR_SLOTS; k++) {
        unsigned i = (s->gear_turn + k) % COOP_GEAR_SLOTS;
        now[i].name[COOP_GEAR_NAME - 1] = 0;
        if (now[i].name[0] && (!gear_name(now[i].name) || !gear_pose(now[i].m))) memset(&now[i], 0, sizeof now[i]);
        if (slot < 0 && gear_moved(&now[i], &s->gear_sent[i])) slot = (int)i;
    }
    *changed = slot >= 0;
    for (unsigned k = 0; slot < 0 && k < COOP_GEAR_SLOTS; k++)
        if (now[(s->gear_turn + k) % COOP_GEAR_SLOTS].name[0]) slot = (int)((s->gear_turn + k) % COOP_GEAR_SLOTS);
    if (slot < 0) return 0;
    s->gear_turn = (unsigned)slot + 1;
    s->gear_sent[slot] = now[slot];
    const float *m = now[slot].m;
    if (!now[slot].name[0]) return snprintf(s->out, sizeof s->out, "WPN %d -\n", slot);
    const char *fmt = "WPN %d %s %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\n";
#define GEAR_ARGS slot, now[slot].name, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]
#ifdef _WIN32
    return _snprintf_l(s->out, sizeof s->out, fmt, s->numeric, GEAR_ARGS);
#else
    return snprintf(s->out, sizeof s->out, fmt, GEAR_ARGS);
#endif
#undef GEAR_ARGS
}

static void auth(Session *s, const char *challenge) {
    static const char hex[] = "0123456789abcdef";
    UcSha256 sha;
    uint8_t digest[32];
    uc_sha256_init(&sha);
    uc_sha256_update(&sha, challenge, 16);
    uc_sha256_update(&sha, net.password, strlen(net.password));
    uc_sha256_final(&sha, digest);
    unsigned n = (unsigned)snprintf(s->out, sizeof s->out, "VER 6 %s 2\nAUTH ", net.build);
    for (unsigned i = 0; i < sizeof digest; i++) {
        s->out[n++] = hex[digest[i] >> 4];
        s->out[n++] = hex[digest[i] & 15];
    }
    s->out[n++] = '\n';
    s->sent = 0;
    s->pending = n;
}

static bool clip_pair(Session *s, CoopClip *clip, const char *name, const char *frame, bool action) {
    if (!wire_float(s, frame, &clip->frame) || !(clip->frame >= 0 && clip->frame <= 10000)) return false;
    if (action && !strcmp(name, "-")) return clip->frame == 0;
    size_t len = strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
    if (!len || name[len] || len >= sizeof clip->name) return false;
    memcpy(clip->name, name, len + 1);
    return true;
}

static bool record(Session *s, uint64_t now) {
    char *f[21 + 26 * COOP_GEAR_SLOTS], *p = s->line;
    const char *ws = " \t\v\f\r";
    unsigned n = 0;
    while (*(p += strspn(p, ws))) {
        if (n == sizeof f / sizeof *f) return s->phase == ONLINE;
        f[n++] = p;
        p += strcspn(p, ws);
        if (*p) *p++ = 0;
    }
    if (s->phase == HELLO) {
        if (n < 4 || strcmp(f[0], "HELLO") || !(s->self = id_of(f[1]))) return false;
        if (n != 6 || strcmp(f[2], "6") || strcmp(f[4], net.build) || strcmp(f[5], "2"))
            return refuse(INCOMPATIBLE);
        if (strlen(f[3]) != 16 || strspn(f[3], "0123456789abcdefABCDEF") != 16) return false;
        auth(s, f[3]);
        s->phase = WELCOME;
        return true;
    }
    if (s->phase == WELCOME) {
        if (n && !strcmp(f[0], "REFUSE")) return refuse(INCOMPATIBLE);
        if (n == 1 && !strcmp(f[0], "DENY")) return refuse(BAD_PASSWORD);
        if (n != 1 || strcmp(f[0], "WELCOME") || s->pending) return false;
        s->phase = ONLINE;
        const char caps[] = "CAP ACT\nCAP WORLD\n";
        memcpy(s->out, caps, sizeof caps - 1);
        s->sent = 0;
        s->pending = sizeof caps - 1;
        s->next_ping = now + PING_MS;
        s->tx_deadline = now + TIMEOUT_MS;
        atomic_store(&net.connected, true);
        fprintf(stderr, "[coop] WELCOME id=%u\n", s->self);
        return true;
    }
    if (n == 3 && !strcmp(f[0], "HOST")) {
        uint32_t id = id_of(f[1]);
        if (id && (!strcmp(f[2], "0") || !strcmp(f[2], "1")) && (id != s->host || s->world_enabled != (f[2][0] == '1'))) {
            s->host = id;
            s->world_enabled = f[2][0] == '1';
            world_role(s->world_enabled, id == s->self);
            fprintf(stderr, "[coop] HOST id=%u self=%d world=%d\n", id, id == s->self, s->world_enabled);
        }
        return true;
    }
    if (n == 7 && !strcmp(f[0], "WORLD")) {
        world_record(s, f, now);
        return true;
    }
    if (n == 2 && !strcmp(f[0], "CAP") && !strcmp(f[1], "ACT")) {
        s->action = true;
        return true;
    }
    if (n == 2 && !strcmp(f[0], "BYE") && s->peer && id_of(f[1]) == s->peer) {
        leave(s, now);
        s->peer = 0;
    }
    if (n >= 3 && !strcmp(f[0], "WPN")) {
        gear_record(s, f, n);
        return true;
    }
    bool action = n >= 21 && s->action && !strcmp(f[0], "ACT");
    if (!action && ((n != 14 && n != 15 && n != 17) || strcmp(f[0], "MTX"))) return true;
    uint32_t id = id_of(f[1]);
    // shortcut: one remote at a time, replace with a peer table for multiple actors.
    if (!id || id == s->self || (s->peer && s->peer != id)) return true;
    CoopNetEvent event = {.type = COOP_NET_POSE, .id = id, .received_ms = now};
    if (n >= 15) {
        const char *a = f[14];
        if (!digits(a + (*a == '+' || *a == '-'))) return true;
        long long v = strtoll(a, NULL, 10);
        if (v < INT32_MIN || v > INT32_MAX) return true;
        if (v >= COOP_ANIM_IDLE && v <= COOP_ANIM_GLIDE) event.anim = (CoopAnim)v;
    }
    for (unsigned i = 0; i < 12; i++) {
        const char *num = f[i + 2];
        if (num[strspn(num, "0123456789.eE+-")]) return true;
        char *end;
#ifdef _WIN32
        double v = _strtod_l(num, &end, s->numeric);
#else
        double v = strtod(num, &end);
#endif
        if (*end || end == num || !(fabs(v) <= (i % 4 == 3 ? 100000.0 : 1.1))) return true;
        event.m[i] = (float)v;
    }
    for (unsigned layer = 0; layer < (action ? COOP_CLIP_LAYERS : n == 17 ? 1 : 0); layer++)
        if (!clip_pair(s, &event.clips[layer], f[15 + 2 * layer], f[16 + 2 * layer], action)) return true;
    if (action && n > 21) {
        unsigned pos = 21;
        for (unsigned i = 0; i < COOP_GEAR_SLOTS; i++) {
            unsigned used = read_gear(s, &event.gear[i], f + pos, n - pos);
            if (!used) return true;
            pos += used;
            if (used == 13 && pos < n && f[pos][0] == 'B') {
                unsigned bone = id_of(f[pos++] + 1);
                if (!gear_bone(bone) || n - pos < 12) return true;
                for (unsigned k = 0; k < 12; k++)
                    if (!wire_float(s, f[pos++], &event.gear[i].grip[k])) return true;
                if (!gear_pose(event.gear[i].grip)) return true;
                event.gear[i].bone = bone;
            }
        }
        if (pos != n) return true;
        event.has_gear = true;
    }
    if (!valid_pose(event.m)) return true;
    s->last_pose = now;
    // Reserve one slot for LEFT even when the consumer stops draining poses.
    if (room(&net.rx) < (s->present ? 2u : 3u)) return true;
    s->peer = id;
    if (!s->present) {
        CoopNetEvent joined = {.type = COOP_NET_JOIN, .id = id, .received_ms = now};
        enqueue(&net.rx, &joined);
        s->present = true;
    }
    enqueue(&net.rx, &event);
    atomic_fetch_add(&net.received, 1);
    return true;
}

static bool retryable(void) {
#ifdef _WIN32
    int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || err == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == EINPROGRESS;
#endif
}

static Sock open_socket(void) {
    Sock fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == BAD_SOCKET) return fd;
#ifdef _WIN32
    u_long on = 1;
    bool ok = ioctlsocket(fd, FIONBIO, &on) == 0;
#else
    bool ok = fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
#ifdef SO_NOSIGPIPE
    int on = 1;
    ok = ok && setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) == 0;
#endif
#endif
    if (ok && (!connect(fd, (struct sockaddr *)&net.address, sizeof net.address) || retryable())) return fd;
    net_close(fd);
    return BAD_SOCKET;
}

static int check_connect(Sock fd) {
#ifdef _WIN32
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(fd, &writable);
    FD_SET(fd, &failed);
    struct timeval zero = {0};
    int ready = select(0, NULL, &writable, &failed, &zero);
    int size = sizeof(int);
#else
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    int ready = poll(&p, 1, 0);
    socklen_t size = sizeof(int);
#endif
    if (ready <= 0) return ready == 0 || retryable() ? 0 : -1;
    int error = 0;
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&error, &size) == 0 && !error ? 1 : -1;
}

static bool step(Session *s, Sock fd, uint64_t now, CoopNetEvent *local) {
    if (s->phase != ONLINE && now >= s->deadline) return false;
    if (s->phase == CONNECTING) {
        int status = check_connect(fd);
        if (status <= 0) return status == 0;
        s->phase = HELLO;
    }
    if (s->phase == ONLINE && now - s->last_rx >= SILENT_MS) return false;
    if (s->phase == ONLINE && !s->pending && now >= s->next_ping) {
        memcpy(s->out, "PING\n", 5);
        s->sent = 0;
        s->pending = 5;
        s->next_ping = now + PING_MS;
        s->tx_deadline = now + TIMEOUT_MS;
    }
    if (s->phase == ONLINE && !s->pending && s->world_enabled && s->host == s->self && now >= s->next_world) {
        pthread_mutex_lock(&world.lock);
        CoopWorld sample = world.out;
        pthread_mutex_unlock(&world.lock);
        s->next_world = now + WORLD_MS;
        if (sample.received_ms && now - sample.received_ms <= STALE_MS) {
            const char *fmt = "WORLD %.9g %d %d %.9g %d\n";
#ifdef _WIN32
            int n = _snprintf_l(s->out, sizeof s->out, fmt, s->numeric, sample.time, sample.weather,
                               sample.climate, sample.moon_timer, sample.moon);
#else
            int n = snprintf(s->out, sizeof s->out, fmt, sample.time, sample.weather,
                             sample.climate, sample.moon_timer, sample.moon);
#endif
            if (n <= 0 || n > LINE_MAX_BYTES) return false;
            s->sent = 0;
            s->pending = (unsigned)n;
            s->tx_deadline = now + TIMEOUT_MS;
        }
    }
    if (s->present && now - s->last_pose >= STALE_MS) leave(s, now);
    const bool fresh = local->received_ms && now - local->received_ms <= STALE_MS;
    const bool keep = !fresh && s->held_ms && now - s->last_send >= KEEP_MS && now - s->held_ms <= HOLD_MS;
    CoopNetEvent *ev = fresh ? local : &s->held;
    if (s->phase == ONLINE && !s->pending && now >= s->next_tx && (fresh || keep) && valid_pose(ev->m)) {
        const float *m = ev->m;
        const char *fmt = "MTX %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %d";
#define POSE_ARGS m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], (int)ev->anim
#ifdef _WIN32
        int len = _snprintf_l(s->out, sizeof s->out, fmt, s->numeric, POSE_ARGS);
#else
        int len = snprintf(s->out, sizeof s->out, fmt, POSE_ARGS);
#endif
#undef POSE_ARGS
        if (len <= 0 || len >= LINE_MAX_BYTES) return false;
        unsigned layers = s->action ? COOP_CLIP_LAYERS : ev->clips[0].name[0] ? 1 : 0;
        for (unsigned i = 0; i < layers; i++) {
            const CoopClip *clip = &ev->clips[i];
            const char *name = clip->name[0] ? clip->name : "-";
            double phase = clip->name[0] ? clip->frame : 0;
#ifdef _WIN32
            int n = _snprintf_l(s->out + len, sizeof s->out - len, " %s %.9g", s->numeric, name, phase);
#else
            int n = snprintf(s->out + len, sizeof s->out - len, " %s %.9g", name, phase);
#endif
            if (n <= 0 || n > LINE_MAX_BYTES - 12 - len) return false;
            len += n;
        }
        if (s->action) {
            memcpy(s->out, "ACT", 3);
            for (unsigned i = 0; i < COOP_GEAR_SLOTS; i++) {
                CoopGear *g = &ev->gear[i];
                g->name[COOP_GEAR_NAME - 1] = 0;
                const float *r = g->m;
                if (!gear_name(g->name) || !gear_pose(r)) {
                    s->out[len++] = ' ';
                    s->out[len++] = '-';
                    continue;
                }
                const char *fmt_gear = " %s %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g";
#define SAMPLE_ARGS g->name, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]
#ifdef _WIN32
                int n = _snprintf_l(s->out + len, sizeof s->out - len, fmt_gear, s->numeric, SAMPLE_ARGS);
#else
                int n = snprintf(s->out + len, sizeof s->out - len, fmt_gear, SAMPLE_ARGS);
#endif
#undef SAMPLE_ARGS
                if (n <= 0 || n > ACTION_MAX_BYTES - 24 - len) return false;
                len += n;
                if (!gear_bone(g->bone) || !gear_pose(g->grip)) continue;
                const float *p = g->grip;
                const char *fmt_grip = " B%u %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g";
#define GRIP_ARGS g->bone, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]
#ifdef _WIN32
                n = _snprintf_l(s->out + len, sizeof s->out - len, fmt_grip, s->numeric, GRIP_ARGS);
#else
                n = snprintf(s->out + len, sizeof s->out - len, fmt_grip, GRIP_ARGS);
#endif
#undef GRIP_ARGS
                if (n <= 0 || n > ACTION_MAX_BYTES - 24 - len) return false;
                len += n;
            }
        }
        s->out[len++] = '\n';
        s->sent = 0;
        s->pending = (unsigned)len;
        s->next_tx = now + (s->action || ev->clips[0].name[0]
                            ? POSE_MS / 2 : POSE_MS);
        atomic_fetch_add(&net.sent, 1);
        s->tx_deadline = now + TIMEOUT_MS;
        if (fresh) s->held = *local, s->held_ms = local->received_ms;
        s->last_send = now;
        local->received_ms = 0;
    }
    if (s->phase == ONLINE && !s->pending && now >= s->next_gear) {
        bool changed;
        int len = gear_line(s, &changed);
        if (len < 0 || len > LINE_MAX_BYTES + 1) return false;
        s->next_gear = now + (changed ? 2 * POSE_MS : 3 * POSE_MS);  // leave headroom under the relay's rate limit
        if (len) {
            s->sent = 0;
            s->pending = (unsigned)len;
            s->tx_deadline = now + TIMEOUT_MS;
        }
    }
    if (s->pending) {
        if (s->phase == ONLINE && now >= s->tx_deadline) return false;
        int sent = send(fd, s->out + s->sent, s->pending - s->sent, SEND_FLAGS);
        if (sent > 0) {
            s->sent += (unsigned)sent;
            if (s->sent == s->pending) s->pending = 0;
        } else if (!sent || !retryable()) return false;
    }
    char buf[2048];
    int len = recv(fd, buf, sizeof buf, 0);
    if (len <= 0) return len < 0 && retryable();
    for (int i = 0; i < len; i++) {
        unsigned char ch = buf[i];
        if (ch == '\n') {
            s->line[s->used] = 0;
            s->used = 0;
            if (!record(s, now)) return false;
            s->last_rx = now;
        } else {
            unsigned limit = s->action && s->used >= 4 && !memcmp(s->line, "ACT ", 4)
                ? ACTION_MAX_BYTES : LINE_MAX_BYTES;
            if (s->used == limit || (!(ch >= 32 && ch <= 126) &&
                ch != '\t' && ch != '\v' && ch != '\f' && ch != '\r')) return false;
            s->line[s->used++] = (char)ch;
        }
    }
    return true;
}

static void *worker(void *unused) {
    (void)unused;
#ifdef _WIN32
    _locale_t numeric = _create_locale(LC_NUMERIC, "C");
#else
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
#endif
    if (!numeric) { fprintf(stderr, "[coop] cannot initialize wire number locale\n"); return NULL; }
#ifndef _WIN32
    uselocale(numeric);
#endif
    unsigned backoff = 250;
    uint64_t retry_at = 0;
    Sock fd = BAD_SOCKET;
    Session session = {0};
    CoopNetEvent local = {0};
    while (atomic_load(&net.running)) {
        uint64_t now = now_ms();
        for (unsigned i = 0; i < QUEUE_SIZE && dequeue(&net.tx, &local); i++) {}
        if (fd == BAD_SOCKET && now >= retry_at) {
            fd = open_socket();
            session = (Session){.deadline = now + TIMEOUT_MS
#ifdef _WIN32
                                , .numeric = numeric
#endif
            };
            retry_at = now + backoff;
            if (backoff < 4000) backoff *= 2;
        }
        if (fd != BAD_SOCKET && !step(&session, fd, now, &local)) {
            if (session.phase == ONLINE) fprintf(stderr, "[coop] Connection lost; reconnecting\n");
            atomic_store(&net.connected, false);
            world_role(false, false);
            leave(&session, now);
            net_close(fd);
            fd = BAD_SOCKET;
            if (coop_net_error()) break;
            retry_at = now + backoff;
            local.received_ms = 0;
        } else if (session.phase == ONLINE && fd != BAD_SOCKET) backoff = 250;
#ifdef _WIN32
        Sleep(10);
#else
        nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
#endif
    }
    if (fd != BAD_SOCKET) net_close(fd);
    world_role(false, false);
    atomic_store(&net.connected, false);
#ifdef _WIN32
    _free_locale(numeric);
#else
    uselocale(LC_GLOBAL_LOCALE);
    freelocale(numeric);
#endif
    return NULL;
}

bool coop_net_start(const char *build_id) {
    const char *endpoint = getenv("SAVAGEWIND_COOP_ENDPOINT");
    if (!endpoint || !*endpoint) return false;
    pthread_mutex_lock(&net.lifecycle);
    bool ok = atomic_load(&net.running);
    if (ok) goto done;
    atomic_store(&net.rejection, 0);
    if (!build_id || strspn(build_id, "0123456789abcdef") < 16) { refuse(INCOMPATIBLE); goto done; }
    memcpy(net.build, build_id, 16);
#ifdef _WIN32
    // The Windows narrow environment is not necessarily UTF-8.
    wchar_t wide[sizeof net.password];
    DWORD n = GetEnvironmentVariableW(L"SAVAGEWIND_COOP_PASSWORD", wide, sizeof wide / sizeof *wide);
    if (!n || n >= sizeof wide / sizeof *wide ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, net.password, sizeof net.password, NULL, NULL)) {
#else
    const char *password = getenv("SAVAGEWIND_COOP_PASSWORD");
    if (!password || !*password || strlen(password) >= sizeof net.password) {
#endif
        fprintf(stderr, "[coop] networking needs SAVAGEWIND_COOP_PASSWORD (1..1024 UTF-8 bytes)\n");
        goto done;
    }
#ifndef _WIN32
    strcpy(net.password, password);
#endif
    char host[16];
    size_t size = strcspn(endpoint, ":");
    if (!size || size >= sizeof host || endpoint[size] != ':' || !digits(endpoint + size + 1)) goto bad_endpoint;
    unsigned long port = strtoul(endpoint + size + 1, NULL, 10);
    memcpy(host, endpoint, size);
    host[size] = 0;
    net.address = (struct sockaddr_in){.sin_family = AF_INET};
    if (port < 1 || port > 65535 || inet_pton(AF_INET, host, &net.address.sin_addr) != 1) goto bad_endpoint;
    net.address.sin_port = htons((uint16_t)port);
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) goto bad_worker;
#endif
    atomic_store(&net.tx.head, 0);
    atomic_store(&net.tx.tail, 0);
    atomic_store(&net.rx.head, 0);
    atomic_store(&net.rx.tail, 0);
    atomic_store(&net.sent, 0);
    atomic_store(&net.received, 0);
    gear_reset(true);
    world_role(false, false);
    atomic_store(&net.running, true);
    if (!pthread_create(&net.thread, NULL, worker, NULL)) { ok = true; goto done; }
    atomic_store(&net.running, false);
#ifdef _WIN32
    WSACleanup();
bad_worker:
#endif
    fprintf(stderr, "[coop] cannot start network worker\n");
    goto done;
bad_endpoint:
    fprintf(stderr, "[coop] invalid SAVAGEWIND_COOP_ENDPOINT; use numeric IPv4:port\n");
done:
    if (!ok) memset(net.password, 0, sizeof net.password);
    pthread_mutex_unlock(&net.lifecycle);
    return ok;
}

void coop_net_stop(void) {
    pthread_mutex_lock(&net.lifecycle);
    if (atomic_exchange(&net.running, false)) {
        pthread_join(net.thread, NULL);
#ifdef _WIN32
        WSACleanup();
#endif
        memset(net.password, 0, sizeof net.password);
    }
    pthread_mutex_unlock(&net.lifecycle);
}
