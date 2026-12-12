#pragma once
#include <stdbool.h>
#include <stdint.h>

// Lifecycle on the host thread, with the game-side caller quiescent at start.
// No endpoint means no worker. A successful start does not imply authentication.
bool coop_net_start(const char *build_id);
void coop_net_stop(void);
bool coop_net_connected(void);
const char *coop_net_error(void);  // permanent refusal, or NULL

// Values in the optional v5 MTX field. Keep unknown/legacy values out of the playback table.
typedef enum {
    COOP_ANIM_NONE = 0, COOP_ANIM_IDLE = 101, COOP_ANIM_WALK, COOP_ANIM_RUN, COOP_ANIM_SPRINT,
    COOP_ANIM_JUMP, COOP_ANIM_FALL, COOP_ANIM_CLIMB, COOP_ANIM_CLIMB_WAIT, COOP_ANIM_SWIM,
    COOP_ANIM_SWIM_WAIT, COOP_ANIM_GLIDE,
} CoopAnim;

typedef struct {
    char name[64];       // a locally generated CoopClip sequence, or empty
    float frame;
} CoopClip;

enum { COOP_CLIP_LAYERS = 3 };

// Worn weapons (WPN records): the Weapon_* actors on a Link, each with its pose in that Link's frame (row-major
// 3x4, |translation| <= COOP_GEAR_REACH m), so a ghost carries them on its back or in its hand. Name "" = empty.
enum { COOP_GEAR_SLOTS = 10, COOP_GEAR_NAME = 24 };  // (10: worn gear, the glider and ability effects; one digit on the wire)
#define COOP_GEAR_REACH 16.0f  // (a thrown weapon flies ~12 m/s: at 4 m its copy vanished mid-flight)
typedef struct {
    char name[COOP_GEAR_NAME];
    float m[12];
    unsigned bone;      // ACT only, 0 = use the actor-relative pose above
    float grip[12];      // weapon relative to that bone
} CoopGear;

typedef struct {
    enum { COOP_NET_JOIN, COOP_NET_POSE, COOP_NET_LEFT } type;
    uint32_t id;
    uint64_t received_ms; // local monotonic time, not a wire timestamp
    CoopAnim anim;
    CoopClip clips[COOP_CLIP_LAYERS];
    bool has_gear;       // synchronized ACT gear, not the legacy WPN stream
    CoopGear gear[COOP_GEAR_SLOTS];
    float m[12];         // POSE only, row-major 3x4
} CoopNetEvent;

typedef struct {
    uint64_t received_ms;
    float time, moon_timer;        // time: 0..360; timer: -1 if unavailable
    int weather, climate, moon;   // -1: unavailable
} CoopWorld;

// Game-thread snapshot exchange. Returns false when sync is disabled or not connected.
bool coop_net_world(CoopWorld *world, bool *host);
void coop_net_publish_world(const CoopWorld *world);

// One game-thread caller. These never wait; push drops on overflow. Drain pop
// to the newest pose, applying JOIN and LEFT in order. JOIN means first valid pose.
bool coop_net_push(const float m[12], CoopAnim anim, const CoopClip clips[COOP_CLIP_LAYERS]);
bool coop_net_pop(CoopNetEvent *event);
// MTX records handed to the socket / valid remote poses queued, since start (diagnostics).
void coop_net_counts(unsigned *sent, unsigned *received);

// Game thread: our current gear (sent by the worker, changed slots first). Copies under a short lock.
void coop_net_set_gear(const CoopGear gear[COOP_GEAR_SLOTS]);
// The current remote peer's gear; returns its id, 0 when none (cleared when it leaves).
uint32_t coop_net_peer_gear(CoopGear gear[COOP_GEAR_SLOTS]);
