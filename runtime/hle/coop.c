// Co-op ghost. SAVAGEWIND_COOP_TEST=local: local proof of the pose and actor ABI, no transport. With networking
// (runtime/coop_net.c) the first remote peer's pose drives one ghost actor. SAVAGEWIND_COOP_ACTOR=<name> picks the
// actor (local default: a stock NPC; network default: CoopPlayer, which tools/coop_ghost_assets.py builds into a
// SAVAGEWIND_ROMFS_OVERLAY folder, with its hair and clothes as separate actors CoopPlayer<piece>).
#include "coop.h"
#include "coop_net.h"
#include "control_mem.h"
#include "framepace.h"
#include "gamelib.h"
#include "game_sites.h"
#include "hle.h"

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>

static char test_actor[32] = "Npc_Kakariko003";  // (or SAVAGEWIND_COOP_ACTOR)

typedef struct {
    uint64_t unit;
    uint8_t failed;
    uint8_t pad[7];
} Handle;

typedef struct {
    uint64_t vtable, proc;
    uint16_t count, used;
    uint8_t data[0xc0];
} Params;

_Static_assert(sizeof(Handle) == 0x10, "BaseProcHandle ABI");
_Static_assert(sizeof(Params) == 0xd8 && offsetof(Params, data) == 0x14, "InstParamPack ABI");

// Keep every argument the asynchronous create might reference until guest teardown.
static struct {
    Handle handle;
    Params params;
    char name[sizeof test_actor], key[3];
} *scratch;

enum Phase { WAIT_LINK, PENDING, WOKEN, FINISHED };
static struct {
    enum Phase phase;
    bool calling;
    uint32_t thread;
    uint64_t link, creator, actor, deadline, since, since_frame;
    unsigned stable, samples;
    float origin[3], target[3];
} local;

enum { SAMPLES = 8, DELAY_MS = 120, MIN_GAP_MS = 25, STALE_MS = 2000, RANGE_M = 120, MAX_SPAWNS = 8, LOG_EVERY = 6 };
enum Ghost { GHOST_NONE, GHOST_PENDING, GHOST_ALIVE };
// The ghost's worn pieces (tools/coop_ghost_assets.py PIECES): optional actors placed and animated with it.
enum { PIECES = 3 };
static const char *const piece_names[PIECES] = {"Hair", "Upper", "Lower"};
static const char *const sequences[] = {
    "Wait", "CoopWalk", "CoopRun", "CoopSprint", "CoopJump", "CoopFall", "CoopClimb", "CoopClimbWait",
    "CoopSwim", "CoopSwimWait", "CoopGlide",
};
_Static_assert(sizeof sequences / sizeof *sequences == COOP_ANIM_GLIDE - COOP_ANIM_IDLE + 1, "locomotion table");
static struct { uint64_t vtable, data; char name[64]; } *as_name;
static float *bone_result;
// The AS hook can run on a different guest thread. Publish the actor and its state together.
static _Atomic uint64_t observed_as;
static bool anim_bridge;
static struct {
    float x, z, speed;
    double ms;
    CoopAnim last;
    char last_clip[COOP_CLIP_LAYERS][64];
} gait;
static struct {
    uint32_t peer;
    unsigned n, spawns, updates;
    double last_ms;  // newest pose, game-thread receive time
    struct { double ms; CoopNetEvent sample; } ring[SAMPLES];  // oldest first
    enum Ghost state;
    char playing[COOP_CLIP_LAYERS + 1][64];  // (+1: bank 1 track 1, the upper layer)
    float frame[COOP_CLIP_LAYERS + 1];       // (the last frame asked of each, to see an equip clip start over)
    bool gone, recycle, wrote;
    uint64_t link, creator, actor, deadline;
    struct { uint64_t actor; char playing[COOP_CLIP_LAYERS + 1][64]; float frame[COOP_CLIP_LAYERS + 1]; bool off; } piece[PIECES];
    unsigned pending;  // 1 + the piece whose creation is pending, 0 none
    uint64_t piece_deadline;
    float put[12], err_max, link_at_spawn[3];
    // written heading; its largest per-update change (degrees) and turn rate (degrees/s) since the last TRACK
    float yaw, yaw_step_max, yaw_rate_max;
    double yaw_ms;
    unsigned yaw_steps, yaw_still;  // per-update changes counted / below 0.01 degree, since the last TRACK
} ghost;

// Worn weapons, ours (by slot) and the ghost's: see scan_gear / carry_gear.
static struct {
    uint64_t actor[COOP_GEAR_SLOTS];
    char name[COOP_GEAR_SLOTS][COOP_GEAR_NAME];
    float logged[COOP_GEAR_SLOTS][3];  // relative position last logged (a move of 30 cm is logged: drawn/sheathed)
} worn;
static struct {
    struct { uint64_t actor, woke; char name[COOP_GEAR_NAME]; unsigned bone, strays; bool off, nobind, loose; float put[12]; } slot[COOP_GEAR_SLOTS];
    unsigned pending;  // 1 + the slot whose creation is pending, 0 none
    uint64_t deadline;
} carried;
// Grip check (hand-held gear), logged every GRIP_EVERY updates: weapon origin vs the ghost's bind joint x grip
// (0 when the game placed it on the joint this frame) and vs its wrist; the same wrist distance for our own Link.
enum { GRIP_EVERY = 60 };
enum { GS_JOINT, GS_HAND, GS_TX_HAND, GS_BACK, GS_VS_REAL, GS_KINDS };
static uint64_t bind_info[COOP_GEAR_SLOTS];  // guest ModelBindInfo per slot (allocated once, never freed)
static struct { float max[GS_KINDS], sum[GS_KINDS]; unsigned n[GS_KINDS]; } grip_stats;
static void grip_stat(int k, float v) {
    if (!isfinite(v)) return;
    if (v > grip_stats.max[k]) grip_stats.max[k] = v;
    grip_stats.sum[k] += v;
    grip_stats.n[k]++;
}

int g_coop_local;  // 1: local test, 2: network ghost (patches.py _vfr_ratio calls rt_coop_update while set)

static void fx_forget(void), fx_drop(void);

RT_ON_RESET(coop_reset) {
    g_coop_local = 0;
    fx_drop();
    scratch = NULL;
    as_name = NULL;
    bone_result = NULL;
    anim_bridge = false;
    atomic_store(&observed_as, 0);
    memset(&gait, 0, sizeof gait);
    memset(&local, 0, sizeof local);
    memset(&ghost, 0, sizeof ghost);
    memset(&worn, 0, sizeof worn);
    memset(&carried, 0, sizeof carried);
    memset(&grip_stats, 0, sizeof grip_stats);
    memset(bind_info, 0, sizeof bind_info);
}

void coop_start(bool net) {
    const char *mode = getenv("SAVAGEWIND_COOP_TEST");
    bool test = mode && !strcmp(mode, "local");
    if (!test && !net) return;
    if (!test) memcpy(test_actor, "CoopPlayer", sizeof "CoopPlayer");
    const char *actor = getenv("SAVAGEWIND_COOP_ACTOR");
    if (actor && *actor) {
        size_t n = strspn(actor, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
        if (actor[n] || n >= sizeof test_actor) {
            LOG("[coop] FAIL SAVAGEWIND_COOP_ACTOR: up to %zu letters, digits or _\n", sizeof test_actor - 1);
            return;
        }
        memcpy(test_actor, actor, n + 1);
    }
    if (strcmp(gamelib_tables()->version, "1.9.0") || !g_site.coop_actor_creator || !g_site.coop_heap_mgr ||
        !dispatch_lookup(g_site.coop_get_heap) || !dispatch_lookup(g_site.coop_request_actor) ||
        !dispatch_lookup(g_site.coop_release_wake) || !dispatch_lookup(g_site.coop_delete_actor)) {
        LOG("[coop] FAIL bridge sites unavailable for this game library\n");
        return;
    }
    anim_bridge = !test && g_site.coop_string_vtable_slot && dispatch_lookup(g_site.coop_play_as);
    g_coop_local = test ? 1 : 2;
    if (!test) LOG("[coop] NET ghost actor %s\n", test_actor);
}

static bool ptr(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI && !(a & 7); }

static uint64_t read_ptr(uint64_t addr) {
    uint64_t a;
    return control_mem_peek(addr, &a, sizeof a) && ptr(a) ? a : 0;
}

static uint64_t player(void) {
    uint64_t info = read_ptr(g_site.player_info);
    return info ? read_ptr(info + 0x60) : 0;
}

static CoopAnim classify_as(const char *name) {
    if (!strcmp(name, "ParashawlGlide") || !strcmp(name, "SurfingOnPara")) return COOP_ANIM_GLIDE;
    if (!strcmp(name, "ClimbWait") || !strcmp(name, "LadderWait")) return COOP_ANIM_CLIMB_WAIT;
    if (!strncmp(name, "ClimbMove", 9) || !strncmp(name, "ClimbJump", 9) || !strncmp(name, "WallDash", 8) ||
        !strcmp(name, "ClimbSlip") || !strncmp(name, "LadderMove", 10)) return COOP_ANIM_CLIMB;
    if (!strcmp(name, "SwimWait")) return COOP_ANIM_SWIM_WAIT;
    if (!strncmp(name, "SwimMove", 8) || !strcmp(name, "SwimAtnMove") || !strcmp(name, "SwimDash")) return COOP_ANIM_SWIM;
    if (!strcmp(name, "Fall") || !strcmp(name, "SurfingOnFall")) return COOP_ANIM_FALL;
    if (!strcmp(name, "Jump") || !strcmp(name, "BackJump")) return COOP_ANIM_JUMP;
    return COOP_ANIM_NONE;  // Ground movement uses a blended sequence; derive its gait from Link's speed.
}

void rt_coop_observe_as(Cpu *c) {
    if ((uint32_t)c->x[2] != 0 && (uint32_t)c->x[2] != UINT32_MAX) return;
    uint64_t link = player();
    if (!link || !c->x[0] || read_ptr(link + 0x560) != c->x[0]) return;
    uint64_t text = 0;
    char name[48];
    if (!control_mem_peek(c->x[1] + 8, &text, sizeof text) || !text ||
        !control_mem_peek(text, name, sizeof name) || !memchr(name, 0, sizeof name)) return;
    uint64_t state = (link << 8) | (unsigned)classify_as(name);
    atomic_store_explicit(&observed_as, state, memory_order_relaxed);
}

static bool actor_calc(uint64_t a) {
    uint8_t state;
    return ptr(a) && control_mem_peek(a + 0x64, &state, sizeof state) && state == 1;
}

static bool listed(uint64_t creator, uint64_t actor) {
    uint64_t sentinel = creator + 0x38;
    uint32_t meta[2]; // node count and offset inside an actor
    if (!creator || !control_mem_peek(sentinel + 0x10, meta, sizeof meta) || meta[0] > 20000 ||
        meta[1] > 0x2000 || (meta[1] & 7)) return false;
    uint64_t node = read_ptr(sentinel + 8);
    for (unsigned i = 0; i < meta[0] && node && node != sentinel; i++, node = read_ptr(node + 8))
        if (node == actor + meta[1]) return true;
    return false;
}

static float distance(const float a[3], const float b[3]) {
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x*x + y*y + z*z);
}

static bool pose(uint64_t a, float m[12]) {
    if (!ptr(a) || !control_mem_peek(a + 0x398, m, 12 * sizeof *m)) return false;
    for (int i = 0; i < 12; i++)
        if (!isfinite(m[i])) return false;
    return true;
}

static void fail(const char *why) {
    LOG("[coop] FAIL %s\n", why);
    local.phase = FINISHED;
}

static bool call(Cpu *c, const char *name, uint64_t fn, const uint64_t *args, size_t n, uint64_t *result) {
    if (local.calling || c != kernel_current_cpu() || !c->sp || (c->sp & 15) || !dispatch_lookup(fn)) {
        fail("unsafe guest call context");
        return false;
    }
    Cpu saved;
    memcpy(&saved, c, sizeof saved);
    uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr(), frame = framepace_game_frame();
    local.calling = true;
    memcpy(c->x, args, n * sizeof *args);
    if (fn == g_site.coop_play_as) c->v[0] = c->v[1] = 0; // AS blend offsets in s0/s1
    guest_call(c, fn);
    uint64_t ret = c->x[0];
    bool stack_ok = c->sp == saved.sp;
    memcpy(c, &saved, sizeof saved);
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);
    local.calling = false;
    if (!stack_ok || memcmp(c, &saved, sizeof saved)) {
        fail("guest call did not preserve the CPU/stack");
        return false;
    }
    if (framepace_game_frame() != frame) {
        fail("VFR updated during guest call");
        return false;
    }
    *result = ret;
    if (name) LOG("[coop] CALL %s cpu=preserved\n", name);
    return true;
}

// An optional actor's failure is logged instead of ending the co-op test.
static void fail_or_log(bool optional, const char *why) {
    if (optional) LOG("[coop] PIECE FAIL %s\n", why);
    else fail(why);
}

