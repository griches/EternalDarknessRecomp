#ifndef ED_HLE_H
#define ED_HLE_H

#include "core/cpu.h"

// High-level-emulation intercept point.
//
// The dispatcher calls ppc_host_call(cpu, pc) before running compiled code for
// an address (see dolrecomp_call in the generated header). If a hook returns
// true, the compiled function for that address is skipped entirely and the host
// is expected to have produced the same observable effect (set return registers
// and advanced pc, typically to the link register).
//
void hle_install(CPUState* cpu);
// Skip the intro movies (or not) from the next boot state on: the launcher's
// New game without restarting the process.
void hle_set_skip_intro(bool on);
// The debug menu's Invincible (Aurora builds): the player's health never goes
// down. Available once the game's health setter is found at boot.
void hle_set_invincible(bool on);
bool hle_invincible(void);
bool hle_invincible_available(void);
// One-hit kills: any lower health for another character becomes 0.
void hle_set_one_hit_kills(bool on);
bool hle_one_hit_kills(void);
bool hle_one_hit_kills_available(void);
// Sanity (0 the game's own, 1 always full, 2 always empty), Infinite magick
// and Infinite stamina: the player's stat held at each pad read.
void hle_set_sanity_mode(int mode);
int hle_sanity_mode(void);
void hle_set_infinite_magick(bool on);
bool hle_infinite_magick(void);
void hle_set_infinite_stamina(bool on);
bool hle_infinite_stamina(void);
bool hle_stats_available(void);
// Unlimited ammo: no count of a carried thing goes down.
void hle_set_unlimited_ammo(bool on);
bool hle_unlimited_ammo(void);
bool hle_unlimited_ammo_available(void);
// The game's own debug displays (PAL): one at a time (0 none, 1..count), and
// the stamina meter the game never shows.
bool hle_debug_views_available(void);
int hle_debug_view_count(void);
const char* hle_debug_view_name(int view);
void hle_set_debug_view(int view);
int hle_debug_view(void);
void hle_set_stamina_meter(bool on);
bool hle_stamina_meter(void);
// Light around you: the game's own light on the player, in this colour (RGBA;
// 0 = off, the game's black).
void hle_set_player_light(u32 rgba);
u32 hle_player_light(void);
bool hle_player_light_available(void);
// Spawn enemy: another of a creature type alive in the area (the player's
// thread makes it at its next pad read), and the types there with how many
// of each (types/counts up to max; returns how many types).
bool hle_spawn_available(void);
void hle_spawn(int type);
int hle_area_creatures(int* types, int* counts, int max);
// Once a game frame, at VIFlush (Aurora builds): FPS in the title and the
// in-game menu. Needs the window, so with the GX thread the backend calls it on
// the main thread instead (dol_aurora_set_frame_hook).
void hle_frame_boundary(void);

// B2.1: dump MusyX API call counters (no-op unless ED_AUDIO_LOG is set).
void hle_audio_api_report(void);

// Configure the persistent slot-A card before hle_install. Failure leaves the
// old no-card behavior available so the game can still continue without saves.
bool hle_card_open(const char* path);
// A second card in slot B (after hle_card_open; without one the slot is empty).
bool hle_card_open_b(const char* path);
// Both slots.
void hle_card_close(void);

// Inject one queued asynchronous SDK completion callback into guest execution.
// The callback runs with a saved architectural context and returns through a
// host trampoline, matching an interrupt-driven SDK callback rather than
// recursively running it inside the intercepted CARD call.
bool hle_poll_callback(CPUState* cpu);
// True while a completion callback is queued or running.
bool hle_callback_pending(void);

// Quick state: callback queue and in-flight callback, DVD current directory,
// skip-intro progress and card mount, as a fixed-size blob. The hle_gx_* pair
// covers the windowed build's GX shortcut stages (size 0 headless);
// hle_gx_state_load(NULL) clears them for a state that has none.
size_t hle_state_size(void);
void hle_state_save(void* out);
void hle_state_load(const void* in);
// After a quick load, with guest memory in place: repairs a loaded game that
// an older build left stuck (disc streams waiting on a read that never comes).
void hle_state_loaded(CPUState* cpu);
size_t hle_gx_state_size(void);
void hle_gx_state_save(void* out);
void hle_gx_state_load(const void* in);

// Run the guest function fn to its return, from the host, on the game thread
// (a hook), with r3.. = args and f1, and every register as it was afterwards.
// False when it did not return within its budget (main.c).
bool hle_guest_call(CPUState* cpu, u32 fn, const u32* args, int count, double f1, u32* result);
// The same, abandoned after max_blocks (a query that must not hold the game).
bool hle_guest_call_within(CPUState* cpu, u32 fn, const u32* args, int count, double f1, u32* result,
                           u32 max_blocks);

#endif /* ED_HLE_H */
