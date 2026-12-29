// Dynamic lights (Options > Graphics): the rooms' lamps as real light, with
// shadows that move. The disc has each room's light painted into light maps;
// res/room_lights.bin has, for each room, the lamps of its own light grid
// (area + 0x70) with the strength and reach that give the painted light back,
// worked out once from the room files, and what light is left without a lamp
// (the light that bounces about) as a coarse grid of colours.
//   Moving shadows: the painted light stays, less what a body blocks.
//   Dramatic: Fully dynamic with deeper shade, stronger lamps and light in the air.
//   Fully dynamic: the lamps in its place, in the rooms where they explain it
//   well enough (each says which); the others get moving shadows.
// A room can have three paints: 0 as it is; 1 the flash of lightning or a bomb,
// whose lamps stand outside the windows and are in the same table, marked, dark
// until then (so are flames the paint has no lamp for, but in Dramatic); 2 with the power out, a table of its own.
// The renderer does the light (Aurora's gfx/room_light.cpp).
// ED_ROOM_LIGHT_LOG=1: each room as it comes. ED_ROOM_LIGHT_MODE=2: fully
// dynamic in every room with lamps, for a run. ED_ROOM_LIGHT_FILE, ED_CANDLES_FILE: another table.
#include "host/room_light.h"

#include "host/frontend.h"
#include "host/settings.h"

#ifdef ED_AURORA
#include "gxruntime/aurora_backend.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KITCHEN 0x46u
enum { kFloats = 20, kMaxLamps = 64, kMaxGlass = 48, kMaxSoft = 720, kFire = 10, kFlame = 64, kFlash = 128, kExtra = 512, kCandle = 1024, kSpell = 2048, kLevel = 4096, kPool = 1 << 18 };

typedef struct {
    uint32_t id, set, best, lamps, glass, dim[3];
    float lo[3], step[3], top;
} RoomHead;  // then the lamps, the glass and the grid

static uint8_t* g_file;
static size_t g_size;

static void load(void) {
    char path[1024];
    const char* own = getenv("ED_ROOM_LIGHT_FILE");
    if (own != NULL)
        snprintf(path, sizeof path, "%s", own);
    else
        frontend_res_file("room_lights.bin", path, sizeof path);
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "[room-light] no %s: the rooms keep their painted light\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    rewind(f);
    uint8_t* data = size > 12 ? malloc((size_t)size) : NULL;
    if (data != NULL && fread(data, 1, (size_t)size, f) == (size_t)size && memcmp(data, "EDRL\2\0\0\0", 8) == 0) {
        g_file = data;
        g_size = (size_t)size;
    } else {
        fprintf(stderr, "[room-light] %s is not a file of this version\n", path);
        free(data);
    }
    fclose(f);
}

// The room's part of the file, NULL if it has none (or the file is cut short).
static const RoomHead* find(uint32_t room, uint32_t set) {
    if (g_file == NULL)
        return NULL;
    uint32_t count;
    memcpy(&count, g_file + 8, 4);
    size_t at = 12;
    for (uint32_t i = 0; i < count && at + sizeof(RoomHead) <= g_size; i++) {
        const RoomHead* h = (const RoomHead*)(g_file + at);
        if (h->lamps > kMaxLamps || h->glass > kMaxGlass || h->dim[0] - 2u > 62u || h->dim[1] - 2u > 62u ||
            h->dim[2] - 2u > 62u || h->dim[0] * h->dim[1] * h->dim[2] > kMaxSoft)
            return NULL;
        at += sizeof *h + (h->lamps * kFloats + h->glass * 6u + h->dim[0] * h->dim[1] * h->dim[2]) * 4u;
        if (at > g_size)
            return NULL;
        if (h->id == room && h->set == set)
            return h;
    }
    return NULL;
}