// Asks for actor name at target. A fresh scratch per request: the game may still reference an abandoned one.
static bool request(Cpu *c, uint64_t creator, uint64_t mgr, const float target[3], const char *name, bool optional) {
    uint64_t heap, accepted;
    if (!call(c, "getHeap", g_site.coop_get_heap, &mgr, 1, &heap)) return false;
    if (!ptr(heap)) { fail("invalid creation heap"); return false; }
    scratch = hle_alloc(sizeof *scratch);
    snprintf(scratch->name, sizeof scratch->name, "%s", name);
    memcpy(scratch->key, "@P", sizeof scratch->key);
    uint64_t key = (uintptr_t)scratch->key;
    scratch->params.count = 1;
    scratch->params.used = sizeof key + 1 + 3 * sizeof *target;
    memcpy(scratch->params.data, &key, sizeof key);
    scratch->params.data[sizeof key] = 4; // Vec3
    memcpy(scratch->params.data + sizeof key + 1, target, 3 * sizeof *target);
    const uint64_t args[] = {creator, (uintptr_t)scratch->name, heap, (uintptr_t)&scratch->handle,
                             (uintptr_t)&scratch->params, 0, 1};
    if (!call(c, "requestCreateActor", g_site.coop_request_actor, args, 7, &accepted)) return false;
    if (!(uint8_t)accepted) { fail_or_log(optional, "actor request rejected"); return false; }
    return true;
}

// The pending request: -1 failed (logged), 0 still pending, 1 woken (*actor).
static int wake(Cpu *c, uint64_t frame, uint64_t *actor, bool optional) {
    uint64_t unit = read_ptr((uintptr_t)&scratch->handle.unit);
    uint32_t state = 0;
    if (scratch->handle.failed || (unit && control_mem_peek(unit, &state, sizeof state) && (state == 3 || state == 5))) {
        fail_or_log(optional, "asynchronous actor creation failed");
        return -1;
    }
    if (state != 2) return 0;
    uint64_t ready = read_ptr(unit + 0x10), handle = (uintptr_t)&scratch->handle;
    LOG("[coop] HANDLE ready update=%llu\n", (unsigned long long)frame);
    if (!ready) { fail_or_log(optional, "ready handle has no actor"); return -1; }
    if (!call(c, "releaseAndWakeProc", g_site.coop_release_wake, &handle, 1, actor)) return -1;
    if (*actor != ready || scratch->handle.unit) { fail("wake did not release the expected actor"); return -1; }
    return 1;
}

static void spawn_local(Cpu *c, uint64_t creator, uint64_t mgr, const float xyz[3], uint64_t frame) {
    memcpy(local.origin, xyz, sizeof local.origin);
    memcpy(local.target, xyz, sizeof local.target);
    local.target[0] += 3.0f;
    if (!request(c, creator, mgr, local.target, test_actor, false)) return;
    local.creator = creator;
    local.phase = PENDING;
    local.deadline = frame + 600;
    LOG("[coop] SPAWN update=%llu %s link=(%.3f,%.3f,%.3f) target=(%.3f,%.3f,%.3f)\n",
        (unsigned long long)frame, test_actor, xyz[0], xyz[1], xyz[2], local.target[0], local.target[1], local.target[2]);
}

static bool is_named(uint64_t a, uint64_t link, const char *want) {
    char name[sizeof test_actor];
    size_t name_n = strlen(want) + 1;
    return name_n <= sizeof name && a != link && actor_calc(a) && control_mem_peek(a + 0x1c, name, name_n) &&
           !memcmp(name, want, name_n);
}

static bool is_actor(uint64_t a, uint64_t link) { return is_named(a, link, test_actor); }

static const char *piece_name(int i) {
    static char names[PIECES][sizeof test_actor];
    snprintf(names[i], sizeof names[i], "%s%s", test_actor, piece_names[i]);
    return names[i];
}

static double now_ms(void) { return plat_now_ns() / 1.0e6; }

static CoopAnim local_anim(uint64_t link, const float m[12]) {
    if (!anim_bridge) return COOP_ANIM_NONE;
    double now = now_ms(), dt = now - gait.ms;
    if (!gait.ms || dt >= 300) {
        gait.x = m[3]; gait.z = m[11]; gait.ms = now; gait.speed = 0;
    } else if (dt >= 80) {
        gait.speed = hypotf(m[3] - gait.x, m[11] - gait.z) * (float)(1000 / dt);
        gait.x = m[3]; gait.z = m[11]; gait.ms = now;
    }
    uint64_t observed = atomic_load_explicit(&observed_as, memory_order_relaxed);
    CoopAnim anim = observed >> 8 == link ? (CoopAnim)(observed & 0xff) : COOP_ANIM_NONE;
    if (!anim) {
        // A discontinuity (e.g. teleport) isn't a sprint.
        if (gait.speed < 0.30f || gait.speed > 20.0f) anim = COOP_ANIM_IDLE;
        else if (gait.speed < 2.8f) anim = COOP_ANIM_WALK;
        else if (gait.speed < 6.5f) anim = COOP_ANIM_RUN;
        else anim = COOP_ANIM_SPRINT;
    }
    if (anim != gait.last) {
        LOG("[coop] ANIM TX state=%d %s speed=%.2f\n", anim, sequences[anim - COOP_ANIM_IDLE], gait.speed);
        gait.last = anim;
    }
    return anim;
}

// BOTW 1.9.0: body/upper graphs in banks 0/1 and equip in bank 2. Bow aim/fire override upper track 1.
typedef struct { uint32_t n, pad; uint64_t data; } AsTable;
typedef struct { uint8_t child, frame, blend, flags; float weight, blend_factor; } AsCell;
typedef struct { uint32_t flags; float current, previous, rate, first, end; } AsFrame;
_Static_assert(sizeof(AsTable) == 16 && sizeof(AsCell) == 12 && sizeof(AsFrame) == 24, "AS ABI");

static uint64_t as_track(uint64_t as, unsigned bank, unsigned track) {
    uint32_t count;
    uint64_t banks = as ? read_ptr(as + 0xc0) : 0;
    if (!banks || !control_mem_peek(as + 0xb8, &count, sizeof count) || bank >= count) return 0;
    banks += 0x50 * bank;
    if (!control_mem_peek(banks + 0x20, &count, sizeof count) || track >= count) return 0;
    uint64_t tracks = read_ptr(banks + 0x28);
    return tracks ? tracks + 0x98 * track : 0;
}

static bool as_sequence(uint64_t track, char *name, size_t size) {
    uint64_t owner = track ? read_ptr(track) : 0, text;
    // AS names can point into the packed string table, not an aligned object.
    return owner && control_mem_peek(owner + 0x10, &text, sizeof text) &&
        control_mem_peek(text, name, size) && memchr(name, 0, size);
}

static bool as_tables(uint64_t track, AsTable table[3]) {
    uint64_t owner = track ? read_ptr(track) : 0;
    uint64_t ctx = owner ? read_ptr(owner + 0xd0) : 0;
    return ctx && control_mem_peek(ctx, table, 3 * sizeof *table) &&
        table[0].n <= 255 && table[1].n <= 255 && table[2].n <= 512 &&
        ptr(table[0].data) && ptr(table[1].data) && ptr(table[2].data);
}

static uint64_t as_frame(const AsTable table[3], const AsCell *cell) {
    return (cell->flags & 9) == 9 && cell->frame < table[1].n ? table[1].data + 32 * cell->frame : 0;
}

// The player sequences the ghost has (tools/coop_ghost_assets.py MIRRORED_PREFIXES / MIRRORED_NAMES): weapon
// actions, throws, rolls, crouching, damage, shield surfing, paraglider, climbing, swimming, sliding, ladders.
static bool mirrored_sequence(const char *seq) {
    static const char *const prefixes[] = {
        "Cut", "Guard", "Bow", "WeaponEquip", "ItemEquip", "WeaponThrow", "Squat", "Damage", "LandDamage", "Surfing",
        "ParaEquip", "ParashawlGlide", "Climb", "Swim", "Slide", "SlippingDown", "Wall", "Ladder", "StaminaOut", "Step",
        "BackJump",
    };
    static const char *const names[] = {
        "Wait", "Move", "Turn", "Jump", "Fall", "Land", "MoveAttention", "WaitAttention", "TurnAttention",
        "MoveUpper", "WaitUpper", "MoveAttentionUpper", "WaitAttentionUpper", "MoveUnsteadyUpper",
        "FrontRoll", "Brake", "WaitUnsteady", "WaitDamage", "JumpStagger",
    };
    for (unsigned i = 0; i < sizeof prefixes / sizeof *prefixes; i++)
        if (!strncmp(seq, prefixes[i], strlen(prefixes[i]))) return true;
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(seq, names[i])) return true;
    return false;
}

static CoopClip leaf_clip(uint64_t track, const char *seq) {
    CoopClip clip = {0};
    AsTable table[3];
    uint8_t map[512];
    AsCell cells[255];
    if (!as_tables(track, table) || !control_mem_peek(table[2].data, map, table[2].n) ||
        !control_mem_peek(table[0].data, cells, table[0].n * sizeof *cells)) return clip;
    // shortcut: the strongest evaluated skeletal leaf, stream joint poses for exact multi-clip blends and IK.
    float weight = 0;
    for (unsigned i = 0; i < table[2].n; i++) {
        if (map[i] >= table[0].n) continue;
        const AsCell *cell = &cells[map[i]];
        if (!(cell->weight > weight && cell->weight <= 1.001f)) continue;
        uint64_t addr = as_frame(table, cell);
        AsFrame frame;
        if (!addr || !control_mem_peek(addr, &frame, sizeof frame) || !(frame.current >= 0 && frame.current <= 10000))
            continue;
        snprintf(clip.name, sizeof clip.name, "CoopClip_%s_%u", seq, i);
        clip.frame = frame.current;
        weight = cell->weight;
    }
    return clip;
}

// Animation and grip diagnostics (ASDIAG, GRIPMAT) only with SAVAGEWIND_COOP_DIAG set.
static bool coop_diag(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_COOP_DIAG") != NULL;
    return on;
}

static CoopClip local_clip(uint64_t track) {
    char seq[32];
    if (!as_sequence(track, seq, sizeof seq) || !mirrored_sequence(seq)) return (CoopClip){0};
    return leaf_clip(track, seq);
}

// The equip bank (2) drops its sequence name when WeaponEquipOn/Off ends but keeps evaluating that clip's last
// frame, which poses the arms and the weapon joints for as long as the weapon stays drawn (or sheathed). The ghost's
// own copy of the clip would end there, so the last named clip is sent on at the frame the bank holds.
static CoopClip equip_clip(uint64_t track) {
    static CoopClip last;
    CoopClip clip = local_clip(track);
    char seq[32];
    if (clip.name[0]) last = clip;
    else if (last.name[0] && as_sequence(track, seq, sizeof seq) && !seq[0]) {
        char held[32];
        const char *tail = strrchr(last.name, '_');
        if (tail && tail - last.name > 9 && (size_t)(tail - last.name - 9) < sizeof held) {
            memcpy(held, last.name + 9, tail - last.name - 9);
            held[tail - last.name - 9] = 0;
            clip = leaf_clip(track, held);  // (same leaf, or it is something else: send nothing)
            if (strcmp(clip.name, last.name)) clip = (CoopClip){0};
        }
    } else last = (CoopClip){0};
    return clip;
}

// (diagnostic, coop/grip-sync-test) Every track of every bank with its sequence and its evaluated leaves, so the
// one-handed weapon hold pose can be found: which bank/track/leaf carries it and at what weight.
static void as_diag(uint64_t as) {
    uint32_t nbanks = 0;
    uint64_t banks = as ? read_ptr(as + 0xc0) : 0;
    if (!banks || !control_mem_peek(as + 0xb8, &nbanks, sizeof nbanks) || nbanks > 8) return;
    for (unsigned b = 0; b < nbanks; b++) {
        uint32_t ntracks = 0;
        if (!control_mem_peek(banks + 0x50 * b + 0x20, &ntracks, sizeof ntracks) || ntracks > 8) continue;
        for (unsigned t = 0; t < ntracks; t++) {
            uint64_t track = as_track(as, b, t);
            char seq[48] = "-", line[400];
            AsTable table[3];
            uint8_t map[512];
            AsCell cells[255];
            int len = 0;
            as_sequence(track, seq, sizeof seq);
            if (as_tables(track, table) && control_mem_peek(table[2].data, map, table[2].n) &&
                control_mem_peek(table[0].data, cells, table[0].n * sizeof *cells))
                for (unsigned i = 0; i < table[2].n && len < (int)sizeof line - 40; i++) {
                    if (map[i] >= table[0].n) continue;
                    const AsCell *cell = &cells[map[i]];
                    AsFrame frame;
                    uint64_t addr = as_frame(table, cell);
                    if (!(cell->weight > 0.01f) || !addr || !control_mem_peek(addr, &frame, sizeof frame)) continue;
                    len += snprintf(line + len, sizeof line - len, " %u:%.2f@%.1f", i, cell->weight, frame.current);
                }
            if (len || strcmp(seq, "-")) LOG("[coop] ASDIAG bank=%u track=%u/%u %s%s\n", b, t, ntracks, seq, len ? line : "");
        }
    }
}

static bool clip_is(const char *clip, const char *seq) {  // CoopClip_<seq>_<n>
    size_t n = strlen(seq);
    return !strncmp(clip, "CoopClip_", 9) && !strncmp(clip + 9, seq, n) && clip[9 + n] == '_';
}

// Upper-track sequences that always override track 0 (bow aim, fire and reload).
static bool upper_override(const char *clip) {
    return !strncmp(clip, "CoopClip_Bow", 12) || !strncmp(clip, "CoopClip_SquatBow", 17);
}

