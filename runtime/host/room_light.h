#pragma once
// Dynamic lights (room_light.c): the rooms' lamps, with moving shadows.
#include <stdbool.h>
#include <stdint.h>

#include "cpu/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

// From hle.c, each time the game sets its camera: the player's room (0: not
// known), which of the room's light sets is on (-1: not known) and the game's
// frame.
// Before it: candles in place of the lamps (res/candles.bin), by moving the
// lamps' own points in the rooms in memory. areas: the guest's two loaded rooms (0: not known).
void room_candles(CPUState* cpu, uint32_t areas);
// Spells (with Dramatic, in every room with lamps): the light the game
// itself has for a cast becomes one with shadows. Before room_light_camera with
// each camera; id 0: none now, the last one fades where it was.
enum { ROOM_SPELL_WAYS = 16 };
typedef struct {
    uint32_t id;
    float at[3], color[3];  // the caster's feet; the game's colour, 0-1
    float power;            // 1: as strong as a circle's
    float free[ROOM_SPELL_WAYS];  // how far it is to a wall each way round, from +x to +y
    bool cast;              // the circle is done, the spell goes off
} RoomSpell;
bool room_light_spells(uint32_t room);  // whether they are lit there now
// The alpha that marks a game's light as ours to give: the relit shaders leave it out (kOurs in room_light.hpp).
#define ROOM_LIGHT_OURS 0xA5u
bool room_light_spell(const RoomSpell* spell);  // false: not yet, the one before still fades
void room_light_camera(uint32_t room, int set, unsigned long long frame);
// Whether there is a res/surface.bin: only then has the menu the option for it.
bool room_light_has_surfaces(void);

#ifdef __cplusplus
}
#endif