// res/candles.bin: for each room how far to move some of its points and texture
// places, {halfword from the start of the points, by}, and the flames, {lamp of
// the first table, kOwn or kUnlit, place}. Nothing of the disc's is in it: that
// these are the points it means, and whether they are moved, checksums tell.
enum { kOwn = 254, kUnlit = 255 };  // a small light of its own; none
typedef struct {
    uint32_t id, size, moves, flames;  // size: bytes from the points to the end of what is changed
    uint32_t disc[2], candle[2];       // sum_of the first kFew and of all, as on the disc and moved
} CandleRoom;
typedef struct {
    uint32_t half;
    int32_t by;
} Move;
typedef struct {
    uint32_t lamp;
    float at[3];
} Flame;
static uint8_t* g_candles;
static size_t g_candles_size;

// res/surface.bin: how the rooms' surfaces are, bumps, shine and metal, beside
// their pictures. In the whole mansion and the church's hall (103): elsewhere
// they stay flat. The file is made from the game's pictures, so it is not in the
// repository; without it there is no surface detail, nor the option for it.
// ED_SURFACE_FILE: another file; ED_SURFACE=<depth>,<shine>,<hollows>.
static bool surface_room(uint32_t room) {
    static const uint16_t kRooms[][2] = {{67, 72}, {77, 78}, {80, 81}, {84, 84}, {86, 87}, {89, 89}, {96, 96}, {103, 103},
                                         {236, 239}, {241, 259}, {1243, 1243}, {1248, 1248}, {1253, 1253}, {1255, 1255}, {1257, 1257}};
    for (size_t i = 0; i < sizeof kRooms / sizeof kRooms[0]; i++)
        if (room >= kRooms[i][0] && room <= kRooms[i][1])
            return true;
    return false;
}

// A file that stays as it is for the whole run: read piece by piece as it is used.
static uint8_t* lasting_file(const char* path, size_t* size) {
#ifdef _WIN32
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return NULL;
    LARGE_INTEGER n;
    uint8_t* data = NULL;
    HANDLE map = GetFileSizeEx(f, &n) && n.QuadPart > 16 ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    if (map != NULL) {
        data = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(map);
    }
    CloseHandle(f);
    *size = data != NULL ? (size_t)n.QuadPart : 0;
    return data;
#else
    FILE* f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    rewind(f);
    uint8_t* data = n > 16 ? malloc((size_t)n) : NULL;
    if (data != NULL && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = data != NULL ? (size_t)n : 0;
    return data;
#endif
}

static void surface_path(char* path, size_t size) {
    const char* own = getenv("ED_SURFACE_FILE");
    if (own != NULL)
        snprintf(path, size, "%s", own);
    else
        frontend_res_file("surface.bin", path, size);
}

bool room_light_has_surfaces(void) {
    static int there = -1;
    if (there < 0) {
        char path[1024];
        surface_path(path, sizeof path);
        FILE* f = fopen(path, "rb");
        there = f != NULL;
        if (f != NULL)
            fclose(f);
    }
    return there != 0;
}

static void surface_detail(uint32_t room, int mode, float out[4]) {
    static bool loaded = false, there = false;
    static float like[3] = {1.0f, 1.0f, 1.0f};
    memset(out, 0, 4 * sizeof out[0]);
    if (!g_settings.surface_detail || mode != 3 || !surface_room(room))
        return;
    if (!loaded) {
        loaded = true;
        char path[1024];
        surface_path(path, sizeof path);
        const char* tune = getenv("ED_SURFACE");
        if (tune != NULL)
            sscanf(tune, "%f,%f,%f", &like[0], &like[1], &like[2]);
        size_t size;
        const uint8_t* data = lasting_file(path, &size);
        if (data == NULL)
            return;
        dol_aurora_set_surfaces(data, size);  // the renderer's from here on
        there = true;
    }
    if (there)
        memcpy(out, like, sizeof like);
}

static const CandleRoom* find_candles(uint32_t room) {
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        char path[1024];
        const char* own = getenv("ED_CANDLES_FILE");
        if (own != NULL)
            snprintf(path, sizeof path, "%s", own);
        else
            frontend_res_file("candles.bin", path, sizeof path);
        FILE* f = fopen(path, "rb");
        if (f == NULL)
            return NULL;
        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        rewind(f);
        uint8_t* data = size > 12 ? malloc((size_t)size) : NULL;
        if (data != NULL && fread(data, 1, (size_t)size, f) == (size_t)size && memcmp(data, "EDCN\3\0\0\0", 8) == 0) {
            g_candles = data;
            g_candles_size = (size_t)size;
        } else
            free(data);
        fclose(f);
    }
    if (g_candles == NULL)
        return NULL;
    uint32_t count;
    memcpy(&count, g_candles + 8, 4);
    size_t at = 12;
    for (uint32_t i = 0; i < count && at + sizeof(CandleRoom) <= g_candles_size; i++) {
        const CandleRoom* c = (const CandleRoom*)(g_candles + at);
        const Move* m = (const Move*)(c + 1);
        if (c->size > 0x200000u || c->moves > 65536u || c->flames > kMaxLamps)
            return NULL;
        at += sizeof *c + c->moves * sizeof(Move) + c->flames * sizeof(Flame);
        if (at > g_candles_size)
            return NULL;
        for (uint32_t k = 0; k < c->moves; k++)
            if (m[k].half >= c->size / 2u)
                return NULL;
        if (c->id == room)
            return c;
    }
    return NULL;
}

