// Cheats (MODS section of PC SETTINGS). Off by default.
//   Infinite health: Alyssa's HP (Character[player] +1316, the field PlayerDamage subtracts
//                    from) is put back to the highest value seen since the option was enabled.
//   No panic gauge (experimental): the panic gauges (PanicInfoData +4..) are held at zero, so
//                    PanicSet's increments never accumulate.
#include "ct3_mod.h"
#include <algorithm>

CT3_MOD(cheats) {
    static bool inf_hp = false, no_panic = false;
    ct3::option_toggle("cheats.infinite_health", "Infinite health", &inf_hp);
    ct3::option_toggle("cheats.no_panic", "No panic gauge (experimental)", &no_panic);
    ct3::on_frame([] {
        using namespace ct3::game;
        static int max_hp = 0;
        int slot = player_slot();
        if (inf_hp) {
            int h = hp(slot);
            max_hp = std::max(max_hp, h);
            if (h > 0 && h < max_hp) set_hp(slot, max_hp);
        } else max_hp = 0;
        if (no_panic) for (int t = 0; t < 11; t++) if (panic_gauge(t) != 0.0f) set_panic_gauge(t, 0.0f);
    });
}