// Track-0 sequences an upper hold pose (WaitUpper, MoveUpper...) is layered on.
static bool locomotion_clip(const char *clip) {
    static const char *const seqs[] = {"Wait", "Move", "Turn", "WaitAttention", "MoveAttention", "TurnAttention",
                                       "SquatWait", "SquatMove", "SquatAtnMove", "WaitUnsteady"};
    for (unsigned i = 0; i < sizeof seqs / sizeof *seqs; i++) if (clip_is(clip, seqs[i])) return true;
    return !clip[0];
}

static void seek_clip(uint64_t track, const CoopClip *clip) {
    char active[64];
    AsTable table[3];
    uint8_t index;
    AsCell cell;
    AsFrame frame;
    if (!as_sequence(track, active, sizeof active) || strcmp(active, clip->name) || !as_tables(track, table) ||
        !table[2].n || !control_mem_peek(table[2].data, &index, sizeof index) || index >= table[0].n ||
        !control_mem_peek(table[0].data + index * sizeof cell, &cell, sizeof cell)) return;
    uint64_t addr = as_frame(table, &cell);
    if (!addr || !control_mem_peek(addr, &frame, sizeof frame) ||
        !(frame.first >= 0 && frame.first <= frame.end && frame.end <= 10000)) return;
    float at = fminf(frame.end, fmaxf(frame.first, clip->frame));
    control_mem_poke(addr + offsetof(AsFrame, current), (float[]){at, at}, 2 * sizeof at);
}

// The ghost and all worn pieces use the same sampled clip and phase.
static void animate(Cpu *c, CoopAnim anim, const CoopClip clips[COOP_CLIP_LAYERS]) {
    if (!anim_bridge || strcmp(test_actor, "CoopPlayer")) return;
    const char *fallback = sequences[(anim ? anim : COOP_ANIM_IDLE) - COOP_ANIM_IDLE];
    if (!as_name) {
        uint64_t vt = read_ptr(g_site.coop_string_vtable_slot);
        if (!vt) return;
        as_name = hle_alloc(sizeof *as_name);
        as_name->vtable = vt + 0x10;
        as_name->data = (uintptr_t)as_name->name;
    }
    for (int p = -1; p < PIECES; p++) {
        uint64_t actor = p < 0 ? ghost.actor : ghost.piece[p].actor;
        uint64_t as = actor ? read_ptr(actor + 0x560) : 0;
        if (!as) continue;
        // A hold pose (WaitUpper, MoveUpper...) is layered on the body clip in bank 1 on the sender: track 0
        // plays the body clip and track 1 the hold pose over it, which leaves joints the pose does not key (the
        // other arm) to the body clip. The ghost does the same instead of playing the hold pose alone.
        const bool layered = !strncmp(clips[0].name, "CoopClip_", 9) && !strncmp(clips[1].name, "CoopClip_", 9) &&
                             strstr(clips[1].name, "Upper_") && as_track(as, 1, 1);
        for (unsigned slot = 0; slot <= COOP_CLIP_LAYERS; slot++) {
            const unsigned bank = slot == COOP_CLIP_LAYERS ? 1 : slot, layer = slot == COOP_CLIP_LAYERS;
            char *playing = p < 0 ? ghost.playing[slot] : ghost.piece[p].playing[slot];
            const CoopClip *clip = &clips[bank];
            if (bank == 1 && (!clip->name[0] || (layered && !layer))) clip = &clips[0];
            // (track 1 is left alone until a hold pose comes; after one it follows track 0's clip)
            if (layer && !layered && !playing[0]) continue;
            bool exact = !strncmp(clip->name, "CoopClip_", 9);
            if (bank == 2 && !exact) { playing[0] = 0; continue; } // equip bank clears itself at the end
            if (bank && !as_track(as, bank, layer)) continue;
            const char *name = exact ? clip->name : fallback;
            uint64_t track = as_track(as, bank, layer);
            // The sender holds an ended equip clip under its name, so a second draw (switching weapons) arrives as
            // the same name: it is told apart by its frame going back to the start.
            float *last = p < 0 ? &ghost.frame[slot] : &ghost.piece[p].frame[slot];
            const bool again = bank == 2 && exact && !strcmp(playing, name) && clip->frame + 1.f < *last;
            *last = exact ? clip->frame : 0;
            if (strcmp(playing, name) || again) {
                uint64_t result, args[] = {as, (uintptr_t)as_name, bank, layer, 1};
                strcpy(as_name->name, name);
                if (!call(c, "playAS", g_site.coop_play_as, args, 5, &result)) return;
                if (exact) {
                    char active[64] = {0};
                    if (!as_sequence(track, active, sizeof active) || strcmp(active, name)) {
                        if (p < 0) LOG("[coop] CLIP MISS bank=%u track=%u %s\n", bank, layer, name);
                        if (bank < 2 && !layer) {
                            // an upper clip the ghost lacks: the upper body follows the body's clip
                            const bool body = bank == 1 && !strncmp(clips[0].name, "CoopClip_", 9);
                            strcpy(as_name->name, body ? clips[0].name : fallback);
                            if (!call(c, "playAS", g_site.coop_play_as, args, 5, &result)) return;
                            if (body && (!as_sequence(track, active, sizeof active) || strcmp(active, clips[0].name))) {
                                strcpy(as_name->name, fallback);  // (the body clip is missing too)
                                if (!call(c, "playAS", g_site.coop_play_as, args, 5, &result)) return;
                            }
                        }  // (a hold pose the ghost lacks: track 1 follows track 0, below)
                    } else if (p < 0) {
                        LOG("[coop] CLIP RX t=%.1f peer=%u bank=%u track=%u %s frame=%.2f\n", now_ms(), ghost.peer,
                            bank, layer, name, clip->frame);
                    }
                } else if (p < 0 && bank == 0) {
                    LOG("[coop] ANIM RX peer=%u state=%d %s\n", ghost.peer, anim ? anim : COOP_ANIM_IDLE, name);
                }
                strcpy(playing, name);
            }
            char active[64] = {0}, body[64] = {0};
            if (layer && exact && as_sequence(track, active, sizeof active) && strcmp(active, name) &&
                as_sequence(as_track(as, 1, 0), body, sizeof body) && body[0]) {
                // the ghost lacks this hold pose: track 1 follows track 0's clip and frame, not a stale pose
                if (strcmp(active, body)) {
                    uint64_t result, args[] = {as, (uintptr_t)as_name, 1, 1, 1};
                    strcpy(as_name->name, body);
                    if (!call(c, "playAS", g_site.coop_play_as, args, 5, &result)) return;
                }
                seek_clip(track, &clips[0]);  // (only when track 0 plays the sender's body clip)
            } else if (exact) seek_clip(track, clip);
        }
        static unsigned ghost_diag;  // (SAVAGEWIND_COOP_DIAG) the ghost's own layers, next to the sender's ASDIAG
        if (p < 0 && coop_diag() && ++ghost_diag % 240 == 0) { LOG("[coop] GHOST ASDIAG\n"); as_diag(as); }
    }
}

static float yaw_deg(const float m[12]) { return atan2f(m[2], m[10]) * 57.2957795f; }  // heading of local +Z

static void forget_ghost(const char *why) {
    if (ghost.state != GHOST_NONE) LOG("[coop] LOST %s state=%d\n", why, ghost.state);
    ghost.state = GHOST_NONE;  // (a pending handle's scratch is abandoned, never reused)
    ghost.actor = ghost.creator = 0;
    ghost.recycle = ghost.wrote = false;
    memset(ghost.playing, 0, sizeof ghost.playing);
    memset(ghost.piece, 0, sizeof ghost.piece);
    ghost.pending = 0;
    memset(&carried, 0, sizeof carried);
    fx_forget();
}

static bool delete_actor(Cpu *c, uint64_t actor) {
    uint64_t args[] = {actor, 0}, ignored;
    return call(c, "deleteLater", g_site.coop_delete_actor, args, 2, &ignored);
}

static bool delete_pieces(Cpu *c) {
    for (int p = 0; p < PIECES; p++) {
        if (ghost.piece[p].actor && !delete_actor(c, ghost.piece[p].actor)) return false;
        ghost.piece[p].actor = 0;
    }
    return true;
}

// One piece at a time once the ghost is alive (the creation scratch is shared). A piece the overlay lacks, or that
// fails, stays off until the ghost is spawned again. With one pending, only finishes it (at unused).
static void spawn_pieces(Cpu *c, uint64_t creator, uint64_t frame, const float at[3]) {
    if (ghost.pending) {
        int p = ghost.pending - 1;
        uint64_t actor;
        int r = wake(c, frame, &actor, true);
        if (!r && frame <= ghost.piece_deadline) return;
        ghost.pending = 0;
        if (r <= 0) {
            ghost.piece[p].off = true;
            if (!r) LOG("[coop] PIECE FAIL %s confirmation timed out\n", piece_name(p));
            return;
        }
        ghost.piece[p].actor = actor;
        if (strncmp(ghost.playing[0], "CoopClip_", 9)) {  // legacy clips have no shared frame to seek to
            memset(ghost.playing, 0, sizeof ghost.playing);
            for (int q = 0; q < PIECES; q++) memset(ghost.piece[q].playing, 0, sizeof ghost.piece[q].playing);
        }
        LOG("[coop] PIECE ALIVE update=%llu %s\n", (unsigned long long)frame, piece_name(p));
        return;
    }
    uint64_t mgr = read_ptr(g_site.coop_heap_mgr);
    for (int p = 0; p < PIECES && mgr; p++) {
        if (ghost.piece[p].actor || ghost.piece[p].off) continue;
        if (!request(c, creator, mgr, at, piece_name(p), true)) { ghost.piece[p].off = true; return; }
        ghost.pending = p + 1;
        ghost.piece_deadline = frame + 600;
        return;
    }
}

// ---- Worn weapons (WPN records) ------------------------------------------------------------------------------
// Sender: the Weapon_* actors riding on Link (sword, sheath, shield, bow, quiver: separate actors the game keeps
// on Link's bones), each as its pose in Link's frame, so the record says "on the back" or "in the hand" by itself.
// Receiver: one CoopW_<kind>_<n> actor per worn weapon (tools/coop_ghost_assets.py), placed every update at
// ghost pose x that relative pose; replaced when the name changes, deleted with the ghost.
// r = L^-1 w (both rigid 3x4)
static void relative(const float l[12], const float w[12], float r[12]) {
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) r[i * 4 + j] = l[i] * w[j] + l[4 + i] * w[4 + j] + l[8 + i] * w[8 + j];
        r[i * 4 + 3] = l[i] * (w[3] - l[3]) + l[4 + i] * (w[7] - l[7]) + l[8 + i] * (w[11] - l[11]);
    }
}

// out = g r
static void compose(const float g[12], const float r[12], float out[12]) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            out[i * 4 + j] = g[i * 4] * r[j] + g[i * 4 + 1] * r[4 + j] + g[i * 4 + 2] * r[8 + j] + (j == 3) * g[i * 4 + 3];
}

// BOTW 1.9.0 shares Link's primary rig between Player and PauseMenuPlayer.
// These are the only joints we bind to; peer data cannot pick another model or joint.
static const struct { const char *name; unsigned index, wrist; } grip_bones[] = {
    {"Weapon_L", 26, 10}, {"Weapon_R", 50, 34}, {"Pod_A", 92, 0}, {"Pod_B", 104, 0},
};

static unsigned wrist_of(unsigned bone) {
    for (unsigned j = 0; j < sizeof grip_bones / sizeof *grip_bones; j++) if (grip_bones[j].index == bone) return grip_bones[j].wrist;
    return 0;
}

static bool bone_pose(Cpu *c, uint64_t actor, unsigned bone, float out[12]) {
    unsigned i = 0;
    while (i < sizeof grip_bones / sizeof *grip_bones && grip_bones[i].index != bone && grip_bones[i].wrist != bone) i++;
    if (i == sizeof grip_bones / sizeof *grip_bones || !bone) return false;
    uint64_t model = read_ptr(actor + 0x4e0);
    uint64_t array = model ? read_ptr(model + 0x40) : 0;
    uint64_t wrap = array ? read_ptr(array) : 0;
    uint64_t obj = wrap ? read_ptr(wrap) : 0;
    uint64_t vt = obj ? read_ptr(obj) : 0, fn;
    float root[12];
    // AArch64 entries need only instruction alignment, unlike object pointers.
    if (!vt || !control_mem_peek(vt + 0x70, &fn, sizeof fn) || !dispatch_lookup(fn) || !pose(actor, root)) return false;
    if (!bone_result) bone_result = hle_alloc(12 * sizeof *bone_result);
    if (!bone_result) return false;
    bone_result[3] = NAN;
    uint64_t args[] = {obj, (uintptr_t)bone_result, bone}, ignored;
    if (!call(c, NULL, fn, args, 3, &ignored)) return false;
    for (int k = 0; k < 12; k++) if (!isfinite(bone_result[k]) || !isfinite(root[k])) return false;
    if (distance((float[]){root[3], root[7], root[11]}, (float[]){bone_result[3], bone_result[7], bone_result[11]}) > 3)
        return false;
    memcpy(out, bone_result, 12 * sizeof *out);
    return true;
}