static const Flame* flames_of(const CandleRoom* c) {
    return (const Flame*)((const Move*)(c + 1) + c->moves);
}

static bool in_ram(uint32_t address, uint32_t size) {
    return (address & 3u) == 0u && address >= 0x80003000u && address < 0x81800000u && size <= 0x81800000u - address;
}

enum { kFew = 16 };  // enough to tell that these are not the points

// FNV-1a over the first `count` halfwords that are to be moved, as they are now.
static uint32_t sum_of(CPUState* cpu, uint32_t points, const CandleRoom* c, uint32_t count) {
    const Move* m = (const Move*)(c + 1);
    uint32_t sum = 0x811C9DC5u;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t v = mem_read16(cpu, points + m[i].half * 2u);
        sum = (sum ^ (v & 255u)) * 0x01000193u;
        sum = (sum ^ (v >> 8)) * 0x01000193u;
    }
    return sum;
}

// 1: every lamp is as the disc has it, 2: every one a candle, 0: not these points.
static int points_are(CPUState* cpu, uint32_t points, const CandleRoom* c) {
    const uint32_t few = sum_of(cpu, points, c, c->moves < kFew ? c->moves : kFew);
    if (few != c->disc[0] && few != c->candle[0])
        return 0;
    const uint32_t all = sum_of(cpu, points, c, c->moves);
    return few == c->disc[0] && all == c->disc[1] ? 1 : few == c->candle[0] && all == c->candle[1] ? 2 : 0;
}

static bool g_lit[2];
static uint32_t g_lit_room[2];

void room_candles(CPUState* cpu, uint32_t areas) {
    static uint32_t s_points[2], s_from[2], s_room[2], s_wait[2];
    const bool want = g_settings.candles && g_settings.room_light == 3;
    for (uint32_t slot = 0; slot < 2u; slot++) {
        g_lit[slot] = false;
        const uint32_t area = areas != 0u ? mem_read32(cpu, areas + 12u + 4u * slot) : 0u;
        if (!in_ram(area, 0x8148u) || mem_read8(cpu, area + 0x8142u) == 0u || mem_read8(cpu, area + 0x8143u) == 0u) {
            s_points[slot] = 0;
            continue;
        }
        const uint32_t room = mem_read16(cpu, area + 0x8140u);
        const CandleRoom* c = find_candles(room);
        if (c == NULL) {
            s_points[slot] = 0;
            continue;
        }
        if (s_points[slot] != 0u && mem_read32(cpu, area + s_from[slot]) != s_points[slot])
            s_points[slot] = s_wait[slot] = 0;  // loaded again, elsewhere
        if (room != s_room[slot]) {
            s_room[slot] = room;
            s_points[slot] = s_wait[slot] = 0;
        }
        if (c->moves == 0u) {  // flames alone: the lamps are bowls
            g_lit[slot] = want;
            g_lit_room[slot] = room;
            continue;
        }
        int is = s_points[slot] != 0u ? points_are(cpu, s_points[slot], c) : 0;
        if (is == 0 && s_wait[slot]-- == 0u) {
            s_points[slot] = 0;
            s_wait[slot] = 30;  // not found: not every frame
            for (uint32_t at = 0; at < 0x8140u && is == 0; at += 4u) {
                const uint32_t p = mem_read32(cpu, area + at);
                if (in_ram(p, c->size) && (is = points_are(cpu, p, c)) != 0) {
                    s_points[slot] = p;
                    s_from[slot] = at;
                    if (getenv("ED_ROOM_LIGHT_LOG") != NULL)
                        fprintf(stderr, "[room-light] room %u: points at %08X, area + %X\n", room, p, at);
                }
            }
            if (is != 0)
                s_wait[slot] = 0;
        }
        if (is == 0)
            continue;
        if (is != (want ? 2 : 1)) {
            const Move* m = (const Move*)(c + 1);
            for (uint32_t i = 0; i < c->moves; i++) {
                const uint32_t at = s_points[slot] + m[i].half * 2u;
                mem_write16(cpu, at, (uint16_t)(mem_read16(cpu, at) + (uint32_t)(want ? m[i].by : -m[i].by)));
            }
        }
        g_lit[slot] = want;
        g_lit_room[slot] = room;
    }
}

