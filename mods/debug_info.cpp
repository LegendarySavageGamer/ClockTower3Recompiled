// Debug panel (F2): live game state - room, player health, panic, Alyssa's position.
// Test aid: with the environment variable CT3_WATCH=1 the same values are logged every second.
#include "ct3_mod.h"
#include <cstdio>
#include <cstdlib>

CT3_MOD(debug_info) {
    // research aid: with CT3_WATCH, dump the event-script blobs (ActData pointers) on scene changes
    if (getenv("CT3_WATCH")) ct3::on_scene_change([](int from, int to) {
        ct3::u32 sz = 0, act = ct3::symbol("ActData", &sz);
        if (!act) return;
        char name[64]; snprintf(name, sizeof name, "scripts_scene%d.bin", to);
        FILE* f = fopen(name, "wb"); if (!f) return;
        for (ct3::u32 i = 0; i < sz / 4; i++) {
            ct3::u32 p = ct3::get<ct3::u32>(act + 4 * i);
            fwrite(&p, 4, 1, f);
        }
        fwrite(ct3::ptr(0), 1, 0x02000000, f);        // whole RAM after the pointer table, for offline decoding
        fclose(f);
        ct3::log("watch: scene %d -> %d, scripts dumped to %s", from, to, name);
    });
    ct3::on_frame([] {
        using namespace ct3::game;
        int sc = scene(), nx = next_scene(), ps = player_slot();
        std::string room = room_code(sc);
        ct3::game::Vec3 p = position(ps);
        float x = p.x, y = p.y, z = p.z;
        char b[200];
        snprintf(b, sizeof b, "scene %d (0x%X)%s%s%s", sc, sc, room.empty() ? "" : "   room ", room.c_str(), nx != sc && nx > 0 ? "   (loading next)" : "");
        ct3::debug_line(b);
        snprintf(b, sizeof b, "player slot %d   HP %d", ps, hp(ps));
        ct3::debug_line(b);
        snprintf(b, sizeof b, "panic mode %d   type %d   gauge %.1f", panic_mode(), panic_type(), panic_gauge(panic_type()));
        ct3::debug_line(b);
        snprintf(b, sizeof b, "Alyssa  x %.1f   y %.1f   z %.1f", x, y, z);
        ct3::debug_line(b);
        static int n = 0;
        static const bool watch = getenv("CT3_WATCH") != nullptr;
        if (watch && (n % 30) == 29) {   // raw dump of the player's Character entry (research)
            static FILE* f = fopen("watch_char.bin", "wb");
            if (f) { fwrite(ct3::ptr(character(ps)), 1, 1408, f); fflush(f); }
        }
        if (watch && (++n % 30) == 0)
            ct3::log("watch: scene %d room %s next %d | slot %d hp %d | panic mode %d type %d gauges %.2f %.2f %.2f %.2f | pos %.1f %.1f %.1f",
                     sc, room.c_str(), nx, ps, hp(ps), panic_mode(), panic_type(), panic_gauge(0), panic_gauge(1), panic_gauge(2),
                     panic_gauge(3), x, y, z);
    });
}