// Ability effects Link's XLink plays, by the Player field that keeps the handle (1.9.0, read in the Player's calc
// at 0x7000cd3564): Daruk's barrier while guarding ("Kago_Ready") and the hit it takes ("Kago_Shield"). Only these
// keys are played on the ghost, whatever a peer sends.
#define FX_PREFIX "Weapon_FX_"
// (wire: the item's short name, Weapon_FX_<wire>; count: the hits left, Player+0x1cd4, that picks the key, 0 any;
// loop: played again on the ghost whenever it ends while the item stays, else once per item)
static const struct { unsigned handle; const char *wire, *key; unsigned count; bool loop; } fx_keys[] = {
    {0x2380, "Ready", "Kago_Ready", 0, true}, {0x2350, "Shield", "Kago_Shield", 0, false},
    {0x2360, "Count1", "Kago_ShieldCount_01", 1, false}, {0x2360, "Count2", "Kago_ShieldCount_02", 2, false},
    {0x2360, "Count3", "Kago_ShieldCount_03", 3, false},
};
_Static_assert(sizeof fx_keys / sizeof *fx_keys < 8, "fx items are keyed link | (index + 1)");

static int fx_index(const char *item) {  // Weapon_FX_<wire> -> its fx_keys entry, or -1
    if (strncmp(item, FX_PREFIX, strlen(FX_PREFIX))) return -1;
    for (unsigned f = 0; f < sizeof fx_keys / sizeof *fx_keys; f++)
        if (!strcmp(item + strlen(FX_PREFIX), fx_keys[f].wire)) return (int)f;
    return -1;
}

// (SAVAGEWIND_COOP_DIAG) Actors that appear within 10 m of Link, once each: finds what an ability or a skill spawns.
// The keys of the effects an actor's ELink is playing now (1.9.0 xlink2: the actor's link at +0x568, its ELink
// instance at +0x48; the instance lists its events at +0x8 (sead offset list: count +0x18, node offset +0x1c); an
// event's asset call table at +0x30 starts with its key name). Up to max keys, joined by spaces into out.
static unsigned xlink_keys(uint64_t actor, char *out, size_t size) {
    uint64_t inst = read_ptr(actor + 0x568);
    inst = inst ? read_ptr(inst + 0x48) : 0;
    int32_t count = 0, offset = 0;
    if (!size) return 0;
    out[0] = 0;
    if (!inst || !control_mem_peek(inst + 0x18, &count, 4) || !control_mem_peek(inst + 0x1c, &offset, 4) || count <= 0 ||
        count > 4096 || offset < 0 || offset > 0x200 || (offset & 7))
        return 0;
    if (count > 64) count = 64;  // (the first 64 events)
    unsigned n = 0;
    uint64_t head = inst + 0x8, node = read_ptr(head + 8);
    for (int i = 0; i < count && node && node != head; i++, node = read_ptr(node + 8)) {
        uint64_t table = 0, text = 0;  // (packed resource data: the call table and its name are not 8-aligned)
        if (!control_mem_peek(node - (int64_t)offset + 0x30, &table, 8) || table < GUEST_LO || table >= GUEST_HI ||
            !control_mem_peek(table, &text, 8) || text < GUEST_LO || text >= GUEST_HI) continue;
        char key[40];
        if (!control_mem_peek(text, key, sizeof key) || !memchr(key, 0, sizeof key) || strchr(key, ' ')) continue;
        size_t len = strlen(out);
        if (len + strlen(key) + 2 >= size) break;
        snprintf(out + len, size - len, "%s%s", len ? " " : "", key);
        n++;
    }
    return n;
}

// (SAVAGEWIND_COOP_DIAG) The effects Link and his worn gear play, logged when they change.
static void xlink_diag(uint64_t link) {
    static char last[COOP_GEAR_SLOTS + 1][512];
    char now[512];
    for (int s = 0; s <= COOP_GEAR_SLOTS; s++) {
        uint64_t a = s == COOP_GEAR_SLOTS ? link : worn.actor[s];
        if (a && !(a & 7)) xlink_keys(a, now, sizeof now); else now[0] = 0;  // (an fx item: link | n)
        if (!strcmp(now, last[s])) continue;
        strcpy(last[s], now);
        LOG("[coop] XLINK %s: %s\n", s == COOP_GEAR_SLOTS ? "Link" : worn.name[s], now[0] ? now : "-");
    }
}

static void actor_diag(uint64_t link, const float l[12]) {
    static uint64_t known[512];
    static unsigned nknown;
    static uint64_t said;
    if (said != link) LOG("[coop] LINK @%#llx\n", (unsigned long long)(said = link));
    uint64_t creator = read_ptr(g_site.coop_actor_creator), sentinel = creator + 0x38;
    uint32_t meta[2];
    if (!creator || !control_mem_peek(sentinel + 0x10, meta, sizeof meta) || meta[0] > 20000 || meta[1] > 0x2000 ||
        (meta[1] & 7)) return;
    uint64_t node = read_ptr(sentinel + 8);
    for (unsigned i = 0; i < meta[0] && node && node != sentinel; i++, node = read_ptr(node + 8)) {
        uint64_t a = node - meta[1];
        char name[48];
        float w[12];
        if (a == link || !control_mem_peek(a + 0x1c, name, sizeof name) || !memchr(name, 0, sizeof name) || !pose(a, w))
            continue;
        static unsigned tick;
        if (strstr(name, "Goron_HeroSoul") && ++tick % 30 == 0) {
            uint64_t as = read_ptr(a + 0x560);
            char seq[48] = "-";
            if (as) as_sequence(as_track(as, 0, 0), seq, sizeof seq);
            LOG("[coop] SOUL %s at=(%.2f,%.2f,%.2f) calc=%d as=%s\n", name, w[3] - l[3], w[7] - l[7], w[11] - l[11],
                actor_calc(a), seq);
        }
        if (distance((float[]){l[3], l[7], l[11]}, (float[]){w[3], w[7], w[11]}) > 10.f && !strstr(name, "HeroSoul"))
            continue;
        unsigned k = 0;
        while (k < nknown && known[k] != a) k++;
        if (k < nknown) continue;
        if (nknown < sizeof known / sizeof *known) known[nknown++] = a;
        LOG("[coop] NEAR t=%.1f %s @%#llx at=(%.2f,%.2f,%.2f)\n", now_ms(), name, (unsigned long long)a, w[3] - l[3], w[7] - l[7], w[11] - l[11]);
    }
}

// Effects Link's XLink plays (the spin attack, a charge level) go to the free slots as items "Weapon_XL<key>", and
// the ghost's XLink (Link's) plays them. Ambient keys every actor plays stay out; Daruk's and Urbosa's keys go their
// own way (fx_keys, the spirit copy). A held blade's own keys (blade_key: its trail "Blur_Default", a guardian blade's
// energy "Himo"/"Light") are sent as Weapon_X<slot><key> and played only on a CoopB_ blade (real_blade, trail_safe): on a
// monk-class copy the trail crashed the game's effect update (1.9.0, read at 0x8).
#define XFX_PREFIX "Weapon_X"
// Only keys seen played safely on the ghost (a monk-class actor with Link's effect users) are sent or played:
// another of Link's keys may expect the Player's own state, as the sword trail expected a weapon's.
static bool mirrored_key(const char *key) {
    static const char *const keys[] = {"ChargeLvUp", "Kaitengiri_1", "Kaitengiri_2", "Kaitengiri_3", "ParashawlGlide",
                                       "FallLand", "Kago_Wind", "Kago_Heal"};  // (Revali's Gale, Mipha's Grace)
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
        if (!strcmp(key, keys[i])) return true;
    return false;
}

static bool blade_name(const char *weapon) {  // a sword, two-handed sword or spear: one with a trail
    return !strncmp(weapon, "Weapon_Sword_", 13) || !strncmp(weapon, "Weapon_Lsword_", 14) ||
           !strncmp(weapon, "Weapon_Spear_", 13);
}

// A special blade (1.9.0: an effect set of its own or of its effect user, tools/coop_ghost_assets.py special_blade).
static bool special_blade(const char *weapon) {
    static const char *const list[] = {
        "Lsword_013", "Lsword_014", "Lsword_015", "Lsword_016", "Lsword_017", "Lsword_018", "Lsword_023", "Lsword_033",
        "Lsword_034", "Lsword_035", "Spear_013", "Spear_014", "Spear_015", "Spear_016", "Spear_017", "Spear_018",
        "Spear_023", "Spear_033", "Spear_034", "Spear_035", "Sword_007", "Sword_008", "Sword_009", "Sword_013",
        "Sword_014", "Sword_015", "Sword_016", "Sword_017", "Sword_018", "Sword_020", "Sword_023", "Sword_033",
        "Sword_034", "Sword_035", "Sword_048", "Sword_049", "Sword_050", "Sword_056", "Sword_059", "Sword_061",
        "Sword_062", "Sword_070", "Sword_500", "Sword_502", "Lsword_051", "Sword_043", "Sword_051", "Sword_060",
        "Sword_503"};
    if (strncmp(weapon, "Weapon_", 7)) return false;
    for (size_t i = 0; i < sizeof list / sizeof *list; i++)
        if (!strcmp(weapon + 7, list[i])) return true;
    return false;
}

// Whether a blade copy can play its trail: a special one needs the AnimationInfo the callback below reads (ActorParam
// +0x148, +0x2c0); a copy built before the copies took the Player's would fault (null + 8). A plain one needs none.
// (read_ptr peeks: a gone or unready actor reads 0, no trail)
static bool trail_safe(const char *weapon, uint64_t blade) {
    if (!blade) return false;
    if (!special_blade(weapon)) return true;
    uint64_t param = read_ptr(blade + 0x570), info = param ? read_ptr(param + 0x148) : 0, anims = info ? read_ptr(info + 0x2c0) : 0;
    static char told[COOP_GEAR_NAME];  // (once a blade)
    if (!anims && strcmp(told, weapon))
        snprintf(told, sizeof told, "%s", weapon), LOG("[coop] TRAIL OFF %s: param=%#llx info=%#llx (no AnimationInfo)\n",
                                                      weapon, (unsigned long long)param, (unsigned long long)info);
    return anims != 0;
}

// A special blade's trail (guardian, elemental, champion...: an effect set of its own) has an emitter callback (1.9.0
// 0x7001510a90) that reads the AnimationInfo of the actor it plays on (ActorParam +0x148, via 0x700152ff4c); a weapon
// has none (the Player, its holder, has), and on the ghost's copy the read of null faulted. The copy takes the
// Player's (tools/coop_ghost_assets.py special_blade), so every blade's trail is sent and played.

_Static_assert(COOP_GEAR_SLOTS <= 10, "Weapon_X<slot>: one digit");

// A held blade's keys sent and played (seen safe on its copy): its trail, a guardian blade's energy edge ("Himo") and
// glow ("Light"), on the bones its "On" form places (blade_form). Not the draw's flash ("Activate"): slots are few.
static bool blade_key(const char *key) {
    return !strcmp(key, "Blur_Default") || !strcmp(key, "Light") || !strcmp(key, "Himo");
}