// A flame's light for itself: a slow breath, a flutter, now and then a dip.
static float flicker(double at) {
    const float dip = (float)(sin(at * 1.7) * sin(at * 2.9 + 1.1));
    const float level = 0.10f * (float)sin(at * 7.3) + 0.08f * (float)sin(at * 12.1 + 1.3) + 0.06f * (float)sin(at * 23.7 + 0.4);
    return 1.0f + level * 1.3f - 0.22f * (dip > 0.45f ? dip - 0.45f : 0.0f) / 0.55f;
}

// A lamp that is a candle now: its light at the flame, a candle's colour.
static void to_candle(float* lamp, const float at[3], double t) {
    const float level = flicker(t);
    const float grey = 0.299f * lamp[4] + 0.587f * lamp[5] + 0.114f * lamp[6];
    static const float kWarm[3] = {1.50f, 0.86f, 0.33f};
    for (int c = 0; c < 3; c++) {
        lamp[4 + c] = grey * kWarm[c] * level;
        lamp[16 + c] = at[c];
        // Nothing of the candle is in its own light.
        const float lo = at[c] - (c == 2 ? 80.0f : 20.0f), hi = at[c] + 20.0f;
        lamp[8 + c] = lamp[8 + c] < lo ? lamp[8 + c] : lo;
        lamp[12 + c] = lamp[12 + c] > hi ? lamp[12 + c] : hi;
    }
    lamp[2] = at[2] + 6.0f;
    lamp[15] = lamp[15] > 24.0f ? lamp[15] : 24.0f;
    lamp[16] += 0.7f * (float)sin(t * 5.1);
    lamp[17] += 0.7f * (float)sin(t * 6.7 + 2.0);
    uint32_t kind = (uint32_t)lamp[7] | kFlame | kCandle;
    if ((kind & 63u) != 0u)
        kind |= 63u;  // every way: the wall behind it as well
    lamp[7] = (float)(kind + (uint32_t)(level * 32.0f + 0.5f) * kLevel);
}

