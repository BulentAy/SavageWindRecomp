// Synthetic host driver; tools/test_coop_net.py supervises two copies and the relay.
#include "coop_net.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void pause_ms(unsigned ms) {
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&delay, NULL);
}

static void pose(float m[12], int peer, int seq) {
    const float v[12] = {0, 0, 1, peer * 10000 + seq, 0, 1, 0, -seq * 0.5f, -1, 0, 0, peer + 0.25f};
    memcpy(m, v, sizeof v);
}

static CoopGear sword(int peer) {
    CoopGear g = {.m = {0, 0, 1, -0.32f, 0, 1, 0, 0.82f, -1, 0, 0, 0.25f * peer}};
    snprintf(g.name, sizeof g.name, "Weapon_Sword_%03d", peer);
    return g;
}

static int wire(void) {
    assert(coop_net_start("cd57b23fa4bbad65"));
    for (int i = 0; !coop_net_connected() && i < 700; i++) pause_ms(10);
    assert(coop_net_connected());
    puts("authenticated");
    assert(getchar() == '\n'); // don't drain until the server has sent its burst
    for (int i = 0; coop_net_connected() && i < 300; i++) pause_ms(10);
    assert(!coop_net_connected()); // the oversized record ends the session
    CoopNetEvent event;
    assert(coop_net_pop(&event) && event.type == COOP_NET_JOIN && event.id == 9);
    int poses = 0;
    bool left = false;
    while (coop_net_pop(&event)) {
        assert(!left && event.id == 9);
        if (event.type == COOP_NET_LEFT) left = true;
        else {
            const float expected[] = {1, 0, 0, 123.5f, 0, 1, 0, -24, 0, 0, 1, 8.25f};
            assert(event.type == COOP_NET_POSE && !memcmp(event.m, expected, sizeof expected));
            assert((int)event.anim == (poses == 0 ? 104 : 0));
            poses++;
        }
    }
    assert(left && poses > 0 && poses < 48);
    coop_net_stop();
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!strcmp(argv[1], "wire")) return wire();
    if (!strcmp(argv[1], "refuse")) {
        assert(coop_net_start("cd57b23fa4bbad65"));
        pause_ms(800);
        assert(!coop_net_connected());
        coop_net_stop();
        return 0;
    }
    if (!strcmp(argv[1], "off")) {
        assert(!coop_net_start("cd57b23fa4bbad65") && !coop_net_connected());
        CoopNetEvent event;
        assert(!coop_net_pop(&event));
        return 0;
    }
    int me = atoi(argv[1]), other = 3 - me;
    assert(me == 1 || me == 2);
    assert(coop_net_start("cd57b23fa4bbad65"));
    CoopGear worn[COOP_GEAR_SLOTS] = {[1] = sword(me)}, seen[COOP_GEAR_SLOTS];
    coop_net_set_gear(worn);
    for (int round = 1; round <= 2; round++) {
        for (int i = 0; !coop_net_connected() && i < 1000; i++) pause_ms(10);
        assert(coop_net_connected());
        int seq = 0, last = -1, received = 0, goal = round == 1 ? 100 : 3;
        uint32_t id = 0;
        bool world_synced = false;
        for (int tick = 0; tick < 2400; tick++) {
            CoopWorld state;
            bool host;
            if (coop_net_world(&state, &host)) {
                if (host) {
                    const CoopWorld sample = {.time = 77.25f, .weather = 7, .climate = 63, .moon_timer = 41.5f, .moon = 1};
                    coop_net_publish_world(&sample);
                    world_synced = true;
                } else if (state.received_ms) {
                    assert(state.time == 77.25f && state.weather == 7 && state.climate == 63);
                    assert(state.moon_timer == 41.5f && state.moon == 1);
                    world_synced = true;
                }
            }
            CoopNetEvent event;
            while (coop_net_pop(&event)) {
                if (event.type == COOP_NET_JOIN) {
                    assert(!id && event.id);
                    id = event.id;
                } else if (event.type == COOP_NET_LEFT) {
                    assert(event.id == id && received >= goal);
                    id = 0;
                    if (round == 1) goto disconnected;
                } else {
                    assert(event.type == COOP_NET_POSE && id && event.id == id);
                    int sample = (int)event.m[3] - other * 10000;
                    float expected[12];
                    pose(expected, other, sample);
                    assert(sample > last && !memcmp(expected, event.m, sizeof expected));
                    assert((int)event.anim == 101 + sample % 11);
                    char clip[64];
                    snprintf(clip, sizeof clip, "CoopClip_Move_%d", sample % 3);
                    assert(!strcmp(event.clips[0].name, clip) && event.clips[0].frame == (float)sample + 0.5f);
                    if (sample > 1) {
                        assert(!strcmp(event.clips[1].name, "CoopClip_MoveAttentionUpper_4"));
                        assert(event.clips[1].frame == (float)sample + 0.25f);
                        assert(!!event.clips[2].name[0] == !!(sample % 2));
                    }
                    if (sample > 1) {
                        assert(event.has_gear && !event.gear[0].name[0] && !event.gear[2].name[0]);
                        assert(event.gear[3].m[3] == (float)(sample % 20) / 16.0f);
                        assert(event.gear[3].bone == 34 && event.gear[3].grip[3] == event.gear[3].m[3]);
                    }
                    last = sample;
                    if (++received == goal) {
                        unsigned tx, rx;
                        coop_net_counts(&tx, &rx);
                        assert(tx > 0 && rx >= (unsigned)received);
                        CoopGear expected = sword(other);
                        assert(coop_net_peer_gear(seen) == id && !seen[0].name[0] && !seen[2].name[0]);
                        assert(!strcmp(seen[1].name, expected.name) && !memcmp(seen[1].m, expected.m, sizeof expected.m));
                        printf("round=%d exact=%d\n", round, received);
                    }
                }
            }
            if (tick % 12 == 0 && coop_net_connected()) {
                float matrix[12];
                pose(matrix, me, ++seq);
                CoopClip clips[COOP_CLIP_LAYERS] = {{.frame = (float)seq + 0.5f},
                    {.name = "CoopClip_MoveAttentionUpper_4", .frame = (float)seq + 0.25f}};
                snprintf(clips[0].name, sizeof clips[0].name, "CoopClip_Move_%d", seq % 3);
                if (seq % 2) clips[2] = (CoopClip){"CoopClip_WeaponEquipOff_3", (float)seq};
                for (int s = 3; s < COOP_GEAR_SLOTS; s++) {
                    worn[s] = sword(me);
                    worn[s].m[3] = (float)(seq % 20) / 16.0f;
                    worn[s].bone = s == 3 ? 34 : 50;  // (a hand item travels against its wrist)
                    memcpy(worn[s].grip, worn[s].m, sizeof worn[s].grip);
                }
                coop_net_set_gear(worn);
                assert(coop_net_push(matrix, 101 + seq % 11, clips));
            }
            if (round == 2 && received >= goal && seq >= 12) {
                assert(world_synced);
                coop_net_stop();
                assert(!coop_net_connected() && !coop_net_push((float[12]){0}, 0, NULL));
                assert(coop_net_start("cd57b23fa4bbad65"));
                assert(!coop_net_pop(&event));
                coop_net_stop();
                return 0;
            }
            pause_ms(10);
        }
        assert(!"timed out waiting for relay traffic or disconnect");
    disconnected:
        assert(world_synced && !coop_net_connected());
        CoopWorld cleared;
        bool host;
        assert(!coop_net_world(&cleared, &host) && !cleared.received_ms && !host);
        puts("disconnected");
    }
    return 1;
}