static void mirror_keys(uint64_t link, uint64_t next[COOP_GEAR_SLOTS], CoopGear gear[COOP_GEAR_SLOTS]) {
    struct { uint64_t key; char name[COOP_GEAR_NAME]; } fx[COOP_GEAR_SLOTS];
    unsigned nfx = 0;
    for (int t = -1; t < COOP_GEAR_SLOTS && nfx < COOP_GEAR_SLOTS; t++) {  // (t >= 0: a blade's trail, slot t)
        uint64_t a = t < 0 ? link : next[t];
        if (!a || (a & 7) || (t >= 0 && !blade_name(gear[t].name))) continue;  // (only a blade's trail is sent)
        char keys[512];
        xlink_keys(a, keys, sizeof keys);
        for (char *k = keys, *end; *k && nfx < COOP_GEAR_SLOTS; k = end) {
            end = k + strcspn(k, " ");
            if (*end) *end++ = 0;
            if (t < 0 ? !mirrored_key(k) : !blade_key(k)) continue;
            snprintf(fx[nfx].name, sizeof fx[nfx].name, XFX_PREFIX "%c%s", t < 0 ? 'L' : '0' + t, k);
            bool twice = false;  // (the same key on the same actor)
            for (unsigned f = 0; f < nfx; f++) twice |= !strcmp(fx[f].name, fx[nfx].name);
            if (twice) continue;
            uint64_t h = 14695981039346656037ull;  // (FNV-1a of the item: a key no actor or fx_keys item has)
            for (const char *p = fx[nfx].name; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
            fx[nfx++].key = h | 7;
        }
    }
    for (int pass = 0; pass < 2; pass++)  // (an item keeps its slot, new ones take the free slots)
        for (unsigned f = 0; f < nfx; f++)
            for (int s = COOP_GEAR_SLOTS - 1; fx[f].key && s >= 0; s--)  // (from the top: gear takes the low ones)
                if (!next[s] && (pass || worn.actor[s] == fx[f].key)) {
                    next[s] = fx[f].key;
                    memset(&gear[s], 0, sizeof gear[s]);
                    strcpy(gear[s].name, fx[f].name);
                    for (int k = 0; k < 12; k += 5) gear[s].m[k] = 1;  // (identity: at Link)
                    fx[f].key = 0;
                }
}

// Whether this actor moved more than 2 cm since the last scan (a few remembered: the ones near Link).
static bool moving(uint64_t actor, const float w[12]) {
    static struct { uint64_t actor; float at[3]; } last[16];
    static unsigned next;
    for (unsigned k = 0; k < sizeof last / sizeof *last; k++) {
        if (last[k].actor != actor) continue;
        const float d = distance(last[k].at, (float[]){w[3], w[7], w[11]});
        last[k].at[0] = w[3], last[k].at[1] = w[7], last[k].at[2] = w[11];
        return d > 0.02f;
    }
    last[next].actor = actor;
    last[next].at[0] = w[3], last[next].at[1] = w[7], last[next].at[2] = w[11];
    next = (next + 1) % (sizeof last / sizeof *last);
    return true;
}

static void scan_gear(Cpu *c, uint64_t link, const float l[12]) {
    uint64_t creator = read_ptr(g_site.coop_actor_creator), sentinel = creator + 0x38;
    uint32_t meta[2];
    if (!creator || !control_mem_peek(sentinel + 0x10, meta, sizeof meta) || meta[0] > 20000 || meta[1] > 0x2000 ||
        (meta[1] & 7)) return;
    enum { MAX = 2 * COOP_GEAR_SLOTS };
    struct { uint64_t actor; CoopGear g; } seen[MAX];
    unsigned n = 0;
    uint64_t node = read_ptr(sentinel + 8);
    for (unsigned i = 0; i < meta[0] && node && node != sentinel && n < MAX; i++, node = read_ptr(node + 8)) {
        uint64_t a = node - meta[1];
        char name[COOP_GEAR_NAME], full[40];
        float w[12];
        if (a == link || !control_mem_peek(a + 0x1c, full, sizeof full) || !memchr(full, 0, sizeof full)) continue;
        // A champion's ability (Daruk's Protection, Urbosa's Fury...) is its spirit Dm_Npc_<X>_HeroSoul_Kago, which
        // the game parks far away and brings to Link while it shows: near Link it goes as Weapon_Kago_<X>, and the
        // ghost's copy (CoopW_Kago_<X>: the spirit's model, effects and sounds, no AI) stands where it stands.
        const char *soul = !strncmp(full, "Dm_Npc_", 7) ? strstr(full, "_HeroSoul_Kago") : NULL;
        if (soul && !soul[14] && soul - full - 7 > 0 && soul - full - 7 <= 8 && actor_calc(a) && pose(a, w)) {
            relative(l, w, seen[n].g.m);
            const float *r = seen[n].g.m;
            if (fabsf(r[3]) > 2.5f || fabsf(r[7]) > 2.5f || fabsf(r[11]) > 2.5f) continue;
            snprintf(seen[n].g.name, sizeof seen[n].g.name, "Weapon_Kago_%.*s", (int)(soul - full - 7), full + 7);
            seen[n].g.bone = 0;
            memset(seen[n].g.grip, 0, sizeof seen[n].g.grip);
            seen[n++].actor = a;
            continue;
        }
        // The paraglider is its own actor while it is open (PlayerStole2): it goes as Weapon_PlayerStole2, and the
        // ghost's copy (CoopW_PlayerStole2: its model playing its "Open", no AI) stands where it stands.
        if (!strcmp(full, "PlayerStole2") && actor_calc(a) && pose(a, w)) {
            relative(l, w, seen[n].g.m);
            const float *r = seen[n].g.m;
            if (fabsf(r[3]) > 3.5f || fabsf(r[7]) > 3.5f || fabsf(r[11]) > 3.5f) continue;  // (an open glider: on Link)
            strcpy(seen[n].g.name, "Weapon_PlayerStole2");
            seen[n].g.bone = 0;
            memset(seen[n].g.grip, 0, sizeof seen[n].g.grip);
            seen[n++].actor = a;
            continue;
        }
        if (memcmp(full, "Weapon_", 7) || !memchr(full, 0, sizeof name) || !actor_calc(a) || !pose(a, w)) continue;
        memcpy(name, full, sizeof name);
        relative(l, w, seen[n].g.m);
        const uint64_t bind = read_ptr(a + 0x4d0), block = read_ptr(a + 0x938);
        const uint64_t owner = block ? read_ptr(block + 0x48) : 0;
        const float *r = seen[n].g.m;
        // shortcut: sheaths/quivers lack the weapon owner link; resolve their model-bind parent before supporting nearby accessory wearers.
        bool accessory = !strncmp(name, "Weapon_Quiver_", 14) || strstr(name, "sheath_") || strstr(name, "Sheath_");
        // A thrown weapon has no bind while it flies but is still Link's: it is sent where it is (no joint), so the
        // ghost's copy flies too (the owner link survives the throw: a boomerang, measured).
        // (within the gear reach the wire carries: farther it would go as "-", deleting and respawning the copy)
        // Past 4 m only while it still moves: one lying on the ground, still Link's, would hold a slot 16 m around.
        const bool near = fabsf(r[3]) < 4.f && fabsf(r[7]) < 4.f && fabsf(r[11]) < 4.f;
        const bool thrown = !bind && owner == link && fabsf(r[3]) < COOP_GEAR_REACH - 0.1f &&
                            fabsf(r[7]) < COOP_GEAR_REACH - 0.1f && fabsf(r[11]) < COOP_GEAR_REACH - 0.1f &&
                            (moving(a, w) || near);  // (only Link's loose weapons are remembered)
        if ((!bind && !thrown) ||
            (bind && owner != link && (!accessory || hypotf(r[3], r[11]) > 1.2f || r[7] < -0.5f || r[7] > 2.5f)))
            continue;
        seen[n].g.bone = 0;
        memset(seen[n].g.grip, 0, sizeof seen[n].g.grip);
        // ModelBindInfo: bone name +0x28, model/bone index +0x60, offset from the joint +0x68, mode +0x98 (0: rigid).
        uint16_t index[2];
        uint32_t mode;
        uint64_t text;
        char bone_name[16];
        float offset[12];
        if (control_mem_peek(bind + 0x60, index, sizeof index) && !index[0] &&
            control_mem_peek(bind + 0x98, &mode, sizeof mode) && !mode &&
            control_mem_peek(bind + 0x68, offset, sizeof offset) &&
            control_mem_peek(bind + 0x28, &text, sizeof text) && control_mem_peek(text, bone_name, sizeof bone_name)) {
            for (unsigned j = 0; j < sizeof grip_bones / sizeof *grip_bones; j++) {
                const char *bone = grip_bones[j].name;
                if (index[1] != grip_bones[j].index || memcmp(bone_name, bone, strlen(bone) + 1)) continue;
                // The game's own grip: the weapon rides this joint at this offset (no timing in it).
                memcpy(seen[n].g.grip, offset, sizeof offset);
                seen[n].g.bone = grip_bones[j].index;
                // ...but a hand joint (Weapon_R/L) is posed by the equip bank, whose held last frame the ghost does
                // not keep: there the copy ends up 6-21 cm and 35-50 degrees off. The wrist follows the body and
                // upper clips the ghost does mirror, so a hand item is sent measured against the wrist instead.
                const unsigned at_bone = grip_bones[j].wrist ? grip_bones[j].wrist : grip_bones[j].index;
                float jb[12], measured[12];
                if (bone_pose(c, link, at_bone, jb)) {
                    relative(jb, w, measured);
                    bool sane = true;
                    for (int k = 0; k < 12; k++) sane = sane && isfinite(measured[k]);
                    if (sane && hypotf(hypotf(measured[3], measured[7]), measured[11]) < 1.f) {
                        memcpy(seen[n].g.grip, measured, sizeof measured);
                        seen[n].g.bone = at_bone;
                    }
                }
                static bool told;
                uint32_t f518 = 0, f520 = 0;
                if (!told && grip_bones[j].wrist && control_mem_peek(a + 0x518, &f518, 4) && control_mem_peek(a + 0x520, &f520, 4)) {
                    told = true;
                    LOG("[coop] BIND DIAG own %s +518=%#x +520=%#x +578=%#llx off=(%.3f,%.3f,%.3f)\n", name, f518, f520,
                        (unsigned long long)read_ptr(a + 0x578), offset[3], offset[7], offset[11]);
                }
                float b[12];
                if (bone_pose(c, link, grip_bones[j].wrist, b))
                    grip_stat(GS_TX_HAND, distance((float[]){b[3], b[7], b[11]}, (float[]){w[3], w[7], w[11]}));
                break;
            }
        }
        memcpy(seen[n].g.name, name, sizeof name);
        seen[n++].actor = a;
    }
    // Effects Link's own XLink plays for an ability (no actor): each kept as a handle {event, id} in the Player. An
    // alive one goes as an item "Weapon_FX_<key>" at Link, and the ghost's XLink plays the same key.
    for (unsigned f = 0; g_site.coop_xlink_emit && f < sizeof fx_keys / sizeof *fx_keys && n < MAX; f++) {
        uint64_t event = read_ptr(link + fx_keys[f].handle);
        uint32_t want = 0, id = 1;
        uint32_t count = 0;
        if (!event || !control_mem_peek(link + fx_keys[f].handle + 8, &want, 4) || !want ||
            !control_mem_peek(event + 0x20, &id, 4) || id != want) continue;
        if (fx_keys[f].count && (!control_mem_peek(link + 0x1cd4, &count, 4) || count != fx_keys[f].count)) continue;
        memset(&seen[n], 0, sizeof seen[n]);
        snprintf(seen[n].g.name, sizeof seen[n].g.name, FX_PREFIX "%s", fx_keys[f].wire);
        for (int k = 0; k < 12; k += 5) seen[n].g.m[k] = 1;  // (identity: at Link)
        seen[n++].actor = link | (f + 1);  // (a key no actor has, so the item keeps its slot)
    }
    // An actor keeps its slot while it stays on Link; new ones take the free slots.
    uint64_t next[COOP_GEAR_SLOTS] = {0};
    CoopGear gear[COOP_GEAR_SLOTS] = {0};
    for (unsigned k = 0; k < n; k++)
        for (int s = 0; s < COOP_GEAR_SLOTS; s++)
            if (seen[k].actor && worn.actor[s] == seen[k].actor) { next[s] = seen[k].actor; gear[s] = seen[k].g; seen[k].actor = 0; }
    for (int pass = 0; pass < 2; pass++)  // (a new item takes first a slot no effect item held: that one keeps playing)
        for (unsigned k = 0; k < n; k++)
            for (int s = 0; seen[k].actor && s < COOP_GEAR_SLOTS; s++)
                if (!next[s] && (pass || (worn.actor[s] & 7) != 7)) {
                    next[s] = seen[k].actor; gear[s] = seen[k].g; seen[k].actor = 0;
                }
    mirror_keys(link, next, gear);
    for (int s = 0; s < COOP_GEAR_SLOTS; s++) {
        const float *r = gear[s].m, *was = worn.logged[s];
        if (strcmp(worn.name[s], gear[s].name) ||
            (gear[s].name[0] && hypotf(hypotf(r[3] - was[0], r[7] - was[1]), r[11] - was[2]) > 0.3f)) {
            LOG("[coop] GEAR TX slot=%d %s rel=(%.2f,%.2f,%.2f)\n", s, gear[s].name[0] ? gear[s].name : "-", r[3], r[7],
                r[11]);
            memcpy(worn.name[s], gear[s].name, sizeof worn.name[s]);
            worn.logged[s][0] = r[3], worn.logged[s][1] = r[7], worn.logged[s][2] = r[11];
        }
        worn.actor[s] = next[s];
    }
    coop_net_set_gear(gear);
}

// A blade the ghost holds is CoopB_<x> (SAVAGEWIND_COOP_COPYBLADE: the old CoopW_<x>): the weapon's own actor class and
// effects without its physics (tools/coop_ghost_assets.py blade_pack), not the monk-class copy: only a weapon actor
// can play its trail (Blur_Default), which crashed on a copy; the game's own Weapon_<x> fell to the ground.
static bool real_blade(const char *weapon) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_COOP_COPYBLADE") == NULL;
    return on && blade_name(weapon);
}

static const char *gear_actor(const char *weapon) {  // Weapon_Sword_001 -> CoopW_Sword_001
    static char name[COOP_GEAR_NAME];
    snprintf(name, sizeof name, real_blade(weapon) ? "CoopB%s" : "CoopW%s", weapon + 6);  // (B: no physics)
    return name;
}

// Finishes a pending creation; true while it is still pending.
static bool gear_wake(Cpu *c, uint64_t frame) {
    if (!carried.pending) return false;
    int s = carried.pending - 1;
    uint64_t actor;
    int r = wake(c, frame, &actor, true);
    if (!r && frame <= carried.deadline) return true;
    carried.pending = 0;
    if (r <= 0) {
        carried.slot[s].off = true;
        if (!r) LOG("[coop] GEAR FAIL %s confirmation timed out\n", gear_actor(carried.slot[s].name));
        return false;
    }
    carried.slot[s].actor = actor;
    carried.slot[s].woke = frame;
    LOG("[coop] GEAR ALIVE update=%llu slot=%d %s\n", (unsigned long long)frame, s, gear_actor(carried.slot[s].name));
    return false;
}

// Engine bind (layout facts as documented in the BOTW-COOP-mod notes, read again in 1.9.0's calc):
// the copy gets its own ModelBindInfo parented to the ghost's joint, so the game places it in the
// pass that places Link's real weapons, from the ghost's skeleton of the same frame (a matrix written here would
// use the previous frame's joint). setModelBindInfo is a plain store at +0x4d0 unless +0x520 bit 5 is set.
static bool bound_to(uint64_t actor, int s) { return bind_info[s] && read_ptr(actor + 0x4d0) == bind_info[s]; }

static void unbind_gear(uint64_t actor, int s) {
    if (actor && bound_to(actor, s)) control_mem_poke(actor + 0x4d0, &(uint64_t){0}, 8);
}