// How high the ceiling is over the light of a spell cast there: "EDCE" after
// the last room of the file, rooms, each {id, places}, its places {x and y in
// cells of 100, floor, ceiling over it}; one that is not there has none under 600.
static float ceiling_over(uint32_t room, const float at[3]) {
    float best = 600.0f, off = 100.0f;
    uint32_t count = 0u;
    size_t p = 12;
    if (g_file != NULL)
        memcpy(&count, g_file + 8, 4);
    for (uint32_t i = 0; i < count; i++) {
        if (p + sizeof(RoomHead) > g_size)
            return best;
        const RoomHead* h = (const RoomHead*)(g_file + p);
        if (h->lamps > kMaxLamps || h->glass > kMaxGlass || h->dim[0] > 64u || h->dim[1] > 64u || h->dim[2] > 64u)
            return best;
        p += sizeof *h + (h->lamps * kFloats + h->glass * 6u + h->dim[0] * h->dim[1] * h->dim[2]) * 4u;
    }
    if (count == 0u || p + 8u > g_size || memcmp(g_file + p, "EDCE", 4) != 0)
        return best;  // a file from before
    memcpy(&count, g_file + p + 4, 4);
    p += 8u;
    for (uint32_t i = 0; i < count && p + 8u <= g_size; i++) {
        uint32_t head[2];  // room, places
        memcpy(head, g_file + p, 8);
        p += 8u;
        if (head[1] > (g_size - p) / 8u)
            break;
        for (uint32_t k = 0; k < head[1] && head[0] == room; k++) {
            int16_t c[4];
            memcpy(c, g_file + p + k * 8u, 8);
            if (c[0] == (int)floorf(at[0] / 100.0f) && c[1] == (int)floorf(at[1] / 100.0f) && fabsf(at[2] - c[2]) < off) {
                off = fabsf(at[2] - c[2]);
                best = c[3];
            }
        }
        if (head[0] == room)
            break;
        p += head[1] * 8u;
    }
    return best;
}

static RoomSpell g_spell;
#define SPELL_TURN 1.6f     // how fast it goes round, in radians a second
#define SPELL_BRIGHT 1.9f
#define SPELL_ROUND 130.0f  // from the caster
#define SPELL_HIGH 165.0f   // above the floor while the runes are drawn
#define SPELL_RISE 265.0f   // ... and by so much more in the second after
#define SPELL_REACH 1600.0f
#define SPELL_FALL 14.0f    // how fast it weakens near by
static uint32_t g_spell_room;  // where the lamps are lit as real ones, with a spell's among them

static RoomSpell g_spell_lit;  // the one that is lit or fades
static float g_spell_level;

bool room_light_spells(uint32_t room) {
    return room != 0u && room == g_spell_room && g_settings.room_light == 3;
}

bool room_light_spell(const RoomSpell* spell) {
    g_spell = *spell;
    return spell->id == g_spell_lit.id || g_spell_level < 0.05f;
}

