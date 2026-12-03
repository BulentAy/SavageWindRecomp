// World manager layout facts for the checked 1.9.0 build: Savage Wind weather.c/test_warp.c and
// dorianskyfr/BOTW-COOP-mod NOTES.md §§5.21, 5.22 and 5.45. No reference code used.
#include "coop.h"
#include "coop_net.h"
#include "control_mem.h"
#include "framepace.h"
#include "game_sites.h"
#include "hle.h"

#include <math.h>

bool coop_world_clock(uint64_t tm, const CoopWorld *target, CoopWorld *local, bool seed);

static uint64_t last_seed;

RT_ON_RESET(coop_world_reset) { last_seed = 0; }

void coop_world_update(void) {
    CoopWorld target;
    bool host;
    if (!coop_net_world(&target, &host) || framepace_in_event()) return;
    if (!host) last_seed = 0;
    if (!host && !target.received_ms) return;
    bool seed = host && target.received_ms && target.received_ms != last_seed;
    uint64_t wm = 0, managers = 0, tm = 0, weather_mgr = 0;
    uint32_t stage, count;
    uint8_t ready, weather, demo;
    int climate;
    if (!control_mem_peek(g_site.world_mgr, &wm, sizeof wm) || !wm ||
        !control_mem_peek(wm + 0x7d9, &ready, 1) || !ready ||
        !control_mem_peek(wm + 0x6b8, &stage, 4) || stage != 1 ||  // MainField, not shrines or title
        !control_mem_peek(wm + 0x5c0, &count, 4) || count < 4 || count > 32 ||
        !control_mem_peek(wm + 0x5c8, &managers, 8) || !managers ||
        !control_mem_peek(managers, &tm, 8) || !tm) return;
    CoopWorld local = {.weather = -1, .climate = -1, .moon = -1, .moon_timer = -1};
    if (!coop_world_clock(tm, host && !seed ? NULL : &target, &local, seed)) return;
    if (seed) last_seed = target.received_ms;
    if (control_mem_peek(wm + 0x784, &climate, 4) && climate >= 0 && climate < 64) local.climate = climate;
    if (control_mem_peek(managers + 24, &weather_mgr, 8) && weather_mgr &&
        control_mem_peek(weather_mgr + 0x28, &weather, 1) && weather < 9 &&
        control_mem_peek(wm + 0x7d6, &demo, 1) && !demo) {
        local.weather = weather;
        if ((!host || seed) && local.climate >= 0 && target.climate == local.climate && target.weather >= 0) {
            uint8_t want = (uint8_t)target.weather;
            int32_t timer = 4;
            if (control_mem_poke(wm + 0x7d1, &want, 1) && control_mem_poke(wm + 0x794, &timer, 4)) {
                local.weather = want;
                if (weather != want) LOG("[coop] Weather %u -> %u (climate %d)\n", weather, want, climate);
            }
        }
    }
    if (host) coop_net_publish_world(&local);
}