static bool bind_gear(Cpu *c, uint64_t actor, int s, unsigned bone, const float grip[12]) {
    uint32_t flags;
    if (getenv("SAVAGEWIND_COOP_NO_BIND") || !g_site.coop_bind_init || !g_site.coop_bind_calc || !g_site.coop_link_acquire || !control_mem_peek(actor + 0x520, &flags, sizeof flags) ||
        (flags & 0x20)) return false;
    if (!bind_info[s]) bind_info[s] = (uintptr_t)hle_alloc(0xc0);  // 0xa0 info + the bone name
    uint64_t info = bind_info[s], ignored;
    uint16_t joint;
    if (!info) return false;
    if (!bound_to(actor, s) || !control_mem_peek(info + 0x62, &joint, sizeof joint) || joint != bone) {
        unsigned j = 0;
        while (j < sizeof grip_bones / sizeof *grip_bones && grip_bones[j].index != bone) j++;
        if (j == sizeof grip_bones / sizeof *grip_bones) return false;
        unbind_gear(actor, s);
        uint64_t init[] = {info}, link[] = {info + 8, ghost.actor, 0};  // weak link: the ghost may go first
        if (!call(c, NULL, g_site.coop_bind_init, init, 1, &ignored) ||
            !call(c, NULL, g_site.coop_link_acquire, link, 3, &ignored)) return false;
        uint64_t name = info + 0xa0;
        const uint16_t index[2] = {0, (uint16_t)bone};
        control_mem_poke(name, grip_bones[j].name, strlen(grip_bones[j].name) + 1);
        control_mem_poke(info + 0x28, &name, sizeof name);
        control_mem_poke(info + 0x60, index, sizeof index);  // known joint: skip the by-name lookup
        control_mem_poke(actor + 0x4d0, &info, sizeof info);
        uint8_t state = 0, flag = 0;
        uint32_t f518 = 0, g518 = 0;
        uint64_t vt = read_ptr(info), fn = 0, r = 0;
        float before[12], after[12];
        control_mem_peek(ghost.actor + 0x64, &state, 1), control_mem_peek(ghost.actor + 0x685, &flag, 1);
        control_mem_peek(ghost.actor + 0x518, &g518, 4), control_mem_peek(actor + 0x518, &f518, 4);
        bool ok = vt && control_mem_peek(vt + 0x20, &fn, 8) && pose(actor, before) &&
                  call(c, NULL, fn, (uint64_t[]){info, actor}, 2, &r) && pose(actor, after);
        LOG("[coop] BIND DIAG slot=%d ghost+64=%u +685=%#x +518=%#x copy+518=%#x +520=%#x +578=%#llx calc=%d r=%llu moved=%.3f\n",
            s, state, flag, g518, f518, flags, (unsigned long long)read_ptr(actor + 0x578), ok, (unsigned long long)r,
            ok ? distance((float[]){before[3], before[7], before[11]}, (float[]){after[3], after[7], after[11]}) : -1.f);
    }
    return control_mem_poke(info + 0x68, grip, 12 * sizeof *grip);
}

static bool delete_gear(Cpu *c) {
    for (int s = 0; s < COOP_GEAR_SLOTS; s++) {
        uint64_t a = carried.slot[s].actor;
        unbind_gear(a, s);
        if (a && !delete_actor(c, a)) return false;  // (like the pieces: a lost one was already cleared)
        carried.slot[s].actor = 0;
    }
    return true;
}

// Effects the ghost's own XLink plays for an item (Daruk's barrier): a handle {event, id} per slot, in guest memory.
// fx_next: the update before which a slot's key is not asked again; fx_done: a one-shot key already played.
static uint64_t fx_handle[COOP_GEAR_SLOTS], fx_next[COOP_GEAR_SLOTS], fx_key, fx_lightning, fx_once_handle, fx_once_key;
static bool fx_done[COOP_GEAR_SLOTS];
static uint64_t fx_owner[COOP_GEAR_SLOTS];  // the actor a slot's effect plays on, when that is a held blade

static bool fx_alive(int s) {
    uint64_t event = fx_handle[s] ? read_ptr(fx_handle[s]) : 0;
    uint32_t want = 0, id = 1;
    return event && control_mem_peek(fx_handle[s] + 8, &want, 4) && want && control_mem_peek(event + 0x20, &id, 4) &&
           id == want;
}

static void fx_clear(int s) {  // (the slot's handle reads dead until the next emit fills it)
    static const uint8_t zero[16];
    if (fx_handle[s]) control_mem_poke(fx_handle[s], zero, sizeof zero);
    fx_next[s] = 0;
    fx_done[s] = false;
    fx_owner[s] = 0;
}

static void fx_forget(void) {  // the ghost is gone, and its effects with it
    for (int s = 0; s < COOP_GEAR_SLOTS; s++) fx_clear(s);
    fx_lightning = 0;
}

static void fx_drop(void) {  // guest memory is reset: the buffers go with it
    memset(fx_handle, 0, sizeof fx_handle);
    memset(fx_next, 0, sizeof fx_next);
    memset(fx_done, 0, sizeof fx_done);
    memset(fx_owner, 0, sizeof fx_owner);
    fx_key = fx_lightning = fx_once_handle = fx_once_key = 0;
}

static bool fx_emit_on(Cpu *c, int s, uint64_t actor, const char *key) {
    if (!g_site.coop_xlink_emit || !actor) return true;
    if (!fx_handle[s]) fx_handle[s] = (uintptr_t)hle_alloc(16);
    if (!fx_key) fx_key = (uintptr_t)hle_alloc(32);
    if (!fx_handle[s] || !fx_key || strlen(key) >= 32) return true;
    control_mem_poke(fx_key, key, strlen(key) + 1);
    fx_clear(s);
    uint64_t result, args[9] = {actor, fx_key, 0, 0, 0, 0, 0, 0, fx_handle[s]};  // (x8: the handle out)
    if (!call(c, NULL, g_site.coop_xlink_emit, args, 9, &result)) return false;
    fx_owner[s] = actor == ghost.actor ? 0 : actor;
    static uint64_t told;
    if (told++ < 8) LOG("[coop] FX slot=%d %s alive=%d\n", s, key, fx_alive(s));
    return true;
}

// A one-shot effect and its sound on the ghost (Urbosa's Fury: "Kago_Lightning", played once as her spirit reaches
// Link, as the Player does at 0x7000cdde1c), with throwaway handles.
static bool fx_once(Cpu *c, const char *key) {
    if (!g_site.coop_xlink_emit || !ghost.actor) return true;
    if (!fx_once_handle) fx_once_handle = (uintptr_t)hle_alloc(64);
    if (!fx_once_key) fx_once_key = (uintptr_t)hle_alloc(32);
    if (!fx_once_handle || !fx_once_key || strlen(key) >= 32) return true;
    control_mem_poke(fx_once_key, key, strlen(key) + 1);
    uint64_t result, args[9] = {ghost.actor, fx_once_key, 0, 0, 0, 0, 0, 0, fx_once_handle};
    if (!call(c, NULL, g_site.coop_xlink_emit, args, 9, &result)) return false;
    args[8] = fx_once_handle + 32;
    if (g_site.coop_slink_emit && !call(c, NULL, g_site.coop_slink_emit, args, 9, &result)) return false;
    LOG("[coop] FX once %s\n", key);
    return true;
}

static bool fx_emit(Cpu *c, int s, const char *key) { return fx_emit_on(c, s, ghost.actor, key); }

static bool fx_kill(Cpu *c, int s) {
    uint64_t result, args[] = {fx_handle[s]};
    if (g_site.coop_xlink_kill && fx_alive(s) && !call(c, NULL, g_site.coop_xlink_kill, args, 1, &result)) return false;
    fx_clear(s);
    return true;
}

// A held blade goes: its trail first (kill: the blade is still alive; else only forgotten, the game deleted it).
static bool fx_release(Cpu *c, uint64_t actor, bool kill) {
    for (int f = 0; actor && f < COOP_GEAR_SLOTS; f++)
        if (fx_owner[f] == actor) {
            if (kill && !fx_kill(c, f)) return false;
            if (!kill) fx_clear(f);  // (the handle is ours: zeroed, it reads dead)
        }
    return true;
}

// A blade with forms (a guardian blade: its energy blade "On" in the hand, "Off" on the back; AS bank 0): the
// holder's equip plays "On" on the real weapon, while the copy's own class, held by no one, puts it back "Off" each
// update (its energy effects, on the bones "On" places, hung off it). The copy is given the form of where the sender
// holds it, each update the class undid it.
static void blade_form(Cpu *c, int s, uint64_t actor, unsigned bone) {
    uint64_t as = actor ? read_ptr(actor + 0x560) : 0, track = as ? as_track(as, 0, 0) : 0, result;
    char now[32] = {0};
    if (!as_name || !track || !as_sequence(track, now, sizeof now)) return;
    if (strcmp(now, "On") && strcmp(now, "Off") && strcmp(now, "WeaponEquipOn")) return;  // (no forms)
    const char *want = bone == 50 || bone == 26 || bone == 34 || bone == 10 ? "On" : "Off";  // (a hand or its wrist)
    if (!strcmp(now, want)) return;
    strcpy(as_name->name, want);
    uint64_t args[] = {as, (uintptr_t)as_name, 0, 0, 1};
    static unsigned told;
    if (call(c, "playAS", g_site.coop_play_as, args, 5, &result) && told < 4)
        told++, LOG("[coop] BLADE FORM slot=%d %s -> %s\n", s, now, want);
}