// The spell's light after the room's lamps: it swells as the circle appears,
// goes round the caster while the runes are drawn, so that the shadows of the
// caster and all that stands about wander over the walls, and fades out.
static int spell_light(float (*lamps)[kFloats], int count, uint32_t room, unsigned long long frame) {
    static unsigned long long s_last;
    static uint32_t s_room;
    static float s_power, s_turn, s_round, s_rise, s_up;
    const unsigned long long past = frame - s_last;  // also huge after a quick load
    const float dt = past > 6u ? 0.1f : (float)past / 60.0f;
    if (past > 30u || room != s_room)
        g_spell_level = 0.0f;
    s_last = frame;
    s_room = room;
    // Another one waits until the last has faded: the light never jumps.
    const bool on = g_spell.id != 0u && (g_spell.id == g_spell_lit.id || g_spell_level < 0.05f);
    if (on) {
        if (g_spell.id != g_spell_lit.id || g_spell_level <= 0.0f) {
            s_turn = 0.0f;
            s_power = g_spell.power;
            s_round = 0.0f;
            s_rise = 0.0f;
            s_up = ceiling_over(room, g_spell.at);
        }
        g_spell_lit = g_spell;
    }
    g_spell_level += on ? dt / 0.5f : -dt / 0.8f;
    g_spell_level = g_spell_level < 0.0f ? 0.0f : g_spell_level > 1.0f ? 1.0f : g_spell_level;
    if (g_spell_level <= 0.0f || count >= kMaxLamps)
        return count;
    s_power += ((on ? g_spell_lit.power : 0.6f * s_power) - s_power) * (1.0f - expf(-dt * 6.0f));
    s_turn = fmodf(s_turn + dt * SPELL_TURN, 6.2831853f);
    // Never into a wall or a cupboard: closer to the caster there.
    const float way = s_turn / 6.2831853f * ROOM_SPELL_WAYS;
    const int w = (int)way % ROOM_SPELL_WAYS;
    const float open = fminf(g_spell_lit.free[w], g_spell_lit.free[(w + 1) % ROOM_SPELL_WAYS]);
    s_round += (fminf(open, SPELL_ROUND) - s_round) * (1.0f - expf(-dt * 8.0f));
    s_round = fminf(s_round, open + 10.0f);
    float* lamp = lamps[count++];
    memset(lamp, 0, sizeof lamps[0]);
    const float soft = g_spell_level * g_spell_level * (3.0f - 2.0f * g_spell_level);
    const float bright = SPELL_BRIGHT * soft * s_power * (1.0f + 0.5f * (flicker((double)frame / 60.0) - 1.0f));
    const float most = fmaxf(g_spell_lit.color[0], fmaxf(g_spell_lit.color[1], g_spell_lit.color[2]));
    for (int c = 0; c < 3; c++)
        lamp[4 + c] = (g_spell_lit.color[c] + 0.05f * most) * bright;
    lamp[0] = g_spell_lit.at[0] + s_round * cosf(s_turn);
    lamp[1] = g_spell_lit.at[1] + s_round * sinf(s_turn);
    if (g_spell_lit.cast)
        s_rise = fminf(s_rise + dt * SPELL_RISE, SPELL_RISE);
    // Under a low ceiling not up into it.
    lamp[2] = g_spell_lit.at[2] + fminf(SPELL_HIGH + s_rise, s_up - 40.0f);
    // Nothing right by it casts a shadow: right by the caster, not the caster either.
    const float none = 12.0f + fmaxf(0.0f, 75.0f - s_round);
    for (int c = 0; c < 3; c++) {
        lamp[16 + c] = lamp[c];
        lamp[8 + c] = lamp[c] - (c == 2 ? none * 2.0f : none);
        lamp[12 + c] = lamp[c] + (c == 2 ? none * 2.0f : none);
    }
    lamp[3] = SPELL_REACH;
    lamp[7] = kSpell + kExtra + 63;
    lamp[15] = 12.0f;
    lamp[19] = SPELL_FALL;
    return count;
}

