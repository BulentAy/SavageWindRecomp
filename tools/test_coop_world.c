// Synthetic 1.9.0 manager and game-data buffers; exercise the game-thread bridge without game files.
#include <assert.h>
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/services/test_warp.c"
#include "../runtime/hle/coop_world.c"

GameSites g_site;
static uint8_t mem[0x5000];
static CoopWorld incoming, sent;
static bool enabled = true, host, event;

enum { ROOT = 0x8, WM = 0x100, ARRAY = 0x900, WX = 0xa00, TM = 0xb00,
       GD_ROOT = 0xc80, GD = 0xd00, PENDING = 0x2000, CURRENT = 0x2100,
       B_P = 0x2200, B_C = 0x2210, F_P = 0x2220, F_C = 0x2240, VP = 0x2300, VC = 0x2400,
       MOON_P = 0x3000, MOON_C = 0x3020, TIME_P = 0x3100, TIME_C = 0x3120,
       TIMER_P = 0x3140, TIMER_C = 0x3160, GET_P = 0x3200, GET_C = 0x3210 };

bool control_mem_peek(uint64_t addr, void *data, size_t n) {
    if (!addr || addr >= sizeof mem || n > sizeof mem - addr) return false;
    memcpy(data, mem + addr, n);
    return true;
}

bool control_mem_poke(uint64_t addr, const void *data, size_t n) {
    if (!addr || addr >= sizeof mem || n > sizeof mem - addr) return false;
    memcpy(mem + addr, data, n);
    return true;
}

bool framepace_in_event(void) { return event; }
bool coop_net_world(CoopWorld *world, bool *is_host) { *world = incoming; *is_host = host; return enabled; }
void coop_net_publish_world(const CoopWorld *world) { sent = *world; }

#define PUT(T, p, v) assert(control_mem_poke(p, &(T){v}, sizeof(T)))

static float real(unsigned p) { float v; assert(control_mem_peek(p, &v, 4)); return v; }

int main(void) {
    coop_world_reset();
    test_warp_reset();
    g_site.world_mgr = ROOT;
    PUT(uint64_t, ROOT, WM);
    PUT(uint32_t, WM + 0x5c0, 4);
    PUT(uint64_t, WM + 0x5c8, ARRAY);
    PUT(uint32_t, WM + 0x6b8, 1);
    PUT(uint8_t, WM + 0x7d9, 1);
    PUT(int, WM + 0x784, 3);
    PUT(uint64_t, ARRAY, TM);
    PUT(uint64_t, ARRAY + 24, WX);
    PUT(uint8_t, WX + 0x28, 5);
    PUT(uint8_t, TM + 0x14e, 1);
    PUT(float, TM + 0xb8, 110);
    PUT(float, TM + 0xc8, 245);
    PUT(uint32_t, TM + 0xd4, 1);
    sampled_manager = TM;
    game_data_site = GD_ROOT;
    PUT(uint64_t, GD_ROOT, GD);
    PUT(uint64_t, GD + 0xbd8, GD + 0xb00);
    PUT(uint64_t, GD + 0xbe0, GD + 0xb08);
    PUT(uint64_t, GD + 0xb00, PENDING);
    PUT(uint64_t, GD + 0xb08, CURRENT);
    PUT(uint32_t, PENDING + 8, 1);
    PUT(uint32_t, CURRENT + 8, 1);
    PUT(uint64_t, PENDING + 0x10, B_P);
    PUT(uint64_t, CURRENT + 0x10, B_C);
    PUT(uint64_t, B_P, MOON_P);
    PUT(uint64_t, B_C, MOON_C);
    PUT(uint64_t, MOON_P + 8, MOON_C);
    PUT(uint32_t, MOON_C + 0xc, crc32_of("WM_BloodyDay"));
    PUT(uint8_t, MOON_C + 0xb, 0x42);  // category bits must survive the update
    PUT(uint32_t, PENDING + 0x28, 2);
    PUT(uint32_t, CURRENT + 0x28, 2);
    PUT(uint64_t, PENDING + 0x30, F_P);
    PUT(uint64_t, CURRENT + 0x30, F_C);
    PUT(uint64_t, F_P, TIMER_P);
    PUT(uint64_t, F_P + 8, TIME_P);
    PUT(uint64_t, F_C, TIMER_C);
    PUT(uint64_t, F_C + 8, TIME_C);
    PUT(uint64_t, TIMER_P, VP);
    PUT(uint64_t, TIME_P, VP);
    PUT(uint64_t, TIMER_C, VC);
    PUT(uint64_t, TIME_C, VC);
    PUT(uint64_t, TIMER_P + 8, TIMER_C);
    PUT(uint64_t, TIME_P + 8, TIME_C);
    PUT(uint32_t, TIMER_C + 0x1c, crc32_of("WM_BloodyMoonTimer"));
    PUT(uint32_t, TIME_C + 0x1c, crc32_of("WM_Time"));
    PUT(uint64_t, VP + 0x88, GET_P);
    PUT(uint64_t, VC + 0x88, GET_C);
    PUT(uint32_t, GET_P, 0xbd401000);
    PUT(uint32_t, GET_C, 0xbd401800);
    PUT(uint32_t, GET_P + 4, 0xd65f03c0);
    PUT(uint32_t, GET_C + 4, 0xd65f03c0);

    host = true;
    coop_world_update();
    assert(sent.time == 110 && sent.moon_timer == 245 && sent.weather == 5 && sent.climate == 3 && sent.moon == 0);
    host = false;
    incoming = (CoopWorld){.received_ms = 1, .time = 240, .weather = 2, .climate = 6, .moon_timer = 12, .moon = 1};
    event = true;
    coop_world_update();
    assert(real(TM + 0xb8) == 110 && mem[MOON_C + 0xb] == 0x42);
    event = false;
    coop_world_update();
    assert(real(TM + 0xb8) == 240 && real(TIME_C + 0x18) == 240 && real(TIME_P + 0x10) == 240);
    assert(real(TM + 0xc8) == 12 && real(TIMER_C + 0x18) == 12 && real(TIMER_P + 0x10) == 12);
    assert(mem[MOON_C + 0xb] == 0x43 && mem[MOON_P + 0x10] == 1);
    assert(mem[WM + 0x794] == 0);  // no weather request in a different climate
    incoming.climate = 3;
    incoming.time = 240.5f;
    coop_world_update();
    assert(real(TM + 0xb8) == 240 && mem[WM + 0x7d1] == 2 && mem[WM + 0x794] == 4);
    PUT(uint8_t, WM + 0x7d6, 1);
    incoming.weather = 4;
    coop_world_update();
    assert(mem[WM + 0x7d1] == 2);  // demo weather wins
    enabled = false;
    incoming.time = 350;
    coop_world_update();
    assert(real(TM + 0xb8) == 240);
    puts("co-op world: host sample, clock drift, both moon flags/buffers, climate, demo and disabled passed");
}