// The ghost's weapons, each update while it is alive and placed at g.
static void carry_gear(Cpu *c, uint64_t creator, uint64_t frame, uint64_t link, const float g[12],
                       const CoopGear in_[COOP_GEAR_SLOTS]) {
    // (test, SAVAGEWIND_COOP_BLADE_TEST=<w>,<w>...: the ghost's blade is each of these in turn, 240 updates each)
    enum { TESTS = 64 };
    static char tests[TESTS][COOP_GEAR_NAME];
    static int ntests = -1;
    CoopGear tin[COOP_GEAR_SLOTS];
    const CoopGear *in = in_;
    if (ntests < 0) {
        ntests = 0;
        const char *e = getenv("SAVAGEWIND_COOP_BLADE_TEST");
        for (const char *p = e; p && *p && ntests < TESTS; p += *p == ',') {
            size_t len = strcspn(p, ",");
            if (len && len < COOP_GEAR_NAME) memcpy(tests[ntests], p, len), tests[ntests++][len] = 0;
            p += len;
        }
    }
    if (ntests) {
        memcpy(tin, in_, sizeof tin);
        for (int s = 0; s < COOP_GEAR_SLOTS; s++)
            if (blade_name(tin[s].name)) strcpy(tin[s].name, tests[frame / 240 % (uint64_t)ntests]);
        in = tin;
    }
    gear_wake(c, frame);
    int request_slot = -1;
    for (int s = 0; s < COOP_GEAR_SLOTS; s++) {
        typeof(carried.slot[0]) *sl = &carried.slot[s];
        if (carried.pending == (unsigned)s + 1) continue;  // (its name is fixed until the creation ends)
        // (a woken actor reaches Calc a few updates later)
        if (sl->actor && frame > sl->woke + 30 && !is_named(sl->actor, link, gear_actor(sl->name))) {
            LOG("[coop] GEAR LOST slot=%d %s\n", s, gear_actor(sl->name));
            fx_release(c, sl->actor, false);
            sl->actor = 0;
            sl->off = true;
        }
        if (strcmp(sl->name, in[s].name)) {
            unbind_gear(sl->actor, s);
            if (!fx_release(c, sl->actor, true) || (sl->actor && !delete_actor(c, sl->actor))) return;
            LOG("[coop] GEAR RX peer=%u slot=%d %s -> %s\n", ghost.peer, s, sl->name[0] ? sl->name : "-",
                in[s].name[0] ? in[s].name : "-");
            if ((fx_index(sl->name) >= 0 || !strncmp(sl->name, XFX_PREFIX, strlen(XFX_PREFIX))) && !fx_kill(c, s)) return;
            sl->actor = 0;
            sl->bone = sl->strays = 0;
            sl->off = sl->nobind = sl->loose = false;
            memcpy(sl->name, in[s].name, sizeof sl->name);
            if (!strcmp(sl->name, "Weapon_Kago_Gerudo") && frame >= fx_lightning) {  // (once a fury, 3 s apart)
                fx_lightning = frame + 180;
                if (!fx_once(c, "Kago_Lightning")) return;
            }
        }
        int fx = fx_index(sl->name);
        if (fx >= 0) {  // an ability effect on the ghost: a looping one is emitted again whenever it ends
            if (!fx_done[s] && !fx_alive(s) && frame >= fx_next[s]) {
                if (!fx_emit(c, s, fx_keys[fx].key)) return;
                fx_next[s] = frame + 15;  // (a key the ghost lacks is not asked again every frame)
                fx_done[s] = !fx_keys[fx].loop;
            }
            continue;
        }
        if (!strncmp(sl->name, FX_PREFIX, strlen(FX_PREFIX))) continue;  // (an effect this build does not play)
        if (!strncmp(sl->name, XFX_PREFIX, strlen(XFX_PREFIX))) {  // a key on the ghost or a weapon copy, played once
            char t = sl->name[strlen(XFX_PREFIX)];
            const char *key = sl->name + strlen(XFX_PREFIX) + 1;
            int w = t - '0';  // (a blade's trail plays only on the game's own weapon actor: real_blade)
            uint64_t on = t == 'L' && mirrored_key(key) ? ghost.actor
                          // (slot w as it is this update: one not yet updated, w > s, waits for the next)
                          : w >= 0 && w < COOP_GEAR_SLOTS && w != s && blade_key(key) &&
                                    !strcmp(carried.slot[w].name, in[w].name) && carried.pending != (unsigned)w + 1 &&
                                    real_blade(carried.slot[w].name) && frame > carried.slot[w].woke &&
                                    trail_safe(carried.slot[w].name, carried.slot[w].actor)
                              ? carried.slot[w].actor
                              : 0;
            if (!fx_done[s] && on && frame >= fx_next[s]) {
                if (!fx_emit_on(c, s, on, key)) return;
                fx_done[s] = true;
                fx_next[s] = frame + 15;  // (a slot flickering between keys is not emitted every frame)
            }
            continue;
        }
        if (sl->actor && frame > sl->woke) {
            float at[12], bone[12], wrist[12], put[12];
            const unsigned want = in[s].bone;
            const bool joint = want && bone_pose(c, ghost.actor, want, bone);
            if (pose(sl->actor, put) && sl->bone && !bound_to(sl->actor, s))  // did anything move what we wrote?
                grip_stat(GS_BACK, distance((float[]){sl->put[3], sl->put[7], sl->put[11]}, (float[]){put[3], put[7], put[11]}));
            if (joint && sl->bone && pose(sl->actor, put)) {  // where it was rendered from, vs the joint now
                compose(bone, in[s].grip, at);
                const float off = distance((float[]){at[3], at[7], at[11]}, (float[]){put[3], put[7], put[11]});
                grip_stat(GS_JOINT, off);
                float again[12];
                if (off > 0.3f && bone_pose(c, ghost.actor, want, again))
                    LOG("[coop] GRIP JUMP t=%.1f update=%llu slot=%d d=%.3f reread=%.3f bone=(%.2f,%.2f,%.2f) ghost=(%.2f,%.2f,%.2f) clip=%s/%.1f\n",
                        now_ms(), (unsigned long long)frame, s, off,
                        distance((float[]){bone[3], bone[7], bone[11]}, (float[]){again[3], again[7], again[11]}),
                        bone[3], bone[7], bone[11], g[3], g[7], g[11], ghost.playing[1], 0.f);
                sl->strays = bound_to(sl->actor, s) && off > 0.15f ? sl->strays + 1 : 0;
                if (sl->strays == 30) {
                    LOG("[coop] GEAR BIND IGNORED slot=%d %s: the game does not place the copy\n", s, sl->name);
                    sl->nobind = true;
                }
                if (wrist_of(want) && bone_pose(c, ghost.actor, wrist_of(want), wrist))
                    grip_stat(GS_HAND, distance((float[]){wrist[3], wrist[7], wrist[11]}, (float[]){put[3], put[7], put[11]}));
            }
            const bool engine = want && !sl->nobind && bind_gear(c, sl->actor, s, want, in[s].grip);
            const unsigned bound = engine ? want + 1000 : joint ? want : 0;  // (+1000: the game binds it)
            if (bound != sl->bone) {
                LOG("[coop] GEAR GRIP slot=%d %s bone=%u%s\n", s, sl->name, want, engine ? " engine" : bound ? "" : " off");
                sl->bone = bound;
            }
            if (real_blade(sl->name) && special_blade(sl->name)) blade_form(c, s, sl->actor, want);
            if (engine) continue;
            unbind_gear(sl->actor, s);
            float real[12];
            compose(g, in[s].m, real);  // where the sender's weapon is, on the ghost's body
            if (joint) {
                compose(bone, in[s].grip, at);
                // The joint keeps the weapon in the ghost's hand. When the ghost's pose differs from the sender's (a
                // clip that arrives late, a layer it does not mirror), that hand is somewhere else: a blade stays in
                // it, as the ghost holds it (a two-handed charge's clip came ~0.3 s late: in the air beside the ghost,
                // it looked dropped); other gear goes where it really is (a shield surfed on, a bow aimed on a layer).
                const float off = distance((float[]){at[3], at[7], at[11]}, (float[]){real[3], real[7], real[11]});
                float tr = 0;  // trace of Ra^T Rr, each column normalised (a scaled joint or copy keeps its angle)
                for (int k = 0; k < 3; k++) {
                    const float na = sqrtf(at[k] * at[k] + at[4 + k] * at[4 + k] + at[8 + k] * at[8 + k]);
                    const float nr = sqrtf(real[k] * real[k] + real[4 + k] * real[4 + k] + real[8 + k] * real[8 + k]);
                    if (na > 1e-6f && nr > 1e-6f)
                        tr += (at[k] * real[k] + at[4 + k] * real[4 + k] + at[8 + k] * real[8 + k]) / (na * nr);
                }
                const float turn = acosf(fminf(1.f, fmaxf(-1.f, (tr - 1.f) / 2.f))) * 57.2957795f;
                grip_stat(GS_VS_REAL, off + turn / 100.f);  // (m + degrees / 100)
                static uint64_t told_mat[COOP_GEAR_SLOTS];
                if (coop_diag() && frame - told_mat[s] > 300) {  // (diagnostic) the grip that would match the sender
                    told_mat[s] = frame;
                    float need[12];
                    relative(bone, real, need);
                    LOG("[coop] GRIPMAT slot=%d %s bone=%u off=%.3f turn=%.1f grip=(%.3f %.3f %.3f %.3f|%.3f %.3f %.3f %.3f|%.3f %.3f %.3f %.3f) "
                        "need=(%.3f %.3f %.3f %.3f|%.3f %.3f %.3f %.3f|%.3f %.3f %.3f %.3f)\n", s, sl->name, want, off, turn,
                        in[s].grip[0], in[s].grip[1], in[s].grip[2], in[s].grip[3], in[s].grip[4], in[s].grip[5],
                        in[s].grip[6], in[s].grip[7], in[s].grip[8], in[s].grip[9], in[s].grip[10], in[s].grip[11],
                        need[0], need[1], need[2], need[3], need[4], need[5], need[6], need[7], need[8], need[9], need[10],
                        need[11]);
                }
                // hysteresis: off the hand at 25 cm, back under 15 cm
                sl->loose = sl->loose ? off > 0.15f : off > 0.25f;
                if (sl->loose && !blade_name(sl->name)) memcpy(at, real, sizeof at);
                else if (!sl->loose)  // in the ghost's hand (or on its back), turned the way the sender's weapon is turned: even with
                    for (int k = 0; k < 12; k++)  // the same clips the ghost's wrist differs by up to ~50 degrees
                        if (k % 4 != 3) at[k] = real[k];  // (the game's own arm control: shield arm, IK)
            } else memcpy(at, real, sizeof at);
            control_mem_poke(sl->actor + 0x398, at, sizeof at);
            memcpy(sl->put, at, sizeof at);
        } else if (!sl->actor && sl->name[0] && !sl->off && request_slot < 0) request_slot = s;
    }
    uint64_t mgr = read_ptr(g_site.coop_heap_mgr);
    if (request_slot < 0 || carried.pending || ghost.pending || !mgr) return;
    float at[12];
    compose(g, in[request_slot].m, at);
    const float xyz[3] = {at[3], at[7], at[11]};
    if (!request(c, creator, mgr, xyz, gear_actor(carried.slot[request_slot].name), true)) {
        carried.slot[request_slot].off = true;
        return;
    }
    carried.pending = request_slot + 1;
    carried.deadline = frame + 600;
}

static void drain(void) {
    CoopNetEvent e;
    double now = now_ms();
    while (coop_net_pop(&e)) {
        if (e.type == COOP_NET_LEFT) {
            if (e.id == ghost.peer) { ghost.gone = true; ghost.recycle = true; }
            LOG("[coop] RX LEFT id=%u\n", e.id);
            continue;
        }
        if (e.type == COOP_NET_JOIN || e.id != ghost.peer) {
            if (e.id != ghost.peer) ghost.n = 0;  // (no interpolation across peers)
            if (e.type == COOP_NET_JOIN) LOG("[coop] RX JOIN id=%u\n", e.id);
            ghost.peer = e.id;
            if (e.type == COOP_NET_JOIN) continue;
        }
        if (ghost.gone) ghost.n = 0;  // (a returning peer starts a fresh history)
        if (ghost.n == SAMPLES) memmove(ghost.ring, ghost.ring + 1, --ghost.n * sizeof *ghost.ring);
        // Batched arrivals need distinct receive stamps so interpolation can traverse their samples.
        double ms = ghost.n ? fmax(now, ghost.ring[ghost.n - 1].ms + MIN_GAP_MS) : now;
        ghost.ring[ghost.n].ms = fmin(ms, now + DELAY_MS / 2);
        ghost.ring[ghost.n++].sample = e;
        ghost.last_ms = now;
        ghost.gone = false;
    }
    if (ghost.n && now - ghost.last_ms > STALE_MS) ghost.gone = true;
}

// Rendered DELAY_MS behind the newest pose: translation and rotation interpolated, no extrapolation.
// Rotation: the turn from p to q (q = R p) taken at constant speed, f of its angle about its axis; a ~180° turn
// between samples has no defined axis and keeps the newer.
static bool blend_rotation(float out[12], const float *p, const float *q, double f) {
    double r[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            r[i][j] = q[i * 4] * p[j * 4] + q[i * 4 + 1] * p[j * 4 + 1] + q[i * 4 + 2] * p[j * 4 + 2];
    double u[3] = {r[2][1] - r[1][2], r[0][2] - r[2][0], r[1][0] - r[0][1]};
    double s = sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]) / 2, c = (r[0][0] + r[1][1] + r[2][2] - 1) / 2;
    if (s < 1e-4 && c < 0) return false;
    double a = f * atan2(s, c), sa = sin(a), ca = cos(a);
    for (int k = 0; k < 3; k++) u[k] = s < 1e-4 ? 0 : u[k] / (2 * s);
    const double x[3][3] = {{0, -u[2], u[1]}, {u[2], 0, -u[0]}, {-u[1], u[0], 0}};  // [u]x
    for (int i = 0; i < 3; i++)  // Rodrigues: (cos a I + sin a [u]x + (1 - cos a) u u^T) p
        for (int j = 0; j < 3; j++) {
            double v = 0;
            for (int k = 0; k < 3; k++) v += ((i == k) * ca + sa * x[i][k] + (1 - ca) * u[i] * u[k]) * p[k * 4 + j];
            out[i * 4 + j] = (float)v;
        }
    return true;
}

static void blend_pose(float out[12], const float *p, const float *q, double f) {
    if (!blend_rotation(out, p, q, f)) memcpy(out, q, 12 * sizeof *out);
    for (int k = 3; k < 12; k += 4) out[k] = (float)(p[k] + f * (q[k] - p[k]));
}

static CoopNetEvent target_pose(void) {
    double t = now_ms() - DELAY_MS;
    unsigned i = ghost.n - 1;
    while (i && ghost.ring[i - 1].ms > t) i--;
    if (!i || ghost.ring[i].ms <= t) return ghost.ring[i].sample;
    double a = ghost.ring[i - 1].ms, b = ghost.ring[i].ms, f = b > a ? (t - a) / (b - a) : 1;
    const CoopNetEvent *p = &ghost.ring[i - 1].sample, *q = &ghost.ring[i].sample;
    CoopNetEvent out = *p;
    blend_pose(out.m, p->m, q->m, f);
    for (unsigned bank = 0; bank < COOP_CLIP_LAYERS; bank++) {
        CoopClip *clip = &out.clips[bank];
        const CoopClip *next = &q->clips[bank];
        if (clip->name[0] && !strcmp(clip->name, next->name) && next->frame >= clip->frame)
            clip->frame += (float)f * (next->frame - clip->frame);
    }
    if (p->has_gear && q->has_gear)
        for (unsigned s = 0; s < COOP_GEAR_SLOTS; s++) {
            if (!p->gear[s].name[0] || strcmp(p->gear[s].name, q->gear[s].name)) continue;
            blend_pose(out.gear[s].m, p->gear[s].m, q->gear[s].m, f);
            if (p->gear[s].bone && p->gear[s].bone == q->gear[s].bone)
                blend_pose(out.gear[s].grip, p->gear[s].grip, q->gear[s].grip, f);
        }
    return out;
}