void room_light_camera(uint32_t room, int set, unsigned long long frame) {
    static bool loaded = false;
    static uint32_t s_room = ~0u, s_paint = ~0u;
    static const RoomHead* s_head;
    static bool s_unsure;
    static int s_force = -1;
    g_spell_room = 0u;
    if (g_settings.room_light == 0) {
        dol_aurora_set_room_light(NULL, 0);
        return;
    }
    if (!loaded) {
        loaded = true;
        load();
        const char* force = getenv("ED_ROOM_LIGHT_MODE");
        s_force = force != NULL ? atoi(force) : 0;
    }
    const uint32_t paint = set == 2 ? 2u : 0u;  // the table: a flash has the first's
    if (room != s_room || paint != s_paint) {
        s_room = room;
        s_paint = paint;
        s_head = room != 0u ? find(room, paint) : NULL;
        s_unsure = room != 0u && find(room, 2u) != NULL;
        static int log = -1;
        if (log < 0)
            log = getenv("ED_ROOM_LIGHT_LOG") != NULL;
        if (log)
            fprintf(stderr, "[room-light] room %u: %u lamps, best mode %u, light set %d\n", room,
                    s_head != NULL ? s_head->lamps : 0u, s_head != NULL ? s_head->best : 0u, set);
    }
    const RoomHead* h = s_head;
    if (h == NULL || h->lamps == 0u) {
        dol_aurora_set_room_light(NULL, 0);
        return;
    }
    int mode = g_settings.room_light;
    if (s_force > 0)
        mode = s_force;
    else if (h->best < 2u && (int)h->best < mode)
        mode = (int)h->best;
    // Not known whether the power is out (the address is the European disc's): the paint tells.
    if (s_force <= 0 && set < 0 && s_unsure && mode > 1)
        mode = 1;
    float lamps[kMaxLamps][kFloats];
    const float* data = (const float*)(h + 1);
    const CandleRoom* candles = NULL;
    if (mode == 3 && paint == 0u && ((g_lit[0] && g_lit_room[0] == room) || (g_lit[1] && g_lit_room[1] == room)))
        candles = find_candles(room);
    const Flame* flames = candles != NULL ? flames_of(candles) : NULL;
    const uint32_t flame_count = candles != NULL ? candles->flames : 0u;
    int count = 0;
    const double t = (double)frame / 60.0;
    for (uint32_t i = 0; i < h->lamps; i++) {
        const float* lamp = data + i * kFloats;
        const uint32_t kind = (uint32_t)lamp[7];
        if ((kind & kExtra) != 0u && mode != 3)
            continue;  // no maps for them either
        float level = 1.0f;
        memcpy(lamps[count], lamp, sizeof lamps[0]);
        if ((kind & kFlash) != 0u) {
            level = set != 1 ? 0.0f : 1.0f;
        } else if ((kind & kFlame) != 0u && (mode == 3 || room == KITCHEN)) {
            // Each flame for itself: a slow breath, a flutter, now and then a dip.
            const double at = mode == 3 ? t + 37.7 * i : t;
            const float dip = (float)(sin(at * 1.7) * sin(at * 2.9 + 1.1));
            level = 1.0f + 0.10f * (float)sin(at * 7.3) + 0.08f * (float)sin(at * 12.1 + 1.3) +
                    0.06f * (float)sin(at * 23.7 + 0.4);
            if (mode == 3)
                level = 1.0f + (level - 1.0f) * 1.3f - 0.22f * (dip > 0.45f ? dip - 0.45f : 0.0f) / 0.55f;
        }
        for (int c = 4; c < 7; c++)
            lamps[count][c] *= level;
        for (uint32_t k = 0; k < flame_count; k++)
            if (flames[k].lamp == i)
                to_candle(lamps[count], flames[k].at, t + 37.7 * i);
        // The kitchen's shades threw small round pools on the floor: not a candle's light.
        if (room == KITCHEN && ((uint32_t)lamps[count][7] & kCandle) != 0u)
            lamps[count][7] += (float)kPool;
        count++;
    }
    // Flames the paint has no light for: a small one, or only to be seen (the second of a pair).
    for (uint32_t k = 0; k < flame_count && count < kMaxLamps; k++) {
        if (flames[k].lamp < kOwn)
            continue;
        float* lamp = lamps[count++];
        memset(lamp, 0, sizeof lamps[0]);
        memcpy(lamp, flames[k].at, sizeof flames[k].at);
        lamp[3] = 0.001f;
        lamp[4] = lamp[5] = lamp[6] = 0.4f;
        lamp[7] = kExtra;
        if (flames[k].lamp == kOwn) {
            lamp[3] = 700.0f;
            lamp[7] = kExtra + 63;
            for (int c = 0; c < 3; c++)
                lamp[8 + c] = lamp[12 + c] = lamp[c];
            lamp[19] = 40.0f;
        }
        to_candle(lamp, flames[k].at, t + 37.7 * (100 + k));
    }
    if (g_settings.room_light == 3 && (mode == 3 || mode == 1)) {
        g_spell_room = room;
        count = spell_light(lamps, count, room, frame);
    }
    DolRoomLight light = {
        .lamps = lamps[0],
        .glass = data + h->lamps * kFloats,
        .soft = (const uint32_t*)(data + h->lamps * kFloats + h->glass * 6u),
        .lamp_count = count,
        .glass_count = (int)h->glass,
        .top = h->top,
    };
    for (int i = 0; i < 3; i++) {
        light.dim[i] = (int)h->dim[i];
        light.lo[i] = h->lo[i];
        light.step[i] = h->step[i];
    }
    surface_detail(room, mode, light.surface);
    dol_aurora_set_room_light(&light, mode);
}
#else
bool room_light_spells(uint32_t room) { (void)room; return false; }
bool room_light_spell(const RoomSpell* spell) { (void)spell; return true; }
void room_candles(CPUState* cpu, uint32_t areas) { (void)cpu, (void)areas; }
bool room_light_has_surfaces(void) { return false; }
void room_light_camera(uint32_t room, int set, unsigned long long frame) { (void)room, (void)set, (void)frame; }
#endif