// One remote ghost, on the game thread: spawn near Link, place it every update, remove it when the peer goes.
static void net_update(Cpu *c) {
    drain();
    uint64_t frame = framepace_game_frame();
    if (local.phase == FINISHED) return;
    if (framepace_title_ui() || framepace_loading_ui()) {
        forget_ghost("world exit");
        atomic_store_explicit(&observed_as, 0, memory_order_relaxed);
        gait.ms = 0;
        return;
    }
    if (framepace_paused()) return;
    uint64_t link = player();
    float m[12];
    if (!actor_calc(link) || !pose(link, m)) return;
    coop_world_update();
    if (link != ghost.link) { forget_ghost("Link changed"); ghost.link = link; gait.ms = 0; }
    float xyz[3] = {m[3], m[7], m[11]};
    CoopAnim anim = local_anim(link, m);
    CoopClip clips[COOP_CLIP_LAYERS] = {0};
    if (anim_bridge) {
        uint64_t as = read_ptr(link + 0x560);
        clips[0] = local_clip(as_track(as, 0, 0));
        // Upper track 1 overrides track 0 whenever it plays: bow aim/fire, and the weapon hold poses (WaitUpper,
        // MoveUpper, WaitAttentionUpper... with a one-handed weapon drawn; measured in 1.9.0 with ASDIAG).
        clips[1] = local_clip(as_track(as, 1, 1));
        // (a body action on track 0 - swing, guard, equip, jump - wins over a hold pose still on track 1)
        if (!clips[1].name[0] || (!upper_override(clips[1].name) && !locomotion_clip(clips[0].name)))
            clips[1] = local_clip(as_track(as, 1, 0));
        clips[2] = equip_clip(as_track(as, 2, 0));
        static unsigned diag_tick;
        if (coop_diag() && ++diag_tick % 120 == 0) as_diag(as);
        for (unsigned i = 0; i < COOP_CLIP_LAYERS; i++) {
            if (!strcmp(gait.last_clip[i], clips[i].name)) continue;
            if (clips[i].name[0]) LOG("[coop] CLIP TX t=%.1f bank=%u %s frame=%.2f\n", now_ms(), i,
                                      clips[i].name, clips[i].frame);
            strcpy(gait.last_clip[i], clips[i].name);
        }
        scan_gear(c, link, m);
        if (coop_diag()) actor_diag(link, m), xlink_diag(link);
    }
    coop_net_push(m, anim, clips);
    uint64_t creator = read_ptr(g_site.coop_actor_creator);
    if (ghost.state != GHOST_NONE && creator != ghost.creator) { forget_ghost("ActorCreator changed"); return; }
    bool log = ++ghost.updates % LOG_EVERY == 0;

    if (ghost.state == GHOST_ALIVE) {
        if (!is_actor(ghost.actor, link) || (ghost.updates % 30 == 0 && !listed(creator, ghost.actor))) {
            if (ghost.pending) { spawn_pieces(c, creator, frame, NULL); return; }  // (no piece left behind)
            if (gear_wake(c, frame)) return;
            if (!delete_pieces(c) || !delete_gear(c)) return;
            forget_ghost("ghost no longer listed/Calc");
            return;
        }
        for (int p = 0; p < PIECES; p++) {
            if (ghost.piece[p].actor && !is_named(ghost.piece[p].actor, link, piece_name(p))) {
                LOG("[coop] PIECE LOST %s\n", piece_name(p));
                ghost.piece[p].actor = 0;
                ghost.piece[p].off = true;
            }
        }
        float back[12];
        if (ghost.wrote && pose(ghost.actor, back)) {  // what the game made of last update's write
            float d[3] = {back[3] - ghost.put[3], back[7] - ghost.put[7], back[11] - ghost.put[11]};
            float e = sqrtf(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
            if (e > ghost.err_max) ghost.err_max = e;
        }
        if (ghost.gone || ghost.recycle) {
            if (ghost.pending) { spawn_pieces(c, creator, frame, NULL); return; }
            if (gear_wake(c, frame)) return;
            if (!delete_pieces(c) || !delete_gear(c) || !delete_actor(c, ghost.actor)) return;
            LOG("[coop] REMOVE update=%llu peer=%u silent_ms=%.0f\n", (unsigned long long)frame, ghost.peer,
                now_ms() - ghost.last_ms);
            forget_ghost("removed");
            if (ghost.gone) ghost.n = 0;
            return;
        }
    }
    if (ghost.state == GHOST_PENDING) {
        int r = wake(c, frame, &ghost.actor, false);
        if (r < 0) return;
        if (!r) { if (frame > ghost.deadline) fail("ghost confirmation timed out"); return; }
        ghost.state = GHOST_ALIVE;
        LOG("[coop] ALIVE update=%llu %s link=(%.3f,%.3f,%.3f) link_delta=%.3f\n", (unsigned long long)frame,
            test_actor, xyz[0], xyz[1], xyz[2], distance(xyz, ghost.link_at_spawn));
    }
    if (!ghost.n || ghost.gone) {
        if (log) {
            unsigned tx, rx;
            coop_net_counts(&tx, &rx);
            LOG("[coop] TRACK t=%.1f update=%llu link=(%.3f,%.3f,%.3f) link_yaw=%.2f tx=%u rx=%u ghost=none\n", now_ms(),
                (unsigned long long)frame, xyz[0], xyz[1], xyz[2], yaw_deg(m), tx, rx);
        }
        return;
    }
    CoopNetEvent remote = target_pose();
    const float *want = remote.m;
    float at[3] = {want[3], want[7], want[11]};
    if (ghost.state == GHOST_NONE) {
        uint64_t mgr = read_ptr(g_site.coop_heap_mgr);
        if (distance(at, xyz) >= RANGE_M || framepace_in_event() || !mgr || !listed(creator, link)) return;
        if (ghost.spawns == MAX_SPAWNS) { fail("ghost spawn limit reached"); return; }
        if (!request(c, creator, mgr, at, test_actor, false)) return;
        ghost.spawns++;
        ghost.state = GHOST_PENDING;
        ghost.creator = creator;
        ghost.deadline = frame + 600;
        memcpy(ghost.link_at_spawn, xyz, sizeof xyz);
        LOG("[coop] SPAWN update=%llu %s peer=%u target=(%.3f,%.3f,%.3f) link=(%.3f,%.3f,%.3f)\n",
            (unsigned long long)frame, test_actor, ghost.peer, at[0], at[1], at[2], xyz[0], xyz[1], xyz[2]);
        return;
    }
    if (ghost.state != GHOST_ALIVE || !is_actor(ghost.actor, link)) return;
    animate(c, remote.anim, remote.clips);
    float yaw = yaw_deg(want), step = fabsf(remainderf(yaw - ghost.yaw, 360.0f));
    double ms = now_ms();
    if (ghost.wrote) {
        ghost.yaw_steps++;
        ghost.yaw_still += step < 0.01f;
        if (step > ghost.yaw_step_max) ghost.yaw_step_max = step;
        if (ms > ghost.yaw_ms && step * 1000 / (ms - ghost.yaw_ms) > ghost.yaw_rate_max)
            ghost.yaw_rate_max = (float)(step * 1000 / (ms - ghost.yaw_ms));
    }
    ghost.yaw = yaw;
    ghost.yaw_ms = ms;
    ghost.wrote = control_mem_poke(ghost.actor + 0x398, want, sizeof remote.m);
    for (int p = 0; p < PIECES; p++)
        if (ghost.piece[p].actor) control_mem_poke(ghost.piece[p].actor + 0x398, want, sizeof remote.m);
    memcpy(ghost.put, want, sizeof remote.m);
    if (anim_bridge && !strcmp(test_actor, "CoopPlayer")) {
        if (!carried.pending) spawn_pieces(c, creator, frame, at);
        if (!remote.has_gear && coop_net_peer_gear(remote.gear) != ghost.peer) memset(remote.gear, 0, sizeof remote.gear);
        carry_gear(c, creator, frame, link, want, remote.gear);
    }
    if (ghost.updates % GRIP_EVERY == 0 && (grip_stats.n[GS_JOINT] || grip_stats.n[GS_TX_HAND])) {
        static const char *const kind[GS_KINDS] = {"joint", "hand", "tx_hand", "back", "vs_real"};
        char line[256];
        int len = 0;
        for (int k = 0; k < GS_KINDS; k++)
            if (grip_stats.n[k] && len < (int)sizeof line)
                len += snprintf(line + len, sizeof line - len, " %s=%.3f/%.3f/%u", kind[k], grip_stats.max[k],
                                grip_stats.sum[k] / grip_stats.n[k], grip_stats.n[k]);
        LOG("[coop] GRIP t=%.1f max/mean/n m%s\n", now_ms(), line);
        memset(&grip_stats, 0, sizeof grip_stats);
    }
    if (log) {
        unsigned tx, rx;
        coop_net_counts(&tx, &rx);
        const float *r = ghost.ring[ghost.n - 1].sample.m;
        LOG("[coop] TRACK t=%.1f update=%llu link=(%.3f,%.3f,%.3f) link_yaw=%.2f tx=%u rx=%u remote=(%.3f,%.3f,%.3f) "
            "ghost=(%.3f,%.3f,%.3f) readback_max=%.4f written=%d remote_yaw=%.2f ghost_yaw=%.2f yaw_step_max=%.3f "
            "yaw_rate_max=%.0f yaw_still=%u/%u\n", now_ms(), (unsigned long long)frame, xyz[0], xyz[1], xyz[2],
            yaw_deg(m), tx, rx, r[3], r[7], r[11], at[0], at[1], at[2], ghost.err_max, ghost.wrote, yaw_deg(r), yaw,
            ghost.yaw_step_max, ghost.yaw_rate_max, ghost.yaw_still, ghost.yaw_steps);
        ghost.err_max = ghost.yaw_step_max = ghost.yaw_rate_max = 0;
        ghost.yaw_steps = ghost.yaw_still = 0;
    }
}

// The frame's VFR update moves between guest threads; the bind pass runs on job threads: one of them at a time.
static int busy;

// Patched into ModelBindInfo::calc: the first bind of the frame also places the ghost's bound weapon copies, which
// the game itself does not bind (they are not in its pass), from the skeletons of this frame.
void rt_coop_bind_calc(Cpu *c) {
    static uint64_t done;
    uint64_t frame = framepace_game_frame();
    if (__atomic_load_n(&done, __ATOMIC_RELAXED) == frame || local.calling || ghost.state != GHOST_ALIVE) return;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;
    if (done != frame && !local.calling) {
        __atomic_store_n(&done, frame, __ATOMIC_RELAXED);
        for (int s = 0; s < COOP_GEAR_SLOTS; s++) {
            uint64_t a = carried.slot[s].actor, ignored;
            if (a && bound_to(a, s) && !call(c, NULL, g_site.coop_bind_calc, (uint64_t[]){bind_info[s], a}, 2, &ignored))
                break;
        }
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

void rt_coop_update(Cpu *c) {
    uint32_t thread = kernel_current_thread_handle();
    if (!thread) return;
    if (g_coop_local == 2) {
        // The frame's VFR update moves between guest threads (measured: 3 of them): once per update, never nested.
        static uint64_t last;
        uint64_t frame = framepace_game_frame();
        if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;
        if (frame != last && !local.calling) { last = frame; net_update(c); }
        __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
        return;
    }
    uint32_t owner = __atomic_load_n(&local.thread, __ATOMIC_RELAXED);
    if (!owner && __atomic_compare_exchange_n(&local.thread, &owner, thread, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        owner = thread;
    if (owner != thread || local.calling) return;
    uint64_t frame = framepace_game_frame();
    if (framepace_title_ui() || framepace_loading_ui()) {
        local.stable = 0;
        if (local.phase == PENDING || local.phase == WOKEN) fail("world exited before actor confirmation");
        return;
    }
    if (framepace_paused()) { local.stable = 0; return; }
    if ((local.phase == PENDING || local.phase == WOKEN) && frame > local.deadline) fail("actor confirmation timed out");
    uint64_t pi = read_ptr(g_site.player_info), link = pi ? read_ptr(pi + 0x60) : 0;
    float m[12], cache[3];
    if (!actor_calc(link) || !pose(link, m) || !control_mem_peek(pi + 0x88, cache, sizeof cache)) {
        local.stable = 0;
        return;
    }
    float xyz[3] = {m[3], m[7], m[11]};
    float error = distance(xyz, cache);
    if (!isfinite(error)) { local.stable = 0; return; }
    if (local.link != link) {
        if (local.phase == PENDING || local.phase == WOKEN) fail("Link changed before actor confirmation");
        local.link = link;
        local.stable = 0;
    }
    uint64_t now = plat_now_ns();
    if (!local.since) local.since = now, local.since_frame = frame;
    if (++local.samples == 120 && now > local.since) {
        LOG("[coop] CADENCE thread=%#x update=%llu %.2f updates/s\n", thread, (unsigned long long)frame,
            1.0e9 * (frame - local.since_frame) / (now - local.since));
        local.since = now;
        local.since_frame = frame;
        local.samples = 0;
    }
    LOG("[coop] POSE update=%llu xyz=(%.3f,%.3f,%.3f) rot=(%.4f,%.4f,%.4f;%.4f,%.4f,%.4f;%.4f,%.4f,%.4f) cache_error=%.4f\n",
        (unsigned long long)frame, xyz[0], xyz[1], xyz[2], m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], error);

    if (local.phase == FINISHED) return;
    uint64_t creator = read_ptr(g_site.coop_actor_creator);
    if (local.phase == WAIT_LINK) {
        if (local.stable < 30 && ++local.stable < 30) return;
        uint64_t mgr = read_ptr(g_site.coop_heap_mgr);
        if (error < 1.0f && !framepace_in_event() && mgr && listed(creator, link)) {
            LOG("[coop] READY thread=%#x update=%llu Link is listed and Calc\n", thread, (unsigned long long)frame);
            spawn_local(c, creator, mgr, xyz, frame);
        }
        return;
    }
    if (creator != local.creator) { fail("ActorCreator changed before actor confirmation"); return; }
    if (local.phase == PENDING) {
        if (wake(c, frame, &local.actor, false) == 1) local.phase = WOKEN;
        return;
    }
    if (!is_actor(local.actor, link) || !listed(creator, local.actor) || !pose(local.actor, m)) return;
    float actual[] = {m[3], m[7], m[11]};
    LOG("[coop] ALIVE update=%llu %s listed=1 state=Calc actor=(%.3f,%.3f,%.3f) distance=%.3f target_error=%.3f "
        "link=(%.3f,%.3f,%.3f) link_delta=%.3f\n", (unsigned long long)frame, test_actor, actual[0], actual[1], actual[2],
        distance(actual, xyz), distance(actual, local.target), xyz[0], xyz[1], xyz[2], distance(xyz, local.origin));
    local.phase = FINISHED;
}
