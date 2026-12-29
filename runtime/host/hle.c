// High-level emulation (HLE) dispatch.
//
// The recompiled game runs natively, but GameCube SDK functions that touch
// hardware (GX/VI/PAD/SI/AI/DSP/DI/EXI) or the OS kernel cannot. Those are
// intercepted at their guest addresses. `hle_install` resolves the generated
// SDK names once and builds an address-indexed table; `host_call` then performs
// one constant-time lookup per dispatched block.
//
// Functions in the table without a handler fall through to their recompiled
// implementation (true for pure-computation SDK routines that run fine
// natively); set ED_HLE_LOG=1 to trace which SDK functions the game
// calls and whether each is handled.
#include "hle.h"

#include "gxruntime/aram.h"
#include "gxruntime/memory_card.h"
#include "host/audio.h"
#include "gxruntime/dvd.h"
#include "gxruntime/platform.h"
#include "host/hle_abi.h"
#include "host/interrupt.h"
#include "host/mmio.h"
#include "host/quickstate.h"
#include "host/room_light.h"
#include "host/sdk_map.h"
#include "host/compat.h"
#include "host/pad_sound.h"
#include "host/settings.h"
#ifdef ED_AURORA
#include "gxruntime/aurora_backend.h"
#include "host/camera.h"
#include "host/controls.h"
#include "host/frontend.h"
#include "host/insanity.h"
#include "host/report.h"
// Aurora (aurora/gfx.h): a movie is playing (HDR shows it at video white).
// Declared here: the Mac app and the Linux package build this file on the
// player's machine with only the host and GXRuntime headers.
void aurora_hdr_set_movie(bool playing);
#endif
#include "game_data.h"
#include "host/dtk.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef void (*HleHandler)(CPUState* cpu);

typedef struct {
    const char* name;
    HleHandler  fn;
} HleEntry;

typedef struct {
    HleHandler intercept;
    HleHandler notify;
} HleDispatchEntry;

// Trace every intercepted SDK call (and DVD activity). Set by ED_HLE_LOG.
static bool g_hle_log = false;
static bool g_dvd_log = false;  // ED_DVD_LOG: file opens only
static u32 g_trace_fn[16];
static u32 g_trace_fn_count;
// ED_CALL_PROFILE=name: count calls of one function by caller (lr) and print
// the counts once per VIFlush, so per-frame differences show without the
// slowdown of logging every call.
#ifdef ED_AURORA
void VISetWindowTitle(const char* title);  // Aurora (dolphin/vi.h)
#endif
static u32 g_call_prof_fn;
static u32 g_call_prof_vi;
static struct { u32 lr, n; } g_call_prof[64];
static bool g_audio_log = false;
static bool g_graphics_log = false;
static bool g_movie_log = false;
static bool g_movie_cadence_log = false;
static bool g_card_log = false;
static bool g_auto_input = false;
static bool g_mash_to_gameplay = false;
static bool g_mash_side_assigned = false;
static bool g_mash_prematch = false;
static bool g_mash_route_complete = false;
static bool g_auto_skip_card_prompt = false;
static bool g_state_log = false;
static u64 g_auto_input_last_pulse = ~(u64)0;
static u64 g_auto_input_once_frame = 0;
static u64 g_auto_input_once_sent = ~(u64)0;
static u64 g_auto_skip_card_last_pulse = ~(u64)0;
typedef struct {
    u64 start_frame;
    u64 end_frame; // exclusive
    u16 buttons;
    s8 stick_x;
    s8 stick_y;
    u8 analog_a;
} InputScriptEvent;
#define INPUT_SCRIPT_MAX_EVENTS 256u
#define INPUT_SCRIPT_MAX_TEXT   4096u
static InputScriptEvent g_input_script[INPUT_SCRIPT_MAX_EVENTS];
static unsigned g_input_script_count = 0;
static u64 g_input_script_last_log_frame = ~(u64)0;
static u16 g_input_script_last_buttons = 0;
static s8 g_input_script_last_stick_x = 0;
static s8 g_input_script_last_stick_y = 0;
static u8 g_input_script_last_analog_a = 0;
static unsigned g_movie_texobj_log_count = 0;
// Address handlers normally return to the intercepted function's caller.
// Synchronous host operations with a guest completion callback can instead
// tail-call that callback and let its normal `blr` return to the same caller.
static bool g_hle_tail_call = false;
// Set by an intercept that declines the call: the recompiled function runs.
static bool g_hle_passthrough = false;

static char* input_script_trim(char* text) {
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r')
        ++text;
    char* end = text + strlen(text);
    while (end > text) {
        char c = end[-1];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
        *--end = '\0';
    }
    return text;
}

static void parse_input_script(const char* text) {
    g_input_script_count = 0;
    g_input_script_last_log_frame = ~(u64)0;
    g_input_script_last_buttons = 0;
    g_input_script_last_stick_x = 0;
    g_input_script_last_stick_y = 0;
    g_input_script_last_analog_a = 0;
    if (text == NULL || text[0] == '\0')
        return;
    char buffer[INPUT_SCRIPT_MAX_TEXT];
    strncpy(buffer, text, sizeof buffer - 1u);
    buffer[sizeof buffer - 1u] = '\0';
    unsigned skipped_events = 0;
    for (char* event = buffer; event != NULL && *event != '\0';) {
        char* next_event = strchr(event, ';');
        if (next_event != NULL) {
            *next_event = '\0';
            ++next_event;
        }
        event = input_script_trim(event);
        if (*event == '\0') {
            event = next_event;
            continue;
        }
        char* fields[6] = {0};
        unsigned field_count = 0;
        bool too_many_fields = false;
        for (char* field = event; field != NULL;) {
            char* next_field = strchr(field, ',');
            if (next_field != NULL) {
                *next_field = '\0';
                ++next_field;
            }
            if (field_count < 6u) {
                fields[field_count++] = input_script_trim(field);
            } else {
                too_many_fields = true;
            }
            field = next_field;
        }
        if (field_count < 3u || too_many_fields ||
            g_input_script_count >= INPUT_SCRIPT_MAX_EVENTS) {
            ++skipped_events;
            event = next_event;
            continue;
        }
        InputScriptEvent parsed;
        memset(&parsed, 0, sizeof parsed);
        parsed.start_frame = strtoull(fields[0], NULL, 0);
        parsed.end_frame = strtoull(fields[1], NULL, 0);
        parsed.buttons = (u16)strtoul(fields[2], NULL, 0);
        parsed.stick_x = field_count >= 4u ? (s8)strtol(fields[3], NULL, 0) : 0;
        parsed.stick_y = field_count >= 5u ? (s8)strtol(fields[4], NULL, 0) : 0;
        parsed.analog_a =
            field_count >= 6u ? (u8)strtoul(fields[5], NULL, 0)
                              : ((parsed.buttons & 0x0100u) ? 0xFFu : 0u);
        if (parsed.end_frame <= parsed.start_frame)
            parsed.end_frame = parsed.start_frame + 1u;
        if (parsed.buttons == 0u && parsed.stick_x == 0 && parsed.stick_y == 0 &&
            parsed.analog_a == 0u) {
            ++skipped_events;
            event = next_event;
            continue;
        }
        g_input_script[g_input_script_count++] = parsed;
        event = next_event;
    }
    fprintf(stderr, "[input] script events=%u skipped=%u\n",
            g_input_script_count, skipped_events);
}

// ED_SKIP_INTRO=1 (testing): tap A every 16 frames to skip the intro movies,
// and stop once they are over, leaving the pad to the player for the language
// and memory-card prompts and the title. Two ways the intro ends: fmv0001 plays
// and a non-movie file opens after it, or A on the Poe quote skips the movies
// and the title loads /UBookInv.tpl after the second /UMemcardText.bin open
// (boot opens both once before that).
static bool g_skip_intro;
static bool g_skip_intro_done;
static bool g_skip_intro_armed;
static unsigned g_skip_intro_memcard_text;
static u64 g_skip_intro_start_frame;  // first frame it ran (0: not yet)

// The launcher's New game in a running process (frontend.cpp): skip the
// intro movies or not, as at boot (the boot state it loads resets the rest).
void hle_set_skip_intro(bool on) {
    g_skip_intro = on;
    g_skip_intro_done = false;
    g_skip_intro_armed = false;
    g_skip_intro_memcard_text = 0;
    g_skip_intro_start_frame = 0;
}

static void skip_intro_note_open(const CPUState* cpu, const char* path) {
    if (!g_skip_intro || g_skip_intro_done)
        return;
    if (strstr(path, "/UMemcardText.bin"))
        g_skip_intro_memcard_text++;
    if (strstr(path, "/fmv/fmv0001."))
        g_skip_intro_armed = true;
    else if ((g_skip_intro_armed && !strstr(path, "/fmv/")) ||
             (g_skip_intro_memcard_text >= 2u &&
              strstr(path, "/UBookInv.tpl"))) {
        g_skip_intro_done = true;
        fprintf(stderr,
                "[input] opening movie over (%s) at frame %llu; skip-intro off\n",
                path, (unsigned long long)(cpu->timebase / 675000ull));
    }
}

// The intro's end is spotted from the files it opens, and a New game from the
// launcher does not always open them in that order: A was then tapped on
// through play (the gun fired over and over, Steam Deck 2026-10-16). So the
// player taking over (a button, or the main stick pushed) also ends it, and
// so does a minute and a half of tapping.
static bool skip_intro_apply(CPUState* cpu, u16* buttons, s8 stick_x, s8 stick_y,
                             u8* analog_a) {
    if (!g_skip_intro || g_skip_intro_done)
        return false;
    const u64 frame = cpu->timebase / 675000ull;
    if (g_skip_intro_start_frame == 0u || frame < g_skip_intro_start_frame)
        g_skip_intro_start_frame = frame != 0u ? frame : 1u;
    const u64 elapsed = frame - g_skip_intro_start_frame;
    const char* why = NULL;
    // Ignore the first frames: the launcher's A may still be held.
    if (elapsed > 20u && (*buttons != 0u || abs(stick_x) > 48 || abs(stick_y) > 48))
        why = "the player took over";
    else if (elapsed > 90u * 60u)
        why = "90 s";
    if (why != NULL) {
        g_skip_intro_done = true;
        fprintf(stderr, "[input] skip-intro off at frame %llu (%s)\n",
                (unsigned long long)frame, why);
        return false;
    }
    if (frame < 30u || (frame % 16u) >= 6u)
        return false;
    *buttons |= 0x0100u;
    *analog_a = 0xFFu;
    return true;
}

static bool input_script_apply(CPUState* cpu,
                               u16* buttons,
                               s8* stick_x,
                               s8* stick_y,
                               u8* analog_a) {
    if (g_input_script_count == 0u)
        return false;
    const u64 frame = cpu->timebase / 675000ull;
    bool active = false;
    for (unsigned i = 0; i < g_input_script_count; ++i) {
        const InputScriptEvent* event = &g_input_script[i];
        if (frame < event->start_frame || frame >= event->end_frame)
            continue;
        *buttons |= event->buttons;
        if (event->stick_x != 0)
            *stick_x = event->stick_x;
        if (event->stick_y != 0)
            *stick_y = event->stick_y;
        if (event->analog_a != 0u)
            *analog_a = event->analog_a;
        active = true;
    }
    if (active) {
        const bool continuation =
            g_input_script_last_log_frame + 1u == frame &&
            g_input_script_last_buttons == *buttons &&
            g_input_script_last_stick_x == *stick_x &&
            g_input_script_last_stick_y == *stick_y &&
            g_input_script_last_analog_a == *analog_a;
        g_input_script_last_log_frame = frame;
        g_input_script_last_buttons = *buttons;
        g_input_script_last_stick_x = *stick_x;
        g_input_script_last_stick_y = *stick_y;
        g_input_script_last_analog_a = *analog_a;
        if (continuation)
            return true;
        fprintf(stderr,
                "[input] script frame=%llu buttons=0x%04X stick=%d,%d analog_a=%u\n",
                (unsigned long long)frame, *buttons, *stick_x, *stick_y,
                (unsigned)*analog_a);
    }
    return active;
}

// Repeated edges are intentional: each front-end screen may begin polling at
// a different time, and most of them consume JustPressed rather than Held.
static bool mash_to_gameplay_apply(CPUState* cpu,
                                   u16* buttons,
                                   s8* stick_x,
                                   u8* analog_a) {
    if (!g_mash_to_gameplay || g_mash_route_complete)
        return false;
    // TEMP DIAG (G013): once prematch is reached, go neutral instead of mashing
    // A so the in-engine prematch camera pan cutscene actually PLAYS (mashing A
    // skips it). Lets a live run observe the cutscene's gxcore gap counters.
    if (g_mash_prematch) {
        static int s_cutscene_diag = -1;
        if (s_cutscene_diag < 0)
            s_cutscene_diag = getenv("ED_CUTSCENE_DIAG") != NULL ? 1 : 0;
        if (s_cutscene_diag)
            return false;
    }
    const u64 frame = cpu->timebase / 675000ull;
    if ((frame % 16u) >= 8u)
        return false;
    *buttons |= 0x0100u; // PAD_BUTTON_A
    if (!g_mash_prematch)
        *buttons |= 0x1000u; // PAD_BUTTON_START
    if (!g_mash_side_assigned) {
        *buttons |= 0x0001u; // PAD_BUTTON_LEFT
        *stick_x = -127;
    }
    *analog_a = 0xFFu;
    return true;
}

#ifdef ED_AURORA
#define HLE_DISPLAY_LIST_RETURN 0x7FFF0010u
#define HLE_GX_BEGIN_RETURN     0x7FFF0020u
#define HLE_BOOK_RETURN         0x7FFF0030u
static u32 g_gx_dirty_state_helper;  // __GXSetDirtyState
static u32 g_gx_flush_prim_helper;   // __GXSendFlushPrim
#define GX_DATA_SDA_OFFSET      ED_GX_DATA_SDA_OFFSET
#define GX_DIRTY_STATE_OFFSET   ED_GX_DIRTY_STATE_OFFSET

typedef struct {
    bool active;
    u8 stage;
    u32 caller;
    u32 address;
    u32 size;
} HleDisplayListCall;

static HleDisplayListCall g_display_list_call;

typedef struct {
    bool active;
    u8 stage;
    u8 primitive;
    u8 vtxfmt;
    u16 vertex_count;
    u32 caller;
} HleGxBegin;

static HleGxBegin g_gx_begin;
#endif

// CARD API completions are asynchronous on GameCube. Performing host storage
// synchronously is fine, but invoking a guest callback recursively from the
// intercepted API is not: Strikers checks the API's immediate return before
// the callback is allowed to advance its state machine. Queue completions and
// run them on the next dispatch with an interrupt-style saved register context.
#define HLE_CALLBACK_RETURN 0x7FFF0000u
#define HLE_CALLBACK_QUEUE_CAPACITY 32u

typedef struct {
    u32 address;
    s32 channel;
    s32 result;
} HlePendingCallback;

typedef struct {
    u32 gpr[32];
    f64 fpr[32];
    f64 ps1[32];
    u32 pc;
    u32 lr;
    u32 ctr;
    u32 cr;
    u32 xer;
    u32 fpscr;
    u32 msr;
    u32 srr0;
    u32 srr1;
    u32 dar;
    u32 dsisr;
    u32 ear;
    u32 hid2;
    u32 sr[16];
    u32 gqr[8];
    u32 exception;
    u32 program_exception;
    u32 reserve_addr;
    bool reserve_valid;
} HleSavedContext;

static HlePendingCallback g_callback_queue[HLE_CALLBACK_QUEUE_CAPACITY];
static u32 g_callback_read;
static u32 g_callback_count;
static bool g_callback_active;
static HleSavedContext g_callback_context;
static DolMemoryCard* g_memory_card;
static DolMemoryCard* g_memory_card_b;  // slot B, when the executable gives it a card

// A host DVD read is done the moment it is asked for, but its completion
// callback waits until the thread that asked has moved past the call, as it
// always has on a drive. Eternal Darkness's disc streams (voices, effects) call
// DVDReadAsyncPrio and only then mark the read in flight; the callback clears
// the mark. Run on the call's return, before that store, it left the mark set
// for good: the stream never read again (its buffer replayed, a door's sound
// repeating) and never closed (picking up a book waited for it forever).
// Due once that thread has run DVD_CALLBACK_VISITS dispatch-loop visits of its
// own, or sleeps (it got to its wait). A read asked for with interrupts off is
// due at once: nothing lands before they are back on. (A fixed 2 ms instead
// held the chained 4 KB reads of the game's loader to 8 a frame.) A thread
// switched out in the window (a retrace waking main, which outranks the stream
// feeder) is ready but not past its store, and on the Steam Deck heavy scenes
// keep it off the CPU for over a second; so the give-up only breaks a deadlock
// (a higher-priority thread spinning on that callback) and is long. Not in the
// quick state: after a load every queued callback waits for the thread running
// then (hle_state_loaded). Callbacks stay in order, as a drive completes them.
#define DVD_CALLBACK_VISITS 64u
#define DVD_CALLBACK_GIVE_UP_NS 1000000000ull
#define DVD_CALLBACK_GIVE_UP_VISITS (1ull << 27)  // block-paced: ~1 s of 2M-block frames
#define OS_CURRENT_THREAD 0x800000E4u
#define OS_THREAD_STATE 0x2C8u                     // u16: 1 ready, 2 running
typedef struct {
    u32 thread;  // OSThread* that asked, 0 = due at once
    u32 visits;  // its own dispatch-loop visits since
    u64 queued_ns;
    u64 queued_visit;
} HleCallbackWait;
static HleCallbackWait g_callback_wait[HLE_CALLBACK_QUEUE_CAPACITY];
static u64 g_callback_visits;

static u64 host_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)now.tv_sec * 1000000000ull + (u64)now.tv_nsec;
}

static void delay_callback(CPUState* cpu, u32 index) {
    HleCallbackWait* w = &g_callback_wait[index];
    w->thread = (cpu->msr & 0x8000u) ? mem_read32(cpu, OS_CURRENT_THREAD) : 0u;
    w->visits = 0;
    w->queued_ns = host_ns();
    w->queued_visit = g_callback_visits;
}

static bool callback_due(CPUState* cpu, const HleCallbackWait* w) {
    if (w->thread == 0u || w->visits >= DVD_CALLBACK_VISITS)
        return true;
    const u16 state = mem_read16(cpu, w->thread + OS_THREAD_STATE);
    if (state != 1u && state != 2u)
        return true;  // waiting (or gone): past the call
    return interrupt_wall_clock()
               ? host_ns() - w->queued_ns >= DVD_CALLBACK_GIVE_UP_NS
               : g_callback_visits - w->queued_visit >= DVD_CALLBACK_GIVE_UP_VISITS;
}

static void save_callback_context(HleSavedContext* saved,
                                  const CPUState* cpu) {
    memcpy(saved->gpr, cpu->gpr, sizeof saved->gpr);
    memcpy(saved->fpr, cpu->fpr, sizeof saved->fpr);
    memcpy(saved->ps1, cpu->ps1, sizeof saved->ps1);
    saved->pc = cpu->pc;
    saved->lr = cpu->lr;
    saved->ctr = cpu->ctr;
    saved->cr = cpu->cr;
    saved->xer = cpu->xer;
    saved->fpscr = cpu->fpscr;
    saved->msr = cpu->msr;
    saved->srr0 = cpu->srr0;
    saved->srr1 = cpu->srr1;
    saved->dar = cpu->dar;
    saved->dsisr = cpu->dsisr;
    saved->ear = cpu->ear;
    saved->hid2 = cpu->hid2;
    memcpy(saved->sr, cpu->sr, sizeof saved->sr);
    memcpy(saved->gqr, cpu->gqr, sizeof saved->gqr);
    saved->exception = cpu->exception;
    saved->program_exception = cpu->program_exception;
    saved->reserve_addr = cpu->reserve_addr;
    saved->reserve_valid = cpu->reserve_valid;
}

static void restore_callback_context(CPUState* cpu,
                                     const HleSavedContext* saved) {
    memcpy(cpu->gpr, saved->gpr, sizeof saved->gpr);
    memcpy(cpu->fpr, saved->fpr, sizeof saved->fpr);
    memcpy(cpu->ps1, saved->ps1, sizeof saved->ps1);
    cpu->pc = saved->pc;
    cpu->lr = saved->lr;
    cpu->ctr = saved->ctr;
    cpu->cr = saved->cr;
    cpu->xer = saved->xer;
    cpu->fpscr = saved->fpscr;
    cpu->msr = saved->msr;
    cpu->srr0 = saved->srr0;
    cpu->srr1 = saved->srr1;
    cpu->dar = saved->dar;
    cpu->dsisr = saved->dsisr;
    cpu->ear = saved->ear;
    cpu->hid2 = saved->hid2;
    memcpy(cpu->sr, saved->sr, sizeof saved->sr);
    memcpy(cpu->gqr, saved->gqr, sizeof saved->gqr);
    cpu->exception = saved->exception;
    cpu->program_exception = saved->program_exception;
    cpu->reserve_addr = saved->reserve_addr;
    cpu->reserve_valid = saved->reserve_valid;
}

static bool queue_guest_callback_after(CPUState* cpu, u32 address, s32 channel,
                                       s32 result) {
    if (address == 0)
        return true;
    if (g_callback_count == HLE_CALLBACK_QUEUE_CAPACITY) {
        fprintf(stderr, "[card] completion callback queue overflow\n");
        return false;
    }
    u32 index =
        (g_callback_read + g_callback_count) % HLE_CALLBACK_QUEUE_CAPACITY;
    g_callback_queue[index].address = address;
    g_callback_queue[index].channel = channel;
    g_callback_queue[index].result = result;
    g_callback_wait[index].thread = 0u;
    if (cpu != NULL)
        delay_callback(cpu, index);
    g_callback_count++;
    if (g_card_log)
        fprintf(stderr,
                "[card] queued callback=0x%08X channel=%d result=%d depth=%u\n",
                address, channel, result, g_callback_count);
    return true;
}

static bool queue_guest_callback(u32 address, s32 channel, s32 result) {
    return queue_guest_callback_after(NULL, address, channel, result);
}

// A completion callback runs the way the SDK's interrupt dispatcher runs device
// handlers (__OSDispatchInterrupt): from an exception context with the scheduler
// held off, then OSEnableScheduler, __OSReschedule and OSLoadContext. A callback
// that wakes a thread (OSSendMessage from a DVD completion, say) therefore
// switches threads only once it has finished, never from inside the call.
// When __OSReschedule does switch, the frame is gone for good, as on the
// hardware: SelectThread does not save an exception context (its thread later
// resumes where the callback interrupted it), and from the idle loop there is
// no thread to save. So the callback is over once __OSReschedule starts; the
// stage alone recognises a return from it. Left waiting for that return, every
// later callback queued behind it (a DVD read finishing while the game idled
// woke the main thread, and the book's movie never got its next read).
static struct {
    u32 stage;
    u32 context;
    HlePendingCallback pending;
} g_irq_callback;

static void continue_irq_callback(CPUState* cpu) {
    switch (g_irq_callback.stage++) {
    case 1:
        cpu->gpr[3] = (u32)g_irq_callback.pending.channel;
        cpu->gpr[4] = (u32)g_irq_callback.pending.result;
        cpu->pc = g_irq_callback.pending.address;
        cpu->lr = HLE_CALLBACK_RETURN;
        if (g_card_log)
            fprintf(stderr, "[card] dispatch callback=0x%08X channel=%d result=%d\n",
                    g_irq_callback.pending.address, g_irq_callback.pending.channel,
                    g_irq_callback.pending.result);
        break;
    case 2:
        cpu->pc = sdk_symbol_address("OSEnableScheduler");
        cpu->lr = HLE_CALLBACK_RETURN;
        break;
    case 3:
        cpu->pc = sdk_symbol_address("__OSReschedule");
        cpu->lr = HLE_CALLBACK_RETURN;
        g_callback_active = false;  // EE stays off until it returns or switches
        break;
    default:
        cpu->gpr[3] = g_irq_callback.context;
        cpu->pc = sdk_symbol_address("OSLoadContext");
        g_irq_callback.stage = 0;
        g_callback_active = false;
        break;
    }
}

bool hle_callback_pending(void) {
    return g_callback_count != 0u || g_callback_active;
}

bool hle_poll_callback(CPUState* cpu) {
    g_callback_visits++;
    if (cpu == NULL || g_callback_count == 0 ||
        !(cpu->msr & 0x8000u))  // MSR[EE]: only where an interrupt could land
        return false;
    const u32 current = mem_read32(cpu, OS_CURRENT_THREAD);
    for (u32 i = 0; i < g_callback_count; i++) {
        HleCallbackWait* w = &g_callback_wait[(g_callback_read + i) % HLE_CALLBACK_QUEUE_CAPACITY];
        if (w->thread == current && w->visits < DVD_CALLBACK_VISITS)
            w->visits++;
    }
    if (g_callback_active || !callback_due(cpu, &g_callback_wait[g_callback_read]))
        return false;  // a DVD read its thread has not moved past (DVD_CALLBACK_VISITS)
    const u32 context = interrupt_enter_exception(cpu);
    if (context == 0)
        return false;

    g_irq_callback.pending = g_callback_queue[g_callback_read];
    g_callback_read = (g_callback_read + 1u) % HLE_CALLBACK_QUEUE_CAPACITY;
    g_callback_count--;
    g_irq_callback.context = context;
    g_irq_callback.stage = 1;
    g_callback_active = true;
    cpu->pc = sdk_symbol_address("OSDisableScheduler");
    cpu->lr = HLE_CALLBACK_RETURN;
    return true;
}

// ---------------------------------------------------------------------------
// Guest memory helpers
// ---------------------------------------------------------------------------
char* hle_read_cstr(CPUState* c, u32 gaddr, char* buf, size_t cap) {
    size_t i = 0;
    if (gaddr != 0) {
        for (; i + 1 < cap; i++) {
            u8 ch = mem_read8(c, gaddr + (u32)i);
            if (ch == 0)
                break;
            buf[i] = (char)ch;
        }
    }
    buf[i] = '\0';
    return buf;
}

static bool copy_guest_to_host(CPUState* cpu, u32 guest_address, void* output,
                               u32 length) {
    if (length == 0)
        return true;
    u32 available = 0;
    const void* direct =
        mmio_guest_pointer(cpu, guest_address, &available);
    if (direct != NULL && available >= length) {
        memcpy(output, direct, length);
        return true;
    }
    u8* bytes = (u8*)output;
    for (u32 i = 0; i < length; i++)
        bytes[i] = mem_read8(cpu, guest_address + i);
    return true;
}

static bool copy_host_to_guest(CPUState* cpu, u32 guest_address,
                               const void* input, u32 length) {
    if (length == 0)
        return true;
    u32 available = 0;
    void* direct = mmio_guest_pointer(cpu, guest_address, &available);
    if (direct != NULL && available >= length) {
        memcpy(direct, input, length);
        return true;
    }
    const u8* bytes = (const u8*)input;
    for (u32 i = 0; i < length; i++)
        mem_write8(cpu, guest_address + i, bytes[i]);
    return true;
}

// ---------------------------------------------------------------------------
// OS handlers
// ---------------------------------------------------------------------------

// OSReport(const char* fmt, ...) — the game's own diagnostic logging. Aurora
// does not provide it, so reformat against the EABI varargs here. This is the
// most valuable early intercept: it surfaces what the boot code is doing.
static void hle_OSReport(CPUState* cpu) {
    char fmt[1024];
    hle_read_cstr(cpu, cpu->gpr[3], fmt, sizeof fmt);

    char out[2048];
    size_t oi = 0;
    unsigned iarg = 1;  // next integer vararg -> r4
    unsigned farg = 1;  // next float vararg   -> f2 (f1 unused for varargs)

    for (size_t i = 0; fmt[i] && oi + 1 < sizeof out;) {
        if (fmt[i] != '%') {
            out[oi++] = fmt[i++];
            continue;
        }
        // Rebuild a single conversion spec, dropping length modifiers so the
        // host snprintf matches the value type we pass (always 32-bit / double).
        char spec[32];
        size_t si = 0;
        spec[si++] = fmt[i++];
        while (fmt[i] && si + 2 < sizeof spec && strchr("-+ #0123456789.", fmt[i]))
            spec[si++] = fmt[i++];
        while (fmt[i] && strchr("lhLzjt", fmt[i]))
            i++;  // skip length modifier
        char conv = fmt[i] ? fmt[i++] : '\0';
        spec[si++] = conv;
        spec[si] = '\0';

        char tmp[576];
        tmp[0] = '\0';
        switch (conv) {
        case '%':
            tmp[0] = '%';
            tmp[1] = '\0';
            break;
        case 'd': case 'i':
            snprintf(tmp, sizeof tmp, spec, (int)hle_arg_u32(cpu, iarg++));
            break;
        case 'u': case 'x': case 'X': case 'o': case 'c':
            snprintf(tmp, sizeof tmp, spec, (unsigned)hle_arg_u32(cpu, iarg++));
            break;
        case 'p':
            snprintf(tmp, sizeof tmp, "0x%08X", hle_arg_u32(cpu, iarg++));
            break;
        case 's': {
            char s[512];
            hle_read_cstr(cpu, hle_arg_u32(cpu, iarg++), s, sizeof s);
            snprintf(tmp, sizeof tmp, spec, s);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            snprintf(tmp, sizeof tmp, spec, hle_arg_f64(cpu, farg++));
            break;
        default:
            snprintf(tmp, sizeof tmp, "%s", spec);
            break;
        }
        for (size_t k = 0; tmp[k] && oi + 1 < sizeof out;)
            out[oi++] = tmp[k++];
    }
    out[oi] = '\0';
    fputs(out, stdout);
    fflush(stdout);
}

// A handler that does nothing and returns to the caller. Used to skip recompiled
// SDK routines whose only job is to drive hardware the host owns instead.
static void hle_noop(CPUState* cpu) { (void)cpu; }

// Skip a recompiled routine and report success (BOOL/int return of 1). For
// init functions whose hardware bring-up the host replaces but whose callers
// branch on a success return.
static void hle_return_true(CPUState* cpu) { hle_set_u32(cpu, 1); }
static void hle_return_zero(CPUState* cpu) { hle_set_u32(cpu, 0); }

static u32 lc_transaction_count(u32 bytes) {
    const u32 blocks = (bytes + 31u) / 32u;
    return (blocks + 127u) / 128u;
}

static void hle_LCStoreBlocks(CPUState* cpu) {
    const u32 dest = hle_arg_u32(cpu, 0);
    const u32 src = hle_arg_u32(cpu, 1);
    const u32 blocks = hle_arg_u32(cpu, 2) ? hle_arg_u32(cpu, 2) : 128u;
    mmio_guest_copy(cpu, dest, src, blocks * 32u);
}

// LCLoadBlocks(lcDest, ramSrc, blocks): RAM -> locked cache. The recompiled
// routine only writes DMA_U/DMA_L, which start no transfer here, so without
// this the cache kept stale bytes and LCStoreBlocks copied them out. The game
// moves its per-frame character display lists between buffers this way; the
// stale copies were zero or an old list, so characters vanished on some frames.
static void hle_LCLoadBlocks(CPUState* cpu) {
    const u32 dest = hle_arg_u32(cpu, 0);
    const u32 src = hle_arg_u32(cpu, 1);
    const u32 blocks = hle_arg_u32(cpu, 2) ? hle_arg_u32(cpu, 2) : 128u;
    mmio_guest_copy(cpu, dest, src, blocks * 32u);
}

static void hle_LCStoreData(CPUState* cpu) {
    const u32 dest = hle_arg_u32(cpu, 0);
    const u32 src = hle_arg_u32(cpu, 1);
    const u32 bytes = hle_arg_u32(cpu, 2);
    mmio_guest_copy(cpu, dest, src, bytes);
    hle_set_u32(cpu, lc_transaction_count(bytes));
}

// Desktop hosts have no GameCube chassis reset switch. Controller-based
// Start+L+R soft reset remains implemented by the game's own input path.
// ED_RESET_BUTTON=start,end (testing): held from frame start to end.
static void hle_OSGetResetButtonState(CPUState* cpu) {
    static long long start = -1, end = -1;
    if (start == -1) {
        const char* env = getenv("ED_RESET_BUTTON");
        start = -2;
        if (env != NULL && sscanf(env, "%lld,%lld", &start, &end) != 2)
            start = -2;
    }
    const long long frame = (long long)(cpu->timebase / 675000ull);
    hle_set_u32(cpu, start >= 0 && frame >= start && frame < end ? 1u : 0u);
}

// OSResetSystem(OS_RESET_RESTART) ends in __OSReboot, which reads the disc's
// apploader to 0x81300000 and jumps to it to load the game again. ED restarts
// itself this way (e.g. after a chapter), keeping its state in the range it
// gave OSSetSaveRegion (PAL 0x80700000..0x81200000) and checking
// OSGetResetCode at boot. Nothing at 0x813xxxxx is recompiled, so the guest
// spun there for ever (Mac) or left recompiled code (PS5). quickstate.c
// restarts the machine instead, from the boot state with that range put back;
// until it does (at its next safe point) the guest waits here.
static bool g_reboot_requested;

// OSSetSaveRegion(start, end) is `stw r3, d(r13)`, `stw r4, d(r13)`: read the
// two words it stores to.
static bool save_region(CPUState* cpu, u32* start, u32* end) {
    const u32 fn = sdk_symbol_address("OSSetSaveRegion");
    if (fn == 0u)
        return false;
    u32 word[2];
    for (u32 i = 0; i < 2u; i++) {
        const u32 op = mem_read32(cpu, fn + 4u * i);
        if ((op >> 26) != 36u || ((op >> 21) & 31u) != 3u + i ||
            ((op >> 16) & 31u) != 13u)
            return false;
        word[i] = cpu->gpr[13] + (u32)(s32)(s16)(op & 0xFFFFu);
    }
    *start = mem_read32(cpu, word[0]);
    *end = mem_read32(cpu, word[1]);
    return true;
}

static void hle___OSReboot(CPUState* cpu) {
    if (!g_reboot_requested) {
        u32 start = 0, end = 0;
        if (!save_region(cpu, &start, &end))
            fprintf(stderr, "[reset] OSSetSaveRegion not found; keeping nothing\n");
        if (!quickstate_request_reboot(cpu, start, end, true)) {
            fprintf(stderr, "[reset] no boot state to restart from\n");
            g_hle_passthrough = true;
            return;
        }
        fprintf(stderr, "[reset] game restarting itself (save region 0x%08X..0x%08X)\n",
                start, end);
        g_reboot_requested = true;
    }
    g_hle_tail_call = true;  // stay at the entry until the restart
}

// OSResetSystem(OS_RESET_HOTRESET) and __OSReboot's fallback end in the SDK's
// Reset(code << 3): it writes the PI reset register and spins, for the
// hardware to reset the console and the IPL to boot the disc afresh. ED asks
// for it from its reset-button and disc-error paths. Restart from the boot
// state, keeping nothing (a cold start, as from the IPL).
static void hle_Reset(CPUState* cpu) {
    if (!g_reboot_requested) {
        if (!quickstate_request_reboot(cpu, 0u, 0u, false)) {
            fprintf(stderr, "[reset] hot reset: no boot state to restart from\n");
            g_hle_passthrough = true;
            return;
        }
        fprintf(stderr, "[reset] hot reset (code 0x%08X): starting the game again\n",
                cpu->gpr[3] >> 3);
        g_reboot_requested = true;
    }
    g_hle_tail_call = true;
}

static void hle_salInitDsp(CPUState* cpu) {
    audio_skip_dsp_init(cpu);
    hle_set_u32(cpu, 1);
}

// ---------------------------------------------------------------------------
// ARAM (AR) handlers
//
// The real ARAM setup (__OSInitAudioSystem -> ARInit) does a DSP/ARAM hardware
// handshake we skip, so the AR* SDK functions are served here against the host
// ARAM buffer (aram.c). Without these, ARGetBaseAddress returns uninitialized
// garbage and the game's ARAM heap walks an invalid free list forever.
// ---------------------------------------------------------------------------
// ARAM addresses are offsets into the 16 MB of sound RAM. ARInit and
// ARGetBaseAddress return the start of the user area, 0x4000 on hardware (the
// first 16 KB are reserved for the OS). This game's MusyX lays its sample and
// stream buffers out from that base and checks them against ARGetSize, so a
// synthetic CPU-window base made every stream allocation fail. GXRuntime's ARAM
// accepts plain offsets.
#define ARAM_USER_BASE 0x4000u
// ED_WATCH=addr[:len] (debug): report every host transfer into guest RAM that
// overlaps the range (disc reads, ARAM to RAM), with the caller.
static void watch_host_write(CPUState* cpu, const char* what, u32 dest,
                             u32 length) {
    static int armed = -1;
    static u32 watch, watch_len;
    if (armed < 0) {
        const char* env = getenv("ED_WATCH");
        armed = env != NULL && env[0] != '\0';
        char* end = NULL;
        watch = armed ? (u32)strtoul(env, &end, 0) | 0x80000000u : 0u;
        watch_len = armed && end != NULL && *end == ':'
                        ? (u32)strtoul(end + 1, NULL, 0)
                        : 1u;
    }
    if (!armed)
        return;
    const u32 d = dest | 0x80000000u;
    if (d < watch + watch_len && watch < d + length)
        fprintf(stderr, "[watch] %s writes 0x%08X..0x%08X (len 0x%X) lr=0x%08X "
                        "pc=0x%08X frame=%llu\n",
                what, dest, dest + length, length, cpu->lr, cpu->pc,
                (unsigned long long)(cpu->timebase / 675000ull));
}

// ED_ARAM_LOG=1: every host ARAM transfer, to find who owns an ARAM range.
static void aram_log(CPUState* cpu, const char* path, u32 type, u32 mainmem,
                     u32 aram, u32 length) {
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("ED_ARAM_LOG") != NULL;
    if (enabled)
        fprintf(stderr, "[aram] %s %s mram=0x%08X aram=0x%08X..0x%08X len=0x%X "
                        "lr=0x%08X\n",
                path, type == 0 ? "to-aram" : "to-mram", mainmem, aram,
                aram + length, length, cpu->lr);
}

static void hle_ARInit(CPUState* cpu) { hle_set_u32(cpu, ARAM_USER_BASE); }
static void hle_ARGetBaseAddress(CPUState* cpu) { hle_set_u32(cpu, ARAM_USER_BASE); }
static void hle_ARGetSize(CPUState* cpu) { hle_set_u32(cpu, ARAM_SIZE); }
static void hle_ARGetDMAStatus(CPUState* cpu) { hle_set_u32(cpu, 0); }  // idle

// ARStartDMA(u32 type, u32 mainmem, u32 aram, u32 length). type 0 = MRAM->ARAM,
// 1 = ARAM->MRAM. Performed synchronously against the host ARAM buffer.
static void hle_ARStartDMA(CPUState* cpu) {
    u32 type = hle_arg_u32(cpu, 0);
    u32 mainmem = hle_arg_u32(cpu, 1);
    u32 aram = hle_arg_u32(cpu, 2);
    u32 length = hle_arg_u32(cpu, 3);
    aram_log(cpu, "ARStartDMA", type, mainmem, aram, length);
    if (type == 0)
        aram_dma_to_aram(cpu->ram, mainmem, aram, length);
    else
        watch_host_write(cpu, "ARStartDMA", mainmem, length);
        aram_dma_to_ram(cpu->ram, mainmem, aram, length);
}

// MusyX's own aramUploadData runs (no HLE): it hands each request to
// aramUploadCallback when the game set one, else to ARQPostRequest below. This
// game sets it to stream its sample banks from the disc straight into ARAM; a
// host shortcut that copied from main RAM uploaded memory the game never filled
// and made every sound effect and menu tune crackle.

// Some MusyX builds inline aramUploadData into aramInit, leaving ARQPostRequest
// as the actual hardware boundary. Complete the transfer immediately and
// tail-call ARQ's completion routine with the request pointer. The caller
// increments its queue count after ARQPostRequest returns; MusyX's callback
// decrements it first, so the original bookkeeping still settles at zero.
// ARQPostRequest(ARQRequest*, owner, type, priority, source, dest, length,
// callback). The SDK fills the request in before queueing it, and callbacks
// read it back: the room streamer's completion callback finds its stream
// through request->owner, so leaving the struct unwritten hung Start Game.
#define ARQ_REQ_NEXT 0x00u
#define ARQ_REQ_OWNER 0x04u
#define ARQ_REQ_TYPE 0x08u
#define ARQ_REQ_PRIORITY 0x0Cu
#define ARQ_REQ_SOURCE 0x10u
#define ARQ_REQ_DEST 0x14u
#define ARQ_REQ_LENGTH 0x18u
#define ARQ_REQ_CALLBACK 0x1Cu
static void hle_ARQPostRequest(CPUState* cpu) {
    u32 request = hle_arg_u32(cpu, 0);
    u32 type = hle_arg_u32(cpu, 2);
    u32 source = hle_arg_u32(cpu, 4);
    u32 destination = hle_arg_u32(cpu, 5);
    u32 length = hle_arg_u32(cpu, 6);
    u32 callback = hle_arg_u32(cpu, 7);
    if (request != 0) {
        mem_write32(cpu, request + ARQ_REQ_NEXT, 0);
        mem_write32(cpu, request + ARQ_REQ_OWNER, hle_arg_u32(cpu, 1));
        mem_write32(cpu, request + ARQ_REQ_TYPE, type);
        mem_write32(cpu, request + ARQ_REQ_PRIORITY, hle_arg_u32(cpu, 3));
        mem_write32(cpu, request + ARQ_REQ_SOURCE, source);
        mem_write32(cpu, request + ARQ_REQ_DEST, destination);
        mem_write32(cpu, request + ARQ_REQ_LENGTH, length);
        mem_write32(cpu, request + ARQ_REQ_CALLBACK, callback);
    }
    if (type == 0) {
        aram_log(cpu, "ARQPostRequest", 0, source, destination, length);
        aram_dma_to_aram(cpu->ram, source, destination, length);
    } else {
        aram_log(cpu, "ARQPostRequest", 1, destination, source, length);
        watch_host_write(cpu, "ARQPostRequest", destination, length);
        aram_dma_to_ram(cpu->ram, destination, source, length);
    }
    if (callback) {
        cpu->gpr[3] = request;
        cpu->pc = callback;
        g_hle_tail_call = true;
    }
}

// ---------------------------------------------------------------------------
// DVD (disc) handlers
//
// The game's file system reads assets off the disc through the DVD SDK API. We
// never ran the apploader, so there is no in-memory FST and no DI hardware to
// stream sectors; the host owns the "drive" and serves these from the original
// ISO (dvd.c). Intercepting the high-level entry points keeps the SDK's async
// read state machine intact -- it polls the command block, which our reads
// complete synchronously by setting cb.state = DVD_STATE_END.
// ---------------------------------------------------------------------------
// DVDFileInfo / DVDCommandBlock field offsets (dolphin/dvd.h).
#define DVD_CB_STATE      0x0Cu
#define DVD_CB_CURRXFER   0x1Cu
#define DVD_CB_XFERRED    0x20u
#define DVD_FI_STARTADDR  0x30u
#define DVD_FI_LENGTH     0x34u
#define DVD_FI_CALLBACK   0x38u
#define DVD_STATE_END     0u

// DVDInit / DVDClose: the host owns the drive, so init is a no-op and close has
// nothing to cancel. Both report success.
static void hle_DVDInit(CPUState* cpu) { (void)cpu; }
// The DVDFileInfo of the open movie (/fmv/*.avi), 0 when none: a cutscene
// for fast-forward (cutscene_playing).
static u32 g_movie_file;

static void hle_DVDClose(CPUState* cpu) {
    if (hle_arg_u32(cpu, 0) == g_movie_file)
        g_movie_file = 0u;
    hle_set_u32(cpu, 1);  // TRUE
}

// The original status helpers consult the SDK DVD driver's `executing`
// command pointer and error flags. Host reads bypass that driver entirely, so
// those globals are stale and can leave nlServiceFileSystem spinning forever
// in DVD_STATE_BUSY after a synchronously completed read.
static void hle_DVDGetCommandBlockStatus(CPUState* cpu) {
    u32 block = hle_arg_u32(cpu, 0);
    s32 state = block ? (s32)mem_read32(cpu, block + DVD_CB_STATE) : DVD_STATE_END;
    hle_set_u32(cpu, state == 3 ? 1u : (u32)state);
}

static void hle_DVDGetDriveStatus(CPUState* cpu) {
    hle_set_u32(cpu, DVD_STATE_END);
}

// DVDConvertPathToEntrynum(const char* path) -> s32 entry (or -1).
// The SDK's current directory (DVDChangeDir). Relative paths resolve against
// it; the host keeps it as an absolute path into the disc image's FST.
static char g_dvd_cwd[256] = "/";

static void dvd_guest_path(CPUState* cpu, u32 address, char* out, size_t cap) {
    char path[256];
    hle_read_cstr(cpu, address, path, sizeof path);
    if (path[0] == '/')
        snprintf(out, cap, "%s", path);
    else
        snprintf(out, cap, "%s%s%s", g_dvd_cwd,
                 g_dvd_cwd[strlen(g_dvd_cwd) - 1] == '/' ? "" : "/", path);
}

static void hle_DVDConvertPathToEntrynum(CPUState* cpu) {
    char path[256];
    dvd_guest_path(cpu, hle_arg_u32(cpu, 0), path, sizeof path);
    s32 entry = dvd_path_to_entrynum(path);
    if (g_dvd_log)
        fprintf(stderr, "[dvd] entry '%s' -> %d\n", path, entry);
    hle_set_u32(cpu, (u32)entry);
}

// DVDChangeDir(dirName) -> BOOL
static void hle_DVDChangeDir(CPUState* cpu) {
    char path[256];
    dvd_guest_path(cpu, hle_arg_u32(cpu, 0), path, sizeof path);
    const bool ok = dvd_path_to_entrynum(path) >= 0;
    if (ok)
        snprintf(g_dvd_cwd, sizeof g_dvd_cwd, "%s", path);
    if (g_hle_log)
        fprintf(stderr, "[dvd] chdir '%s' -> %s\n", path, ok ? "ok" : "not found");
    hle_set_u32(cpu, ok ? 1u : 0u);
}

// DVDGetCurrentDir(path, maxlen) -> BOOL
static void hle_DVDGetCurrentDir(CPUState* cpu) {
    const u32 out = hle_arg_u32(cpu, 0);
    const u32 cap = hle_arg_u32(cpu, 1);
    u32 i = 0;
    for (; cap && i + 1u < cap && g_dvd_cwd[i] != '\0'; i++)
        mem_write8(cpu, out + i, (u8)g_dvd_cwd[i]);
    if (cap)
        mem_write8(cpu, out + i, 0);
    hle_set_u32(cpu, 1);
}

// DVDFastOpen(s32 entry, DVDFileInfo* fi) -> BOOL. Fills the file's disc offset
// and length, exactly as the SDK does from the FST.
static void hle_DVDFastOpen(CPUState* cpu) {
    s32 entry = (s32)hle_arg_u32(cpu, 0);
    u32 fi = hle_arg_u32(cpu, 1);
    u32 start = 0, length = 0;
    if (fi && dvd_entry_info(entry, &start, &length)) {
        mem_write32(cpu, fi + DVD_FI_STARTADDR, start);
        mem_write32(cpu, fi + DVD_FI_LENGTH, length);
        mem_write32(cpu, fi + DVD_FI_CALLBACK, 0);
        mem_write32(cpu, fi + DVD_CB_STATE, DVD_STATE_END);
        hle_set_u32(cpu, 1);  // TRUE
    } else {
        hle_set_u32(cpu, 0);  // FALSE
    }
}

// DVDOpen(path, fileInfo). The SDK resolves the entry through the FST in guest
// memory, which the host never loads (there is no apploader); resolve it from
// the disc image instead.
static void hle_DVDOpen(CPUState* cpu) {
    char path[256];
    dvd_guest_path(cpu, hle_arg_u32(cpu, 0), path, sizeof path);
    cpu->gpr[3] = (u32)dvd_path_to_entrynum(path);
    if ((s32)cpu->gpr[3] < 0) {
        if (g_hle_log)
            fprintf(stderr, "[dvd] open '%s' -> not found\n", path);
        hle_set_u32(cpu, 0);
        return;
    }
    if (g_dvd_log)
        fprintf(stderr, "[dvd] open '%s' (frame %llu)\n", path,
                (unsigned long long)(cpu->timebase / 675000ull));
    skip_intro_note_open(cpu, path);
    const size_t length = strlen(path);
    if (strncmp(path, "/fmv/", 5) == 0 && length > 4u &&
        strcmp(path + length - 4u, ".avi") == 0)
        g_movie_file = hle_arg_u32(cpu, 1);
    hle_DVDFastOpen(cpu);
}

// DVDReadAsyncPrio(DVDFileInfo* fi, void* addr, s32 len, s32 offset, cb, prio).
// Copies the file bytes immediately and marks the command block complete; the
// caller's poll loop (DVDGetCommandBlockStatus) then sees DVD_STATE_END.
// Every host DVD operation finishes at once: mark the block done and run the
// completion callback, callback(s32 result, DVDCommandBlock* block), the way the
// driver's interrupt path would, once the caller is past the call
// (DVD_CALLBACK_VISITS).
static void dvd_complete(CPUState* cpu, u32 block, u32 callback, s32 result,
                         u32 transferred) {
    if (block) {
        mem_write32(cpu, block + DVD_CB_STATE, DVD_STATE_END);
        mem_write32(cpu, block + DVD_CB_CURRXFER, transferred);
        mem_write32(cpu, block + DVD_CB_XFERRED, transferred);
    }
    queue_guest_callback_after(cpu, callback, result, (s32)block);
}

static void hle_DVDReadAsyncPrio(CPUState* cpu) {
    u32 fi = hle_arg_u32(cpu, 0);
    u32 addr = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    u32 offset = hle_arg_u32(cpu, 3);
    u32 callback = hle_arg_u32(cpu, 4);

    u32 start = mem_read32(cpu, fi + DVD_FI_STARTADDR);
    // A state saved during a movie opens nothing when it is loaded: the movie's
    // own reads say it is playing (it is shown as video, and can fast-forward).
    if (g_movie_file == 0u && dvd_in_directory("/fmv", start))
        g_movie_file = fi;
    if (g_dvd_log)
        fprintf(stderr, "[dvd] read fi=0x%08X disc=0x%08X+0x%X len=0x%X (file 0x%X) addr=0x%08X "
                        "cb=0x%08X lr=0x%08X frame=%llu\n",
                fi, start, offset, length, mem_read32(cpu, fi + DVD_FI_STARTADDR + 4u), addr,
                callback, cpu->lr, (unsigned long long)(cpu->timebase / 675000ull));
    watch_host_write(cpu, "DVDReadAsyncPrio", addr, length);
    dvd_read_to_guest(cpu, addr, start + offset, length);
    mem_write32(cpu, fi + DVD_FI_CALLBACK, callback);
    dvd_complete(cpu, fi, callback, (s32)length, length);
    hle_set_u32(cpu, 1);  // TRUE (queued)
}

// DVDReadPrio(fileInfo, addr, length, offset, prio): synchronous, returns bytes read.
static void hle_DVDReadPrio(CPUState* cpu) {
    u32 fi = hle_arg_u32(cpu, 0);
    u32 addr = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    u32 offset = hle_arg_u32(cpu, 3);
    if (g_hle_log)
        fprintf(stderr, "[dvd] readprio addr=0x%08X len=%u disc=0x%08X lr=0x%08X\n",
                addr, length, mem_read32(cpu, fi + DVD_FI_STARTADDR) + offset,
                cpu->lr);
    watch_host_write(cpu, "DVDReadPrio", addr, length);
    dvd_read_to_guest(cpu, addr, mem_read32(cpu, fi + DVD_FI_STARTADDR) + offset, length);
    dvd_complete(cpu, fi, 0, 0, length);
    hle_set_u32(cpu, length);
}

// DVDReadAbsAsyncPrio(block, addr, length, discOffset, callback, prio)
static void hle_DVDReadAbsAsyncPrio(CPUState* cpu) {
    u32 block = hle_arg_u32(cpu, 0);
    u32 addr = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    if (g_hle_log)
        fprintf(stderr, "[dvd] readabs addr=0x%08X len=%u disc=0x%08X cb=0x%08X\n",
                addr, length, hle_arg_u32(cpu, 3), hle_arg_u32(cpu, 4));
    watch_host_write(cpu, "DVDReadAbsAsyncPrio", addr, length);
    dvd_read_to_guest(cpu, addr, hle_arg_u32(cpu, 3), length);
    dvd_complete(cpu, block, hle_arg_u32(cpu, 4), (s32)length, length);
    hle_set_u32(cpu, 1);
}

// DVDReadDiskID(block, diskID, callback): the 0x20-byte disc header.
static void hle_DVDReadDiskID(CPUState* cpu) {
    u32 block = hle_arg_u32(cpu, 0);
    dvd_read_to_guest(cpu, hle_arg_u32(cpu, 1), 0, 0x20u);
    dvd_complete(cpu, block, hle_arg_u32(cpu, 2), 0x20, 0x20u);
    hle_set_u32(cpu, 1);
}

// DVDInquiryAsync(block, DVDDriveInfo* info, callback): a retail drive's reply.
static void hle_DVDInquiryAsync(CPUState* cpu) {
    u32 block = hle_arg_u32(cpu, 0);
    u32 info = hle_arg_u32(cpu, 1);
    for (u32 i = 0; i < 0x20u; i += 4u)
        mem_write32(cpu, info + i, 0);
    mem_write16(cpu, info + 0u, 0x0002u);       // revisionLevel
    mem_write16(cpu, info + 2u, 0x0006u);       // deviceCode
    mem_write32(cpu, info + 4u, 0x20020402u);   // releaseDate
    dvd_complete(cpu, block, hle_arg_u32(cpu, 2), 0x20, 0x20u);
    hle_set_u32(cpu, 1);
}

// Commands with nothing for the host drive to do: cancel, seek and the audio
// streaming requests (DTK). They succeed at once; the streamed music itself is
// played by the host from the disc image (see the DTK notes in audio.c).
// DVD*Async(block, ..., callback) with the callback as the last argument.
static void dvd_async_ok(CPUState* cpu, u32 callback_arg) {
    dvd_complete(cpu, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, callback_arg), 0, 0);
    hle_set_u32(cpu, 1);
}
static void hle_DVDCancelAsync(CPUState* cpu) { dvd_async_ok(cpu, 1); }
static void hle_DVDCancel(CPUState* cpu) {
    dvd_complete(cpu, hle_arg_u32(cpu, 0), 0, 0, 0);
    hle_set_u32(cpu, 0);
}
static void hle_DVDCancelAll(CPUState* cpu) { hle_set_u32(cpu, 0); }
static void hle_DVDCheckDisk(CPUState* cpu) { hle_set_u32(cpu, 1); }
static void hle_DVDGetCurrentDiskID(CPUState* cpu) { hle_set_u32(cpu, 0x80000000u); }
static void hle_DVDReset(CPUState* cpu) { (void)cpu; }

// Disc audio streaming (DTK): the drive plays a prepared byte range of an .adp
// file into the AI stream; dtk.c decodes it from the image (see audio.c for the
// AI side). Replies follow Dolphin's DVDInterface: the play address is in
// 4-byte units, the status is 1 while a stream plays.
// DVDPrepareStreamAsync(fileInfo, length, offset, callback); length 0 = to end.
static void hle_DVDPrepareStreamAsync(CPUState* cpu) {
    const u32 fi = hle_arg_u32(cpu, 0);
    const u32 length = hle_arg_u32(cpu, 1);
    const u32 offset = hle_arg_u32(cpu, 2);
    const u32 start = mem_read32(cpu, fi + DVD_FI_STARTADDR);
    const u32 file_length = mem_read32(cpu, fi + DVD_FI_LENGTH);
    dtk_prepare(start + offset,
                length != 0u ? length : file_length - offset);
    dvd_complete(cpu, fi, hle_arg_u32(cpu, 3), 0, 0);
    hle_set_u32(cpu, 1);
}
// DVDPrepareStreamAbsAsync(block, length, discOffset, callback)
static void hle_DVDPrepareStreamAbsAsync(CPUState* cpu) {
    dtk_prepare(hle_arg_u32(cpu, 2), hle_arg_u32(cpu, 1));
    dvd_complete(cpu, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 3), 0, 0);
    hle_set_u32(cpu, 1);
}
static void hle_DVDCancelStreamAsync(CPUState* cpu) {
    dtk_cancel();
    dvd_async_ok(cpu, 1);
}
static void hle_DVDStopStreamAtEndAsync(CPUState* cpu) {
    dtk_stop_at_end();
    dvd_async_ok(cpu, 1);
}
static void hle_DVDGetStreamErrorStatusAsync(CPUState* cpu) {
    dvd_complete(cpu, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1),
                 dtk_active() ? 1 : 0, 0);
    hle_set_u32(cpu, 1);
}
static void hle_DVDGetStreamPlayAddrAsync(CPUState* cpu) {
    dvd_complete(cpu, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1),
                 (s32)(dtk_play_address() >> 2), 0);
    hle_set_u32(cpu, 1);
}

// ---------------------------------------------------------------------------
// CARD handlers
//
// GXRuntime owns a persistent, game-independent virtual card. These handlers
// translate the G4QE01 SDK ABI and guest structs onto that service. The
// executable configures slot A, and slot B when it has a card for it.
// ---------------------------------------------------------------------------
#define CARD_FILE_INFO_CHAN 0x00u
#define CARD_FILE_INFO_FILENO 0x04u
#define CARD_FILE_INFO_OFFSET 0x08u
#define CARD_FILE_INFO_LENGTH 0x0Cu
#define CARD_FILE_INFO_IBLOCK 0x10u

#define CARD_STAT_FILENAME 0x00u
#define CARD_STAT_LENGTH 0x20u
#define CARD_STAT_TIME 0x24u
#define CARD_STAT_GAME 0x28u
#define CARD_STAT_COMPANY 0x2Cu
#define CARD_STAT_BANNER_FORMAT 0x2Eu
#define CARD_STAT_ICON_ADDRESS 0x30u
#define CARD_STAT_ICON_FORMAT 0x34u
#define CARD_STAT_ICON_SPEED 0x36u
#define CARD_STAT_COMMENT_ADDRESS 0x38u
#define CARD_STAT_OFFSET_BANNER 0x3Cu
#define CARD_STAT_OFFSET_BANNER_TLUT 0x40u
#define CARD_STAT_OFFSET_ICON 0x44u
#define CARD_STAT_OFFSET_ICON_TLUT 0x64u
#define CARD_STAT_OFFSET_DATA 0x68u

static DolMemoryCard* card_for_channel(s32 channel) {
    return channel == 0 ? g_memory_card : channel == 1 ? g_memory_card_b : NULL;
}

static s32 card_invalid_channel_result(s32 channel) {
    return (channel < 0 || channel >= 2) ? DOL_CARD_RESULT_FATAL
                                         : DOL_CARD_RESULT_NO_CARD;
}

static void card_set_async_result(CPUState* cpu, s32 channel, s32 result,
                                  u32 callback) {
    if (result >= 0 && callback != 0 &&
        !queue_guest_callback(callback, channel, result))
        result = DOL_CARD_RESULT_IO_ERROR;
    hle_set_u32(cpu, (u32)result);
}

static void card_write_file_info(CPUState* cpu, u32 address, s32 channel,
                                 s32 file_no) {
    mem_write32(cpu, address + CARD_FILE_INFO_CHAN, (u32)channel);
    mem_write32(cpu, address + CARD_FILE_INFO_FILENO, (u32)file_no);
    mem_write32(cpu, address + CARD_FILE_INFO_OFFSET, 0);
    mem_write32(cpu, address + CARD_FILE_INFO_LENGTH, 0);
    mem_write16(cpu, address + CARD_FILE_INFO_IBLOCK,
                (u16)(DOL_CARD_SYSTEM_BLOCKS + (u32)file_no));
}

static void card_update_icon_offsets(CPUState* cpu, u32 address,
                                     const DolMemoryCardStat* stat) {
    u32 offset = stat->icon_address;
    bool icon_tlut = false;
    u8 banner_format = stat->banner_format & 3u;
    if (stat->icon_address == 0xFFFFFFFFu) {
        banner_format = 0;
        offset = 0;
    }

    if (banner_format == 1u) {
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER, offset);
        offset += 96u * 32u;
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER_TLUT, offset);
        offset += 2u * 256u;
    } else if (banner_format == 2u) {
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER, offset);
        offset += 2u * 96u * 32u;
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER_TLUT, 0xFFFFFFFFu);
    } else {
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER, 0xFFFFFFFFu);
        mem_write32(cpu, address + CARD_STAT_OFFSET_BANNER_TLUT, 0xFFFFFFFFu);
    }

    for (u32 i = 0; i < 8u; i++) {
        u32 format = (stat->icon_format >> (2u * i)) & 3u;
        if (format == 1u) {
            mem_write32(cpu, address + CARD_STAT_OFFSET_ICON + i * 4u,
                        offset);
            offset += 32u * 32u;
            icon_tlut = true;
        } else if (format == 2u) {
            mem_write32(cpu, address + CARD_STAT_OFFSET_ICON + i * 4u,
                        offset);
            offset += 2u * 32u * 32u;
        } else {
            mem_write32(cpu, address + CARD_STAT_OFFSET_ICON + i * 4u,
                        0xFFFFFFFFu);
        }
    }
    if (icon_tlut) {
        mem_write32(cpu, address + CARD_STAT_OFFSET_ICON_TLUT, offset);
        offset += 2u * 256u;
    } else {
        mem_write32(cpu, address + CARD_STAT_OFFSET_ICON_TLUT, 0xFFFFFFFFu);
    }
    mem_write32(cpu, address + CARD_STAT_OFFSET_DATA, offset);
}

static void card_write_status(CPUState* cpu, u32 address,
                              const DolMemoryCardStat* stat) {
    const bool has_icon_data = stat->icon_address != 0xFFFFFFFFu;
    for (u32 i = 0; i < DOL_CARD_FILENAME_MAX; i++)
        mem_write8(cpu, address + CARD_STAT_FILENAME + i,
                   (u8)stat->file_name[i]);
    mem_write32(cpu, address + CARD_STAT_LENGTH, stat->length);
    mem_write32(cpu, address + CARD_STAT_TIME, stat->time);
    for (u32 i = 0; i < 4u; i++)
        mem_write8(cpu, address + CARD_STAT_GAME + i, stat->game_code[i]);
    for (u32 i = 0; i < 2u; i++)
        mem_write8(cpu, address + CARD_STAT_COMPANY + i, stat->company[i]);
    mem_write8(cpu, address + CARD_STAT_BANNER_FORMAT,
               has_icon_data ? stat->banner_format : 0);
    mem_write32(cpu, address + CARD_STAT_ICON_ADDRESS, stat->icon_address);
    mem_write16(cpu, address + CARD_STAT_ICON_FORMAT,
                has_icon_data ? stat->icon_format : 0);
    mem_write16(cpu, address + CARD_STAT_ICON_SPEED,
                has_icon_data ? stat->icon_speed : 0);
    mem_write32(cpu, address + CARD_STAT_COMMENT_ADDRESS,
                stat->comment_address);
    card_update_icon_offsets(cpu, address, stat);
}

static void card_read_status(CPUState* cpu, u32 address,
                             DolMemoryCardStat* stat) {
    memset(stat, 0, sizeof(*stat));
    stat->banner_format =
        mem_read8(cpu, address + CARD_STAT_BANNER_FORMAT);
    stat->icon_address =
        mem_read32(cpu, address + CARD_STAT_ICON_ADDRESS);
    stat->icon_format =
        mem_read16(cpu, address + CARD_STAT_ICON_FORMAT);
    stat->icon_speed =
        mem_read16(cpu, address + CARD_STAT_ICON_SPEED);
    stat->comment_address =
        mem_read32(cpu, address + CARD_STAT_COMMENT_ADDRESS);
}

static void hle_CARDInit(CPUState* cpu) {
    (void)cpu;
}

static void hle_CARDProbe(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u16 size_mbits = 0;
    u32 sector_size = 0;
    hle_set_u32(cpu,
                dol_card_probe(card_for_channel(channel), &size_mbits,
                               &sector_size) == DOL_CARD_RESULT_READY ? 1u : 0u);
}

static void hle_CARDProbeEx(CPUState* cpu) {
    static unsigned probe_log_count;
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 memory_size_address = hle_arg_u32(cpu, 1);
    u32 sector_size_address = hle_arg_u32(cpu, 2);
    DolMemoryCard* card = card_for_channel(channel);
    u16 size_mbits = 0;
    u32 sector_size = 0;
    s32 result = card != NULL
                     ? dol_card_probe(card, &size_mbits, &sector_size)
                     : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY) {
        if (memory_size_address != 0)
            mem_write32(cpu, memory_size_address, size_mbits);
        if (sector_size_address != 0)
            mem_write32(cpu, sector_size_address, sector_size);
    }
    if (g_card_log &&
        (probe_log_count < 32u || (probe_log_count % 600u) == 0u))
        fprintf(stderr,
                "[card] CARDProbeEx channel=%d result=%d size=%u sector=%u\n",
                channel, result, size_mbits, sector_size);
    probe_log_count++;
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDGetResultCode(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    DolMemoryCard* card = card_for_channel(channel);
    hle_set_u32(cpu,
                (u32)(card != NULL ? dol_card_last_result(card)
                                   : card_invalid_channel_result(channel)));
}

static void hle_CARDGetFastMode(CPUState* cpu) {
    hle_set_u32(cpu, 0u);
}

static void hle_CARDGetXferredBytes(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    hle_set_u32(cpu, dol_card_transferred_bytes(card_for_channel(channel)));
}

static void hle_CARDUnmount(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_unmount(card)
                              : card_invalid_channel_result(channel);
    if (g_card_log)
        fprintf(stderr, "[card] CARDUnmount channel=%d result=%d\n",
                channel, result);
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDClose(CPUState* cpu) {
    u32 file_info = hle_arg_u32(cpu, 0);
    s32 channel =
        file_info != 0 ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_CHAN)
                       : -1;
    s32 file_no =
        file_info != 0
            ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_FILENO)
            : -1;
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_close_file(card, file_no)
                              : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY)
        mem_write32(cpu, file_info + CARD_FILE_INFO_CHAN, 0xFFFFFFFFu);
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDMountAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 callback = hle_arg_u32(cpu, 3);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_mount(card)
                              : card_invalid_channel_result(channel);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDMountAsync channel=%d result=%d callback=0x%08X\n",
                channel, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDCheckAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 callback = hle_arg_u32(cpu, 1);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_check(card)
                              : card_invalid_channel_result(channel);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDCheckAsync channel=%d result=%d callback=0x%08X\n",
                channel, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDCheckExAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 transferred_address = hle_arg_u32(cpu, 1);
    u32 callback = hle_arg_u32(cpu, 2);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_check(card)
                              : card_invalid_channel_result(channel);
    if (transferred_address != 0)
        mem_write32(cpu, transferred_address, 0);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDFreeBlocks(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 bytes_address = hle_arg_u32(cpu, 1);
    u32 files_address = hle_arg_u32(cpu, 2);
    DolMemoryCard* card = card_for_channel(channel);
    u32 bytes_free = 0;
    u32 files_free = 0;
    s32 result =
        card != NULL
            ? dol_card_free_space(card, &bytes_free, &files_free)
            : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY) {
        if (bytes_address != 0)
            mem_write32(cpu, bytes_address, bytes_free);
        if (files_address != 0)
            mem_write32(cpu, files_address, files_free);
    }
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDFreeBlocks channel=%d result=%d bytes=%u files=%u\n",
                channel, result, bytes_free, files_free);
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDOpen(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 name_address = hle_arg_u32(cpu, 1);
    u32 file_info = hle_arg_u32(cpu, 2);
    char name[DOL_CARD_FILENAME_MAX + 2u];
    hle_read_cstr(cpu, name_address, name, sizeof name);
    DolMemoryCard* card = card_for_channel(channel);
    s32 file_no = -1;
    u32 length = 0;
    s32 result =
        card != NULL ? dol_card_open_file(card, name, &file_no, &length)
                     : card_invalid_channel_result(channel);
    (void)length;
    if (result == DOL_CARD_RESULT_READY && file_info != 0)
        card_write_file_info(cpu, file_info, channel, file_no);
    else if (file_info != 0)
        mem_write32(cpu, file_info + CARD_FILE_INFO_CHAN, 0xFFFFFFFFu);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDOpen channel=%d name='%s' result=%d file=%d "
                "length=%u\n",
                channel, name, result, file_no, length);
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDCreateAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 name_address = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    u32 file_info = hle_arg_u32(cpu, 3);
    u32 callback = hle_arg_u32(cpu, 4);
    char name[DOL_CARD_FILENAME_MAX + 2u];
    hle_read_cstr(cpu, name_address, name, sizeof name);
    DolMemoryCard* card = card_for_channel(channel);
    s32 file_no = -1;
    s32 result =
        card != NULL
            ? dol_card_create_file(card, name, length, &file_no)
            : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY && file_info != 0)
        card_write_file_info(cpu, file_info, channel, file_no);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDCreateAsync channel=%d name='%s' length=%u "
                "result=%d file=%d callback=0x%08X\n",
                channel, name, length, result, file_no, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDDeleteAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 name_address = hle_arg_u32(cpu, 1);
    u32 callback = hle_arg_u32(cpu, 2);
    char name[DOL_CARD_FILENAME_MAX + 2u];
    hle_read_cstr(cpu, name_address, name, sizeof name);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result =
        card != NULL ? dol_card_delete_file(card, name)
                     : card_invalid_channel_result(channel);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDDeleteAsync channel=%d name='%s' result=%d "
                "callback=0x%08X\n",
                channel, name, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDReadAsync(CPUState* cpu) {
    u32 file_info = hle_arg_u32(cpu, 0);
    u32 buffer = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    u32 offset = hle_arg_u32(cpu, 3);
    u32 callback = hle_arg_u32(cpu, 4);
    s32 channel =
        file_info != 0 ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_CHAN)
                       : -1;
    s32 file_no =
        file_info != 0
            ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_FILENO)
            : -1;
    DolMemoryCard* card = card_for_channel(channel);
    u8* bytes = length != 0 ? (u8*)malloc(length) : NULL;
    s32 result = length != 0 && bytes == NULL
                     ? DOL_CARD_RESULT_IO_ERROR
                     : (card != NULL
                            ? dol_card_read_file(card, file_no, offset, bytes,
                                                 length)
                            : card_invalid_channel_result(channel));
    if (result == DOL_CARD_RESULT_READY)
        copy_host_to_guest(cpu, buffer, bytes, length);
    free(bytes);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDReadAsync channel=%d file=%d offset=%u length=%u "
                "result=%d callback=0x%08X\n",
                channel, file_no, offset, length, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDWriteAsync(CPUState* cpu) {
    u32 file_info = hle_arg_u32(cpu, 0);
    u32 buffer = hle_arg_u32(cpu, 1);
    u32 length = hle_arg_u32(cpu, 2);
    u32 offset = hle_arg_u32(cpu, 3);
    u32 callback = hle_arg_u32(cpu, 4);
    s32 channel =
        file_info != 0 ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_CHAN)
                       : -1;
    s32 file_no =
        file_info != 0
            ? (s32)mem_read32(cpu, file_info + CARD_FILE_INFO_FILENO)
            : -1;
    DolMemoryCard* card = card_for_channel(channel);
    u8* bytes = length != 0 ? (u8*)malloc(length) : NULL;
    s32 result = length != 0 && bytes == NULL
                     ? DOL_CARD_RESULT_IO_ERROR
                     : DOL_CARD_RESULT_READY;
    if (result == DOL_CARD_RESULT_READY)
        copy_guest_to_host(cpu, buffer, bytes, length);
    if (result == DOL_CARD_RESULT_READY)
        result = card != NULL
                     ? dol_card_write_file(card, file_no, offset, bytes, length)
                     : card_invalid_channel_result(channel);
    free(bytes);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDWriteAsync channel=%d file=%d offset=%u "
                "length=%u result=%d callback=0x%08X\n",
                channel, file_no, offset, length, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDGetStatus(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    s32 file_no = (s32)hle_arg_u32(cpu, 1);
    u32 status_address = hle_arg_u32(cpu, 2);
    DolMemoryCard* card = card_for_channel(channel);
    DolMemoryCardStat status;
    s32 result =
        card != NULL ? dol_card_get_status(card, file_no, &status)
                     : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY && status_address != 0)
        card_write_status(cpu, status_address, &status);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDGetStatus channel=%d file=%d result=%d\n",
                channel, file_no, result);
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDSetStatusAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    s32 file_no = (s32)hle_arg_u32(cpu, 1);
    u32 status_address = hle_arg_u32(cpu, 2);
    u32 callback = hle_arg_u32(cpu, 3);
    DolMemoryCard* card = card_for_channel(channel);
    DolMemoryCardStat status;
    card_read_status(cpu, status_address, &status);
    s32 result;
    if ((status.icon_address != 0xFFFFFFFFu &&
         status.icon_address >= 512u) ||
        (status.comment_address != 0xFFFFFFFFu &&
         status.comment_address % DOL_CARD_SECTOR_SIZE >
             DOL_CARD_SECTOR_SIZE - 64u)) {
        result = DOL_CARD_RESULT_FATAL;
    } else {
        result = card != NULL ? dol_card_set_status(card, file_no, &status)
                              : card_invalid_channel_result(channel);
    }
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDSetStatusAsync channel=%d file=%d result=%d "
                "callback=0x%08X\n",
                channel, file_no, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static void hle_CARDGetSerialNo(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 serial_address = hle_arg_u32(cpu, 1);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_check(card)
                              : card_invalid_channel_result(channel);
    if (result == DOL_CARD_RESULT_READY && serial_address != 0)
        mem_write64(cpu, serial_address, dol_card_serial(card));
    hle_set_u32(cpu, (u32)result);
}

static void hle_CARDFormatAsync(CPUState* cpu) {
    s32 channel = (s32)hle_arg_u32(cpu, 0);
    u32 callback = hle_arg_u32(cpu, 1);
    DolMemoryCard* card = card_for_channel(channel);
    s32 result = card != NULL ? dol_card_format(card)
                              : card_invalid_channel_result(channel);
    if (g_card_log)
        fprintf(stderr,
                "[card] CARDFormatAsync channel=%d result=%d callback=0x%08X\n",
                channel, result, callback);
    card_set_async_result(cpu, channel, result, callback);
}

static u32 guest_hash_bytes(const void* data, u32 bytes) {
    const u8* p = (const u8*)data;
    u32 hash = 2166136261u;
    for (u32 i = 0; i < bytes; i++)
        hash = (hash ^ p[i]) * 16777619u;
    return hash ? hash : 1u;
}

static u32 guest_hash(CPUState* cpu, u32 address, u32 bytes,
                      u32* hashed_bytes) {
    u32 available = 0;
    const void* data = mmio_guest_pointer(cpu, address, &available);
    if (data == NULL || bytes == 0 || available == 0) {
        if (hashed_bytes != NULL)
            *hashed_bytes = 0;
        return 0;
    }
    if (bytes > available)
        bytes = available;
    if (hashed_bytes != NULL)
        *hashed_bytes = bytes;
    return guest_hash_bytes(data, bytes);
}

#define THP_SIMPLE_CONTROL 0x8032F000u

static f32 guest_read_f32(CPUState* cpu, u32 address) {
    u32 bits = mem_read32(cpu, address);
    f32 value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

#ifdef ED_AURORA
// ---------------------------------------------------------------------------
// Aurora graphics metadata
//
// Raw writes to the GameCube write-gather pipe are forwarded by mmio.c into
// Aurora's GX FIFO. Most GX state therefore needs no per-function marshalling.
// Pointer-bearing commands are the exception: the guest encodes 32-bit
// GameCube physical addresses, while Aurora needs native host pointers. Track
// the guest objects selected by GX and emit Aurora metadata immediately before
// each draw, after the guest's raw texture/state commands are already queued.
// ---------------------------------------------------------------------------
#define GX_MAX_TEXTURES 8u
#define GX_MAX_TLUTS    20u

typedef struct {
    bool valid;
    u32 object;
    u32 guest_data;
    u32 width;
    u32 height;
    u32 format;
    u32 tlut;
    u32 version;
    u32 emitted_version;
    u32 data_bytes;
    u32 data_hash;
    u8 flags;
} GxTextureBinding;

typedef struct {
    bool valid;
    u32 object;
    u32 guest_data;
    u32 format;
    u32 version;
    u32 emitted_version;
    u32 data_bytes;
    u32 data_hash;
    u16 entries;
} GxTlutBinding;

static GxTextureBinding g_textures[GX_MAX_TEXTURES];
static GxTlutBinding g_tluts[GX_MAX_TLUTS];
static u32 g_array_address[32];
static u8 g_array_stride[32];
static unsigned g_gx_begin_count;
static unsigned g_gx_array_count;
// Per-frame accounting of indexed-array uploads. Aurora uploads each distinct
// indexed array's *whole advertised size* into a fixed, non-growable 8 MB
// per-frame storage buffer (aurora/lib/gfx StorageBufferSize); if the sum of
// all arrays bound in one frame exceeds that, the non-owned ByteBuffer aborts
// (ByteBuffer::resize, m_owned==false). We watch the running total so a future
// heavy scene warns loudly instead of crashing silently.
static u64 g_frame_array_bytes;
static unsigned g_frame_array_calls;
static u64 g_frame_array_bytes_peak;
static bool g_array_budget_warned;
// Aurora's per-frame storage buffer is 8 MB; warn once past 75% of it.
enum { AURORA_STORAGE_BUDGET = 8u * 1024u * 1024u };
enum { ARRAY_UPLOAD_WARN_BYTES = (AURORA_STORAGE_BUDGET * 3u) / 4u };
// GXSetArray carries no vertex count (smstrikers-decomp NL/glx/glxSend.cpp:1708
// passes only base+stride). With the local Aurora span patch live, push_gx_draw
// uploads only each draw's REAL indexed span min(array.size,(maxidx+1)*stride),
// so we advertise the FULL resolvable range and let the span patch bound the
// actual upload. No vertex cap is needed, and a cap can ONLY truncate geometry:
// the old flat 2048 cap truncated gameplay player/pitch meshes (which index
// >2048 verts per base) and collapsed the whole 3D scene to the clear color.
// g_max_array_verts is therefore an OPTIONAL DEBUG CEILING ONLY; 0 (the default)
// means uncapped. Set ED_MAX_ARRAY_VERTS only to deliberately truncate.
static u32 g_max_array_verts = 0u;
static unsigned g_vi_wait_count;
static unsigned g_movie_texture_load_count;
static u64 g_movie_cadence_present_count;
static u64 g_movie_cadence_texframe_changes;
static double g_movie_cadence_start_time;
static s32 g_movie_cadence_last_texframe;
static bool g_movie_cadence_started;

static void* graphics_guest_pointer(CPUState* cpu, u32 address, u32* available) {
    return mmio_guest_pointer(cpu, address, available);
}

static u32 gx_texture_base_bytes(u32 width, u32 height, u32 format) {
    u32 shift_x = 2;
    u32 shift_y = 2;
    switch (format) {
    case 0x00u: // GX_TF_I4
    case 0x08u: // GX_TF_C4
    case 0x0Eu: // GX_TF_CMPR
    case 0x20u: // GX_CTF_R4
    case 0x30u: // GX_CTF_Z4
        shift_x = 3;
        shift_y = 3;
        break;
    case 0x01u: // GX_TF_I8
    case 0x02u: // GX_TF_IA4
    case 0x09u: // GX_TF_C8
    case 0x11u: // GX_TF_Z8
    case 0x22u: // GX_CTF_RA4
    case 0x27u: // GX_CTF_A8
    case 0x28u: // GX_CTF_R8
    case 0x29u: // GX_CTF_G8
    case 0x2Au: // GX_CTF_B8
    case 0x39u: // GX_CTF_Z8M
    case 0x3Au: // GX_CTF_Z8L
        shift_x = 3;
        shift_y = 2;
        break;
    default:
        shift_x = 2;
        shift_y = 2;
        break;
    }

    const u32 tile_x = (width + (1u << shift_x) - 1u) >> shift_x;
    const u32 tile_y = (height + (1u << shift_y) - 1u) >> shift_y;
    const u32 block_bits = (format == 0x06u || format == 0x16u) ? 64u : 32u;
    return block_bits * tile_x * tile_y;
}

static u32 gx_hash_token_mix(u32 hash, u32 value) {
    for (u32 i = 0; i < 4u; i++) {
        hash = (hash ^ (u8)(value >> (i * 8u))) * 16777619u;
    }
    return hash ? hash : 1u;
}

static u32 gx_texture_resource_version(u32 width, u32 height, u32 format,
                                       u32 tlut, u8 flags,
                                       u32 data_bytes, u32 data_hash) {
    u32 hash = 2166136261u;
    hash = gx_hash_token_mix(hash, 0x54455831u);
    hash = gx_hash_token_mix(hash, width);
    hash = gx_hash_token_mix(hash, height);
    hash = gx_hash_token_mix(hash, format);
    hash = gx_hash_token_mix(hash, tlut);
    hash = gx_hash_token_mix(hash, flags);
    hash = gx_hash_token_mix(hash, data_bytes);
    return gx_hash_token_mix(hash, data_hash);
}

static u32 gx_tlut_resource_version(u32 format, u16 entries, u32 data_bytes,
                                    u32 data_hash) {
    u32 hash = 2166136261u;
    hash = gx_hash_token_mix(hash, 0x544C5431u);
    hash = gx_hash_token_mix(hash, format);
    hash = gx_hash_token_mix(hash, entries);
    hash = gx_hash_token_mix(hash, data_bytes);
    return gx_hash_token_mix(hash, data_hash);
}

static bool thp_movie_plane_generation(CPUState* cpu, u32 guest_data,
                                       u32 width, u32 height, u32 format,
                                       u32* data_bytes, u32* data_hash,
                                       u32* cache_object) {
    if (format != 1u)
        return false;

    const u32 base = THP_SIMPLE_CONTROL;
    const u32 y = mem_read32(cpu, base + 0x15Cu);
    const u32 u = mem_read32(cpu, base + 0x160u);
    const u32 v = mem_read32(cpu, base + 0x164u);
    bool matches_plane = false;
    if (guest_data == y && width == 512u && height == 416u)
        matches_plane = true;
    else if ((guest_data == u || guest_data == v) &&
             width == 256u && height == 208u)
        matches_plane = true;
    if (!matches_plane)
        return false;

    const s32 tex_frame = (s32)mem_read32(cpu, base + 0x168u);
    if (tex_frame < 0)
        return false;

    const u32 bytes = gx_texture_base_bytes(width, height, format);
    u32 hash = 2166136261u;
    hash = gx_hash_token_mix(hash, 0x54485031u);
    hash = gx_hash_token_mix(hash, guest_data);
    hash = gx_hash_token_mix(hash, (u32)tex_frame);
    hash = gx_hash_token_mix(hash, width);
    hash = gx_hash_token_mix(hash, height);
    hash = gx_hash_token_mix(hash, format);
    if (data_bytes != NULL)
        *data_bytes = bytes;
    if (data_hash != NULL)
        *data_hash = hash;
    if (cache_object != NULL)
        *cache_object = guest_data;
    return true;
}

static double host_time_seconds(void) {
    struct timespec ts;
#if defined(__PROSPERO__)
    clock_gettime(CLOCK_REALTIME, &ts);  // the console's C library has no timespec_get
#else
    timespec_get(&ts, TIME_UTC);
#endif
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static u32 thp_audio_valid_samples(CPUState* cpu, u32* output_valid) {
    const u32 base = THP_SIMPLE_CONTROL;
    u32 total = 0;
    for (u32 i = 0; i < 6u; i++)
        total += mem_read32(cpu, base + 0x16Cu + i * 12u + 8u);

    if (output_valid != NULL) {
        const u32 output_index = mem_read32(cpu, base + 0x1B8u);
        *output_valid = output_index < 6u
            ? mem_read32(cpu, base + 0x16Cu + output_index * 12u + 8u)
            : 0u;
    }
    return total;
}

static void movie_cadence_present(CPUState* cpu) {
    if (!g_movie_cadence_log)
        return;

    const u32 base = THP_SIMPLE_CONTROL;
    if (mem_read8(cpu, base + 0x6Cu) == 0u) {
        g_movie_cadence_started = false;
        return;
    }

    const s32 tex_frame = (s32)mem_read32(cpu, base + 0x168u);
    const double now = host_time_seconds();
    if (!g_movie_cadence_started) {
        g_movie_cadence_started = true;
        g_movie_cadence_start_time = now;
        g_movie_cadence_present_count = 0;
        g_movie_cadence_texframe_changes = 0;
        g_movie_cadence_last_texframe = tex_frame;
    }

    g_movie_cadence_present_count++;
    if (tex_frame != g_movie_cadence_last_texframe) {
        g_movie_cadence_texframe_changes++;
        g_movie_cadence_last_texframe = tex_frame;
    }

    const double elapsed = now - g_movie_cadence_start_time;
    if (elapsed >= 1.0) {
        u32 audio_output_valid = 0;
        const u32 audio_valid = thp_audio_valid_samples(cpu, &audio_output_valid);
        fprintf(stderr,
                "[movie-cadence] seconds=%.3f presents=%llu "
                "texframe_changes=%llu last_texframe=%d audio_dec=%u "
                "audio_out=%u audio_valid=%u audio_out_valid=%u\n",
                elapsed,
                (unsigned long long)g_movie_cadence_present_count,
                (unsigned long long)g_movie_cadence_texframe_changes,
                g_movie_cadence_last_texframe,
                mem_read32(cpu, base + 0x1B4u),
                mem_read32(cpu, base + 0x1B8u),
                audio_valid,
                audio_output_valid);
        g_movie_cadence_start_time = now;
        g_movie_cadence_present_count = 0;
        g_movie_cadence_texframe_changes = 0;
    }
}

static void guest_write_f32(CPUState* cpu, u32 address, f32 value) {
    u32 bits;
    memcpy(&bits, &value, sizeof bits);
    mem_write32(cpu, address, bits);
}

// PSMTXConcat is pure SDK math, but its paired-single implementation is used
// on virtually every rendered packet. Keep a portable scalar implementation at
// the HLE boundary so host floating-point behavior cannot corrupt transforms.
static void hle_PSMTXConcat(CPUState* cpu) {
    const u32 a_address = hle_arg_u32(cpu, 0);
    const u32 b_address = hle_arg_u32(cpu, 1);
    const u32 out_address = hle_arg_u32(cpu, 2);
    f32 a[12], b[12], out[12];

    for (u32 i = 0; i < 12; i++) {
        a[i] = guest_read_f32(cpu, a_address + i * 4u);
        b[i] = guest_read_f32(cpu, b_address + i * 4u);
    }
    for (u32 row = 0; row < 3; row++) {
        for (u32 col = 0; col < 3; col++) {
            out[row * 4u + col] =
                (f32)((f32)(a[row * 4u] * b[col]) +
                      (f32)(a[row * 4u + 1u] * b[4u + col]) +
                      (f32)(a[row * 4u + 2u] * b[8u + col]));
        }
        out[row * 4u + 3u] =
            (f32)(a[row * 4u + 3u] +
                  (f32)(a[row * 4u] * b[3u]) +
                  (f32)(a[row * 4u + 1u] * b[7u]) +
                  (f32)(a[row * 4u + 2u] * b[11u]));
    }
    for (u32 i = 0; i < 12; i++)
        guest_write_f32(cpu, out_address + i * 4u, out[i]);
}

// GXSetArray(GXAttr attr, void* base, u8 stride). Replace the hardware CP-base
// write with Aurora's extended command carrying a real host pointer.
// While the game records a display list (the CPU FIFO points at its buffer,
// not the GPU), the ED_GX_HLE shortcuts below step aside so the real SDK
// functions write their real commands into the list: the shortcuts feed the
// renderer directly and would leave the recorded list short of its commands.
static bool gx_recording_display_list(void) {
    if (mmio_cpu_fifo_feeds_gpu())
        return false;
    g_hle_passthrough = true;
    return true;
}

static void hle_GXSetArray(CPUState* cpu) {
    if (gx_recording_display_list())
        return;
    u32 attr = hle_arg_u32(cpu, 0);
    u32 address = hle_arg_u32(cpu, 1);
    u8 stride = (u8)hle_arg_u32(cpu, 2);
    u32 available = 0;
    void* data = graphics_guest_pointer(cpu, address, &available);
    // GXSetArray carries no length on real hardware, but Aurora's FIFO path
    // uploads the whole advertised array into a fixed per-frame storage buffer
    // (8 MB) every time the array is used, once per distinct base. The game
    // re-bases the position/color/texcoord arrays per object and indexes locally
    // from each base, so a single frame can bind dozens of arrays; advertising
    // the 16-bit index ceiling, or even stride*8192, summed past 8 MB once enough
    // character models were on screen (e.g. both team captains on the VS screen)
    // and aborted Aurora's non-owned storage ByteBuffer. Bound the advertised
    // range to a realistic per-mesh vertex count: small enough to keep the total
    // far under 8 MB, large enough to cover every index a real draw references.
    // Advertise the full resolvable range; Aurora's span patch uploads only the
    // real per-draw indexed span, so this never inflates storage and never
    // truncates geometry. An explicit ED_MAX_ARRAY_VERTS (g_max_array_verts
    // != 0) applies a debug ceiling only.
    u32 size = available;
    if (g_max_array_verts != 0u) {
        u64 indexed_span = (u64)(stride ? stride : 1u) * g_max_array_verts;
        if (indexed_span < (u64)size)
            size = (u32)indexed_span;
    }
    if (attr < 32u) {
        g_array_address[attr] = address;
        g_array_stride[attr] = stride;
    }
    if (g_graphics_log && (++g_gx_array_count <= 24 || size > 500000u))
        fprintf(stderr, "[gfx] array attr=%u guest=0x%08X host=%p size=%u stride=%u available=%u\n",
                attr, address, data, size, stride, available);
    g_frame_array_bytes += size;
    g_frame_array_calls++;
    // The advertised-byte budget warn modelled the OLD whole-array upload; with
    // the span patch the real upload is per-draw span-bounded, so this only makes
    // sense (and only risks false positives) when an explicit cap is set.
    if (g_max_array_verts != 0u &&
        g_frame_array_bytes > ARRAY_UPLOAD_WARN_BYTES && !g_array_budget_warned) {
        g_array_budget_warned = true;
        fprintf(stderr,
                "[gfx] WARNING: indexed-array uploads this frame reached %llu bytes, "
                "nearing Aurora's %u-byte per-frame storage limit. Lower "
                "ED_MAX_ARRAY_VERTS (currently %u) if this scene aborts.\n",
                (unsigned long long)g_frame_array_bytes,
                (unsigned)AURORA_STORAGE_BUDGET, g_max_array_verts);
    }
    dol_platform_set_array_guest(attr, address, data, size, stride);
}

static void emit_gx_resource_metadata(CPUState* cpu);

static void finish_GXCallDisplayList(CPUState* cpu) {
    u32 available = 0;
    void* data = graphics_guest_pointer(
        cpu, g_display_list_call.address, &available);
    if (data == NULL || g_display_list_call.size > available) {
        fprintf(stderr,
                "[gx] GXCallDisplayList unresolved address=0x%08X size=%u "
                "available=%u\n",
                g_display_list_call.address, g_display_list_call.size,
                available);
    } else {
        emit_gx_resource_metadata(cpu);
        mmio_fifo_dump_note("call-display-list", g_display_list_call.address,
                            g_display_list_call.size);
        dol_platform_call_display_list(data, g_display_list_call.size);
    }
    cpu->lr = g_display_list_call.caller;
    cpu->pc = g_display_list_call.caller;
    g_display_list_call.active = false;
}

static void continue_GXCallDisplayList(CPUState* cpu) {
    const u32 gx_data =
        mem_read32(cpu, cpu->gpr[ED_GX_DATA_BASE_REG] + (u32)(s32)GX_DATA_SDA_OFFSET);
    if (g_display_list_call.stage == 0u &&
        mem_read32(cpu, gx_data + GX_DIRTY_STATE_OFFSET) != 0u) {
        g_display_list_call.stage = 1u;
        cpu->lr = HLE_DISPLAY_LIST_RETURN;
        cpu->pc = g_gx_dirty_state_helper;
        return;
    }
    if (g_display_list_call.stage <= 1u &&
        ((mem_read32(cpu, gx_data) == 0u) == (ED_GX_FLUSH_PRIM_WHEN_ZERO != 0u))) {
        g_display_list_call.stage = 2u;
        cpu->lr = HLE_DISPLAY_LIST_RETURN;
        cpu->pc = g_gx_flush_prim_helper;
        return;
    }
    finish_GXCallDisplayList(cpu);
}

static void hle_GXCallDisplayList(CPUState* cpu) {
    if (gx_recording_display_list())
        return;
    if (g_display_list_call.active) {
        fprintf(stderr, "[gx] nested GXCallDisplayList host continuation\n");
        return;
    }
    g_display_list_call.active = true;
    g_display_list_call.stage = 0u;
    g_display_list_call.caller = cpu->lr;
    g_display_list_call.address = hle_arg_u32(cpu, 0);
    g_display_list_call.size = hle_arg_u32(cpu, 1);
    g_hle_tail_call = true;
    continue_GXCallDisplayList(cpu);
}

static void notify_GXBegin(CPUState* cpu);

static void finish_GXBegin(CPUState* cpu) {
    emit_gx_resource_metadata(cpu);
    dol_platform_mark_gx_begin();
    mem_write8(cpu, 0xCC008000u,
               (u8)(g_gx_begin.primitive | g_gx_begin.vtxfmt));
    mem_write16(cpu, 0xCC008000u, g_gx_begin.vertex_count);
    cpu->lr = g_gx_begin.caller;
    cpu->pc = g_gx_begin.caller;
    g_gx_begin.active = false;
}

static void continue_GXBegin(CPUState* cpu) {
    const u32 gx_data =
        mem_read32(cpu, cpu->gpr[ED_GX_DATA_BASE_REG] + (u32)(s32)GX_DATA_SDA_OFFSET);
    if (g_gx_begin.stage == 0u &&
        mem_read32(cpu, gx_data + GX_DIRTY_STATE_OFFSET) != 0u) {
        g_gx_begin.stage = 1u;
        cpu->lr = HLE_GX_BEGIN_RETURN;
        cpu->pc = g_gx_dirty_state_helper;
        return;
    }
    if (g_gx_begin.stage <= 1u && ((mem_read32(cpu, gx_data) == 0u) == (ED_GX_FLUSH_PRIM_WHEN_ZERO != 0u))) {
        g_gx_begin.stage = 2u;
        cpu->lr = HLE_GX_BEGIN_RETURN;
        cpu->pc = g_gx_flush_prim_helper;
        return;
    }
    finish_GXBegin(cpu);
}

static void hle_GXBegin(CPUState* cpu) {
    if (gx_recording_display_list())
        return;
    if (g_gx_begin.active) {
        fprintf(stderr, "[gx] nested GXBegin host continuation\n");
        cpu->pc = cpu->lr;
        return;
    }
    notify_GXBegin(cpu);
    g_gx_begin.active = true;
    g_gx_begin.stage = 0u;
    g_gx_begin.primitive = (u8)hle_arg_u32(cpu, 0);
    g_gx_begin.vtxfmt = (u8)hle_arg_u32(cpu, 1);
    g_gx_begin.vertex_count = (u16)hle_arg_u32(cpu, 2);
    g_gx_begin.caller = cpu->lr;
    g_hle_tail_call = true;
    continue_GXBegin(cpu);
}

static void record_GXLoadTexObj(CPUState* cpu, u32 obj, u32 slot) {
    static unsigned texture_trace_count = 0;
    static bool texture_watch_initialized = false;
    static u32 texture_watch_address = 0;
    static unsigned texture_watch_begin = UINT_MAX;
    if (slot >= GX_MAX_TEXTURES)
        return;
    u32 image0 = mem_read32(cpu, obj + 8u);
    u32 image3 = mem_read32(cpu, obj + 12u);
    u32 guest_data = GC_RAM_BASE | ((image3 & 0x001FFFFFu) << 5);
    u32 width = (image0 & 0x3FFu) + 1u;
    u32 height = ((image0 >> 10) & 0x3FFu) + 1u;
    u32 format = mem_read32(cpu, obj + 20u);
    u32 tlut = mem_read32(cpu, obj + 24u);
    u8 flags = mem_read8(cpu, obj + 31u);
    u32 data_bytes = gx_texture_base_bytes(width, height, format);
    u32 data_hash = 0;
    u32 cache_object = obj;
    const bool movie_generation =
        thp_movie_plane_generation(cpu, guest_data, width, height, format,
                                   &data_bytes, &data_hash, &cache_object);
    if (!movie_generation)
        data_hash = guest_hash(cpu, guest_data, data_bytes, &data_bytes);
    const u32 version =
        gx_texture_resource_version(width, height, format, tlut, flags,
                                    data_bytes, data_hash);
    if (!movie_generation)
        cache_object = version;
    if (!texture_watch_initialized) {
        const char* watch = getenv("ED_TEXTURE_WATCH");
        texture_watch_address =
            watch != NULL ? (u32)strtoul(watch, NULL, 0) : 0u;
        texture_watch_initialized = true;
    }
    if (guest_data == texture_watch_address &&
        texture_watch_begin != g_gx_begin_count) {
        texture_watch_begin = g_gx_begin_count;
        fprintf(stderr,
                "[texture-watch] begin=%u slot=%u obj=%08X data=%08X "
                "%ux%u fmt=%u flags=%02X hash=%08X id=%08X version=%08X\n",
                g_gx_begin_count, slot, obj, guest_data, width, height, format,
                flags, data_hash, cache_object, version);
    }
    if (g_mash_route_complete && getenv("ED_TEXTURE_CACHE_LOG") != NULL &&
        texture_trace_count < 256u) {
        ++texture_trace_count;
        fprintf(stderr,
                "[texture-cache] load=%u begin=%u slot=%u obj=%08X data=%08X "
                "%ux%u fmt=%u tlut=%u flags=%02X bytes=%u hash=%08X "
                "id=%08X version=%08X movie=%u\n",
                texture_trace_count, g_gx_begin_count, slot, obj, guest_data,
                width, height, format, tlut, flags, data_bytes, data_hash,
                cache_object, version, movie_generation ? 1u : 0u);
    }
    GxTextureBinding* binding = &g_textures[slot];
    bool changed = !binding->valid ||
                   binding->object != cache_object ||
                   binding->version != version;
    binding->valid = true;
    binding->object = cache_object;
    binding->guest_data = guest_data;
    binding->width = width;
    binding->height = height;
    binding->format = format;
    binding->tlut = tlut;
    binding->flags = flags;
    binding->data_bytes = data_bytes;
    binding->data_hash = data_hash;
    binding->version = version;
    // The retail BP texture-load sequence clears Aurora's recomp metadata.
    // Re-emit the stable identity after every guest bind, even when the bytes
    // are unchanged, so the renderer can hit its converted-texture cache.
    binding->emitted_version = 0;
    if (g_movie_log && format == 1u) {
        unsigned seq = ++g_movie_texobj_log_count;
        bool should_log = changed || seq <= 96u || (seq % 60u) == 0u;
        if (should_log) {
        fprintf(stderr,
                "[movie] GXLoadTexObj slot=%u obj=0x%08X data=0x%08X "
                "%ux%u fmt=%u bytes=%u hash=%08X changed=%u ver=%u seq=%u "
                "gen=%u cache=0x%08X lr=0x%08X\n",
                slot, obj, guest_data, width, height, format, data_bytes,
                data_hash, changed ? 1u : 0u, binding->version, seq,
                movie_generation ? 1u : 0u, cache_object, cpu->lr);
        }
    }
}

#endif

static bool ball_state_log_enabled(void) {
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("ED_BALL_STATE_LOG") != NULL ? 1 : 0;
    return enabled != 0;
}

typedef struct {
    u64 quick_step;
    unsigned position_sets;
    unsigned velocity_sets;
    bool quick_entry_finite;
    bool quick_entry_valid;
    bool first_failure_reported;
} BallPhysicsProbe;

static BallPhysicsProbe g_ball_physics_probe;

typedef struct {
    bool active;
    bool interesting;
    u64 quick_step;
    u32 m;
    u32 nb;
    u32 j;
    u32 jb;
    u32 bodies;
    u32 inv_i;
    u32 lambda;
    u32 cforce;
    u32 rhs;
    u32 lo;
    u32 hi;
    u32 cfm;
    u32 findex;
    s32 ball_body_index;
} BallSorProbe;

static BallSorProbe g_ball_sor_probe;

typedef struct {
    u32 body;
    bool finite_seen;
    bool failure_reported;
} PhysicsBodyProbeEntry;

#define PHYSICS_BODY_PROBE_CAPACITY 256u
static PhysicsBodyProbeEntry
    g_physics_body_probes[PHYSICS_BODY_PROBE_CAPACITY];
static unsigned g_physics_body_probe_count;
static bool g_physics_sor_failure_reported;
static bool g_physics_set_failure_reported;

static void report_ball_physics_failure(CPUState* cpu, const char* boundary);

static bool guest_ram_range_valid(const CPUState* cpu, u32 address, u32 size) {
    if (address < GC_RAM_BASE || size > cpu->ram_size)
        return false;
    return address - GC_RAM_BASE <= cpu->ram_size - size;
}

static bool guest_vec3_finite(CPUState* cpu, u32 address) {
    return isfinite(guest_read_f32(cpu, address)) &&
           isfinite(guest_read_f32(cpu, address + 4u)) &&
           isfinite(guest_read_f32(cpu, address + 8u));
}

static bool guest_vec4_finite(CPUState* cpu, u32 address) {
    return guest_vec3_finite(cpu, address) &&
           isfinite(guest_read_f32(cpu, address + 12u));
}

static bool physics_body_finite(CPUState* cpu, u32 body) {
    return guest_vec3_finite(cpu, body + 0x98u) &&
           guest_vec4_finite(cpu, body + 0xA8u) &&
           guest_vec3_finite(cpu, body + 0xB8u) &&
           guest_vec3_finite(cpu, body + 0xC8u) &&
           guest_vec3_finite(cpu, body + 0xD8u) &&
           guest_vec3_finite(cpu, body + 0xE8u) &&
           guest_vec3_finite(cpu, body + 0xF8u) &&
           guest_vec3_finite(cpu, body + 0x108u) &&
           guest_vec3_finite(cpu, body + 0x118u);
}

static void log_physics_body(CPUState* cpu, const char* phase, u32 body) {
    const u32 object = mem_read32(cpu, body + 0x0Cu);
    const u32 vtable = guest_ram_range_valid(cpu, object, 0x94u)
                           ? mem_read32(cpu, object)
                           : 0u;
    const u32 parent = guest_ram_range_valid(cpu, object, 0x94u)
                           ? mem_read32(cpu, object + 0x0Cu)
                           : 0u;
    const u32 ai_character =
        guest_ram_range_valid(cpu, object, 0x94u)
            ? mem_read32(cpu, object + 0x8Cu)
            : 0u;
    fprintf(stderr,
            "[physics-body-first-failure] phase=%s step=%llu "
            "guest-frame=%llu body=0x%08X object=0x%08X "
            "vtable=0x%08X parent=0x%08X ai=0x%08X flags=0x%08X "
            "joint=0x%08X pc=0x%08X lr=0x%08X\n"
            "  pos=% .7g,% .7g,% .7g q=% .7g,% .7g,% .7g,% .7g\n"
            "  vel=% .7g,% .7g,% .7g avel=% .7g,% .7g,% .7g "
            "force=% .7g,% .7g,% .7g torque=% .7g,% .7g,% .7g\n",
            phase, (unsigned long long)g_ball_physics_probe.quick_step,
            (unsigned long long)(cpu->timebase / 675000ull), body, object,
            vtable, parent, ai_character, mem_read32(cpu, body + 0x18u),
            mem_read32(cpu, body + 0x14u), cpu->pc, cpu->lr,
            (double)guest_read_f32(cpu, body + 0x98u),
            (double)guest_read_f32(cpu, body + 0x9Cu),
            (double)guest_read_f32(cpu, body + 0xA0u),
            (double)guest_read_f32(cpu, body + 0xA8u),
            (double)guest_read_f32(cpu, body + 0xACu),
            (double)guest_read_f32(cpu, body + 0xB0u),
            (double)guest_read_f32(cpu, body + 0xB4u),
            (double)guest_read_f32(cpu, body + 0xE8u),
            (double)guest_read_f32(cpu, body + 0xECu),
            (double)guest_read_f32(cpu, body + 0xF0u),
            (double)guest_read_f32(cpu, body + 0xF8u),
            (double)guest_read_f32(cpu, body + 0xFCu),
            (double)guest_read_f32(cpu, body + 0x100u),
            (double)guest_read_f32(cpu, body + 0x108u),
            (double)guest_read_f32(cpu, body + 0x10Cu),
            (double)guest_read_f32(cpu, body + 0x110u),
            (double)guest_read_f32(cpu, body + 0x118u),
            (double)guest_read_f32(cpu, body + 0x11Cu),
            (double)guest_read_f32(cpu, body + 0x120u));
}

static void observe_physics_body(CPUState* cpu, const char* phase, u32 body) {
    if (!ball_state_log_enabled() ||
        !guest_ram_range_valid(cpu, body, 0x128u))
        return;
    PhysicsBodyProbeEntry* entry = NULL;
    for (unsigned i = 0; i < g_physics_body_probe_count; ++i) {
        if (g_physics_body_probes[i].body == body) {
            entry = &g_physics_body_probes[i];
            break;
        }
    }
    if (entry == NULL &&
        g_physics_body_probe_count < PHYSICS_BODY_PROBE_CAPACITY) {
        entry = &g_physics_body_probes[g_physics_body_probe_count++];
        entry->body = body;
        entry->finite_seen = false;
        entry->failure_reported = false;
    }
    if (entry == NULL)
        return;
    const bool finite = physics_body_finite(cpu, body);
    if (finite) {
        entry->finite_seen = true;
        return;
    }
    if (!entry->failure_reported) {
        entry->failure_reported = true;
        log_physics_body(cpu, phase, body);
    }
}

static void observe_physics_world(CPUState* cpu, const char* phase, u32 world) {
    if (!ball_state_log_enabled() ||
        !guest_ram_range_valid(cpu, world, 4u))
        return;
    u32 body = mem_read32(cpu, world);
    for (unsigned count = 0; body != 0u && count < 1024u; ++count) {
        if (!guest_ram_range_valid(cpu, body, 0x128u))
            break;
        observe_physics_body(cpu, phase, body);
        body = mem_read32(cpu, body + 4u);
    }
}

static void log_nonfinite_body_set(CPUState* cpu, const char* kind, u32 body,
                                   f64 x, f64 y, f64 z) {
    if ((isfinite(x) && isfinite(y) && isfinite(z)) ||
        g_physics_set_failure_reported)
        return;
    g_physics_set_failure_reported = true;
    fprintf(stderr,
            "[physics-body-set-nonfinite] kind=%s step=%llu body=0x%08X "
            "object=0x%08X value=% .9g,% .9g,% .9g pc=0x%08X lr=0x%08X\n",
            kind, (unsigned long long)g_ball_physics_probe.quick_step, body,
            guest_ram_range_valid(cpu, body, 20u)
                ? mem_read32(cpu, body + 0x0Cu)
                : 0u,
            x, y, z, cpu->pc, cpu->lr);
}

static void log_character_force_write(CPUState* cpu, const char* kind) {
    if (!ball_state_log_enabled() ||
        g_ball_physics_probe.quick_step < 252u ||
        g_ball_physics_probe.quick_step > 256u ||
        !guest_ram_range_valid(cpu, cpu->gpr[3], 0x128u))
        return;
    const u32 body = cpu->gpr[3];
    const u32 object = mem_read32(cpu, body + 0x0Cu);
    if (!guest_ram_range_valid(cpu, object, 0x94u) ||
        mem_read32(cpu, object) != 0x802AFA18u)
        return;
    fprintf(stderr,
            "[physics-force-write] kind=%s step=%llu body=0x%08X "
            "object=0x%08X ai=0x%08X value=% .9g,% .9g,% .9g "
            "before=% .9g,% .9g,% .9g lr=0x%08X\n",
            kind, (unsigned long long)g_ball_physics_probe.quick_step, body,
            object, mem_read32(cpu, object + 0x8Cu), cpu->fpr[1],
            cpu->fpr[2], cpu->fpr[3],
            (double)guest_read_f32(cpu, body + 0x108u),
            (double)guest_read_f32(cpu, body + 0x10Cu),
            (double)guest_read_f32(cpu, body + 0x110u), cpu->lr);
}

static bool ball_physics_addresses(CPUState* cpu, u32* ball_out,
                                   u32* physics_out, u32* body_out) {
    const u32 ball = mem_read32(cpu, 0x80373664u); // g_pBall
    if (!guest_ram_range_valid(cpu, ball, 0xACu))
        return false;
    const u32 physics = mem_read32(cpu, ball + 0x38u);
    if (!guest_ram_range_valid(cpu, physics, 0x5Cu))
        return false;
    const u32 body = mem_read32(cpu, physics + 4u);
    if (!guest_ram_range_valid(cpu, body, 0x128u))
        return false;
    if (ball_out != NULL)
        *ball_out = ball;
    if (physics_out != NULL)
        *physics_out = physics;
    if (body_out != NULL)
        *body_out = body;
    return true;
}

static bool ball_physics_finite(CPUState* cpu, u32 ball, u32 physics,
                                u32 body) {
    return guest_vec3_finite(cpu, ball + 0x40u) &&
           guest_vec3_finite(cpu, physics + 0x14u) &&
           guest_vec3_finite(cpu, physics + 0x20u) &&
           guest_vec3_finite(cpu, body + 0x98u) &&
           guest_vec3_finite(cpu, body + 0xE8u) &&
           guest_vec3_finite(cpu, body + 0xF8u) &&
           guest_vec3_finite(cpu, body + 0x108u) &&
           guest_vec3_finite(cpu, body + 0x118u);
}

static bool log_ball_physics_probe(CPUState* cpu, const char* phase,
                                   bool periodic) {
    u32 ball;
    u32 physics;
    u32 body;
    if (!ball_state_log_enabled() ||
        !ball_physics_addresses(cpu, &ball, &physics, &body))
        return true;

    const bool finite = ball_physics_finite(cpu, ball, physics, body);
    if (!periodic && finite)
        return true;
    if (!periodic && g_ball_physics_probe.first_failure_reported)
        return false;

    fprintf(stderr,
            "[ball-physics] phase=%s step=%llu guest-frame=%llu pc=0x%08X "
            "lr=0x%08X finite=%u ball=0x%08X physics=0x%08X "
            "body=0x%08X owner=0x%08X damage=%u target=0x%08X "
            "body-flags=0x%08X joint=0x%08X\n"
            "  sim=% .7g,% .7g,% .7g cache-pos=% .7g,% .7g,% .7g "
            "cache-vel=% .7g,% .7g,% .7g\n"
            "  ode-pos=% .7g,% .7g,% .7g ode-vel=% .7g,% .7g,% .7g "
            "ode-avel=% .7g,% .7g,% .7g\n"
            "  force=% .7g,% .7g,% .7g torque=% .7g,% .7g,% .7g\n",
            phase, (unsigned long long)g_ball_physics_probe.quick_step,
            (unsigned long long)(cpu->timebase / 675000ull), cpu->pc, cpu->lr,
            finite ? 1u : 0u, ball, physics, body,
            mem_read32(cpu, ball + 0x24u),
            (unsigned)mem_read8(cpu, ball + 0xA6u),
            mem_read32(cpu, ball + 0xA8u), mem_read32(cpu, body + 0x18u),
            mem_read32(cpu, body + 0x14u),
            (double)guest_read_f32(cpu, ball + 0x40u),
            (double)guest_read_f32(cpu, ball + 0x44u),
            (double)guest_read_f32(cpu, ball + 0x48u),
            (double)guest_read_f32(cpu, physics + 0x14u),
            (double)guest_read_f32(cpu, physics + 0x18u),
            (double)guest_read_f32(cpu, physics + 0x1Cu),
            (double)guest_read_f32(cpu, physics + 0x20u),
            (double)guest_read_f32(cpu, physics + 0x24u),
            (double)guest_read_f32(cpu, physics + 0x28u),
            (double)guest_read_f32(cpu, body + 0x98u),
            (double)guest_read_f32(cpu, body + 0x9Cu),
            (double)guest_read_f32(cpu, body + 0xA0u),
            (double)guest_read_f32(cpu, body + 0xE8u),
            (double)guest_read_f32(cpu, body + 0xECu),
            (double)guest_read_f32(cpu, body + 0xF0u),
            (double)guest_read_f32(cpu, body + 0xF8u),
            (double)guest_read_f32(cpu, body + 0xFCu),
            (double)guest_read_f32(cpu, body + 0x100u),
            (double)guest_read_f32(cpu, body + 0x108u),
            (double)guest_read_f32(cpu, body + 0x10Cu),
            (double)guest_read_f32(cpu, body + 0x110u),
            (double)guest_read_f32(cpu, body + 0x118u),
            (double)guest_read_f32(cpu, body + 0x11Cu),
            (double)guest_read_f32(cpu, body + 0x120u));
    return finite;
}

static void log_ball_contact_joints(CPUState* cpu, const char* phase,
                                    u32 body) {
    u32 node = mem_read32(cpu, body + 0x14u);
    for (unsigned index = 0; index < 12u; ++index) {
        if (!guest_ram_range_valid(cpu, node, 12u))
            break;
        const u32 joint = mem_read32(cpu, node);
        const u32 other_body = mem_read32(cpu, node + 4u);
        const u32 next = mem_read32(cpu, node + 8u);
        if (!guest_ram_range_valid(cpu, joint, 0xBCu))
            break;
        const u32 vtable = mem_read32(cpu, joint + 0x14u);
        const u32 type = guest_ram_range_valid(cpu, vtable, 20u)
                             ? mem_read32(cpu, vtable + 0x10u)
                             : ~0u;
        const u32 other_object =
            guest_ram_range_valid(cpu, other_body, 20u)
                ? mem_read32(cpu, other_body + 0x0Cu)
                : 0u;
        fprintf(stderr,
                "[ball-contact] phase=%s step=%llu index=%u node=0x%08X "
                "joint=0x%08X type=%u flags=0x%08X other-body=0x%08X "
                "other-object=0x%08X next=0x%08X "
                "lambda=% .7g,% .7g,% .7g,% .7g,% .7g,% .7g\n",
                phase, (unsigned long long)g_ball_physics_probe.quick_step,
                index, node, joint, type, mem_read32(cpu, joint + 0x18u),
                other_body, other_object, next,
                (double)guest_read_f32(cpu, joint + 0x38u),
                (double)guest_read_f32(cpu, joint + 0x3Cu),
                (double)guest_read_f32(cpu, joint + 0x40u),
                (double)guest_read_f32(cpu, joint + 0x44u),
                (double)guest_read_f32(cpu, joint + 0x48u),
                (double)guest_read_f32(cpu, joint + 0x4Cu));
        if (type == 4u) {
            const u32 contact = joint + 0x54u;
            const u32 geom1 = mem_read32(cpu, contact + 0x50u);
            const u32 geom2 = mem_read32(cpu, contact + 0x54u);
            fprintf(stderr,
                    "  contact rows=%d mode=0x%08X mu=% .7g mu2=% .7g "
                    "bounce=% .7g bounce-vel=% .7g erp=% .7g cfm=% .7g "
                    "motion=% .7g,% .7g slip=% .7g,% .7g\n"
                    "  point=% .7g,% .7g,% .7g normal=% .7g,% .7g,% .7g "
                    "depth=% .7g geom=0x%08X(type=%u,data=0x%08X),"
                    "0x%08X(type=%u,data=0x%08X)\n",
                    (s32)mem_read32(cpu, joint + 0x50u),
                    mem_read32(cpu, contact),
                    (double)guest_read_f32(cpu, contact + 4u),
                    (double)guest_read_f32(cpu, contact + 8u),
                    (double)guest_read_f32(cpu, contact + 0x0Cu),
                    (double)guest_read_f32(cpu, contact + 0x10u),
                    (double)guest_read_f32(cpu, contact + 0x14u),
                    (double)guest_read_f32(cpu, contact + 0x18u),
                    (double)guest_read_f32(cpu, contact + 0x1Cu),
                    (double)guest_read_f32(cpu, contact + 0x20u),
                    (double)guest_read_f32(cpu, contact + 0x24u),
                    (double)guest_read_f32(cpu, contact + 0x28u),
                    (double)guest_read_f32(cpu, contact + 0x2Cu),
                    (double)guest_read_f32(cpu, contact + 0x30u),
                    (double)guest_read_f32(cpu, contact + 0x34u),
                    (double)guest_read_f32(cpu, contact + 0x3Cu),
                    (double)guest_read_f32(cpu, contact + 0x40u),
                    (double)guest_read_f32(cpu, contact + 0x44u),
                    (double)guest_read_f32(cpu, contact + 0x4Cu), geom1,
                    guest_ram_range_valid(cpu, geom1, 16u)
                        ? mem_read32(cpu, geom1)
                        : ~0u,
                    guest_ram_range_valid(cpu, geom1, 16u)
                        ? mem_read32(cpu, geom1 + 8u)
                        : 0u,
                    geom2,
                    guest_ram_range_valid(cpu, geom2, 16u)
                        ? mem_read32(cpu, geom2)
                        : ~0u,
                    guest_ram_range_valid(cpu, geom2, 16u)
                        ? mem_read32(cpu, geom2 + 8u)
                        : 0u);
        }
        node = next;
    }
}

static void log_ball_sor_rows(CPUState* cpu, const char* phase) {
    const BallSorProbe* probe = &g_ball_sor_probe;
    if (!probe->active || probe->ball_body_index < 0)
        return;
    fprintf(stderr,
            "[ball-sor] phase=%s step=%llu m=%u nb=%u ball-index=%d "
            "J=0x%08X jb=0x%08X lambda=0x%08X cforce=0x%08X\n",
            phase, (unsigned long long)probe->quick_step, probe->m, probe->nb,
            probe->ball_body_index, probe->j, probe->jb, probe->lambda,
            probe->cforce);
    for (u32 row = 0; row < probe->m; ++row) {
        const s32 b1 = (s32)mem_read32(cpu, probe->jb + row * 8u);
        const s32 b2 = (s32)mem_read32(cpu, probe->jb + row * 8u + 4u);
        if (b1 != probe->ball_body_index && b2 != probe->ball_body_index)
            continue;
        const u32 j = probe->j + row * 48u;
        fprintf(stderr,
                "  row=%u bodies=%d,%d rhs=% .7g lambda=% .7g "
                "lo=% .7g hi=% .7g cfm=% .7g findex=%d\n"
                "    J1=% .7g,% .7g,% .7g | % .7g,% .7g,% .7g\n"
                "    J2=% .7g,% .7g,% .7g | % .7g,% .7g,% .7g\n",
                row, b1, b2, (double)guest_read_f32(cpu, probe->rhs + row * 4u),
                (double)guest_read_f32(cpu, probe->lambda + row * 4u),
                (double)guest_read_f32(cpu, probe->lo + row * 4u),
                (double)guest_read_f32(cpu, probe->hi + row * 4u),
                (double)guest_read_f32(cpu, probe->cfm + row * 4u),
                (s32)mem_read32(cpu, probe->findex + row * 4u),
                (double)guest_read_f32(cpu, j),
                (double)guest_read_f32(cpu, j + 4u),
                (double)guest_read_f32(cpu, j + 8u),
                (double)guest_read_f32(cpu, j + 12u),
                (double)guest_read_f32(cpu, j + 16u),
                (double)guest_read_f32(cpu, j + 20u),
                (double)guest_read_f32(cpu, j + 24u),
                (double)guest_read_f32(cpu, j + 28u),
                (double)guest_read_f32(cpu, j + 32u),
                (double)guest_read_f32(cpu, j + 36u),
                (double)guest_read_f32(cpu, j + 40u),
                (double)guest_read_f32(cpu, j + 44u));
    }
    const u32 force =
        probe->cforce + (u32)probe->ball_body_index * 24u;
    fprintf(stderr,
            "  cforce=% .7g,% .7g,% .7g | % .7g,% .7g,% .7g\n",
            (double)guest_read_f32(cpu, force),
            (double)guest_read_f32(cpu, force + 4u),
            (double)guest_read_f32(cpu, force + 8u),
            (double)guest_read_f32(cpu, force + 12u),
            (double)guest_read_f32(cpu, force + 16u),
            (double)guest_read_f32(cpu, force + 20u));
}

static void notify_SorLcp(CPUState* cpu) {
    memset(&g_ball_sor_probe, 0, sizeof g_ball_sor_probe);
    if (!ball_state_log_enabled())
        return;
    u32 ball;
    u32 body;
    if (!ball_physics_addresses(cpu, &ball, NULL, &body))
        return;

    BallSorProbe* probe = &g_ball_sor_probe;
    probe->m = cpu->gpr[3];
    probe->nb = cpu->gpr[4];
    if (probe->m == 0u || probe->m > 4096u || probe->nb == 0u ||
        probe->nb > 1024u)
        return;
    probe->j = cpu->gpr[5];
    probe->jb = cpu->gpr[6];
    probe->bodies = cpu->gpr[7];
    probe->inv_i = cpu->gpr[8];
    probe->lambda = cpu->gpr[9];
    probe->cforce = cpu->gpr[10];
    probe->rhs = mem_read32(cpu, cpu->gpr[1] + 8u);
    probe->lo = mem_read32(cpu, cpu->gpr[1] + 12u);
    probe->hi = mem_read32(cpu, cpu->gpr[1] + 16u);
    probe->cfm = mem_read32(cpu, cpu->gpr[1] + 20u);
    probe->findex = mem_read32(cpu, cpu->gpr[1] + 24u);
    probe->ball_body_index = -1;
    for (u32 index = 0; index < probe->nb; ++index) {
        if (mem_read32(cpu, probe->bodies + index * 4u) == body) {
            probe->ball_body_index = (s32)index;
            break;
        }
    }
    probe->quick_step = g_ball_physics_probe.quick_step;
    probe->interesting =
        !g_ball_physics_probe.first_failure_reported &&
        probe->quick_step <= 260u &&
        isfinite(guest_read_f32(cpu, ball + 0x44u)) &&
        fabsf(guest_read_f32(cpu, ball + 0x44u)) >= 5.0f;
    probe->active = true;

    if (!g_physics_sor_failure_reported) {
        for (u32 row = 0; row < probe->m; ++row) {
            const u32 j = probe->j + row * 48u;
            bool finite = guest_vec4_finite(cpu, j) &&
                          guest_vec4_finite(cpu, j + 16u) &&
                          guest_vec4_finite(cpu, j + 32u) &&
                          isfinite(guest_read_f32(cpu,
                                                  probe->rhs + row * 4u)) &&
                          isfinite(guest_read_f32(cpu,
                                                  probe->cfm + row * 4u));
            if (finite)
                continue;
            g_physics_sor_failure_reported = true;
            const s32 b1 = (s32)mem_read32(cpu, probe->jb + row * 8u);
            const s32 b2 =
                (s32)mem_read32(cpu, probe->jb + row * 8u + 4u);
            fprintf(stderr,
                    "[physics-sor-invalid-input] step=%llu row=%u "
                    "bodies=%d,%d rhs=% .7g cfm=% .7g\n",
                    (unsigned long long)probe->quick_step, row, b1, b2,
                    (double)guest_read_f32(cpu, probe->rhs + row * 4u),
                    (double)guest_read_f32(cpu, probe->cfm + row * 4u));
            if (b1 >= 0 && (u32)b1 < probe->nb)
                log_physics_body(
                    cpu, "SOR-invalid-input-body-1",
                    mem_read32(cpu, probe->bodies + (u32)b1 * 4u));
            if (b2 >= 0 && (u32)b2 < probe->nb)
                log_physics_body(
                    cpu, "SOR-invalid-input-body-2",
                    mem_read32(cpu, probe->bodies + (u32)b2 * 4u));
            break;
        }
    }
    if (probe->active && probe->interesting)
        log_ball_sor_rows(cpu, "entry");
}

static void notify_SorLcpReturn(CPUState* cpu) {
    if (!g_ball_sor_probe.active)
        return;
    bool ball_force_finite = true;
    if (g_ball_sor_probe.ball_body_index >= 0) {
        const u32 force =
            g_ball_sor_probe.cforce +
            (u32)g_ball_sor_probe.ball_body_index * 24u;
        ball_force_finite = guest_vec3_finite(cpu, force) &&
                            guest_vec3_finite(cpu, force + 12u);
    }
    if (g_ball_sor_probe.interesting || !ball_force_finite)
        log_ball_sor_rows(cpu, "return");
    if (!ball_force_finite)
        report_ball_physics_failure(cpu, "SOR-LCP");
    if (!g_physics_sor_failure_reported) {
        for (u32 index = 0; index < g_ball_sor_probe.nb; ++index) {
            const u32 force = g_ball_sor_probe.cforce + index * 24u;
            if (guest_vec3_finite(cpu, force) &&
                guest_vec3_finite(cpu, force + 12u))
                continue;
            g_physics_sor_failure_reported = true;
            fprintf(stderr,
                    "[physics-sor-invalid-output] step=%llu body-index=%u\n",
                    (unsigned long long)g_ball_sor_probe.quick_step, index);
            log_physics_body(
                cpu, "SOR-invalid-output",
                mem_read32(cpu, g_ball_sor_probe.bodies + index * 4u));
            break;
        }
    }
    g_ball_sor_probe.active = false;
}

static void report_ball_physics_failure(CPUState* cpu, const char* boundary) {
    if (g_ball_physics_probe.first_failure_reported)
        return;
    g_ball_physics_probe.first_failure_reported = true;
    fprintf(stderr,
            "[ball-physics-first-failure] boundary=%s step=%llu "
            "guest-frame=%llu pc=0x%08X lr=0x%08X\n",
            boundary, (unsigned long long)g_ball_physics_probe.quick_step,
            (unsigned long long)(cpu->timebase / 675000ull), cpu->pc, cpu->lr);
}

static void notify_dWorldQuickStep(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    ++g_ball_physics_probe.quick_step;
    observe_physics_world(cpu, "quick-step-entry", cpu->gpr[3]);
    const bool periodic = g_ball_physics_probe.quick_step <= 8u ||
                          (g_ball_physics_probe.quick_step % 60u) == 0u;
    g_ball_physics_probe.quick_entry_finite =
        log_ball_physics_probe(cpu, "quick-step-entry", periodic);
    g_ball_physics_probe.quick_entry_valid = true;
    u32 ball;
    u32 body;
    if (ball_physics_addresses(cpu, &ball, NULL, &body) &&
        isfinite(guest_read_f32(cpu, ball + 0x44u)) &&
        fabsf(guest_read_f32(cpu, ball + 0x44u)) >= 5.0f)
        log_ball_contact_joints(cpu, "quick-step-entry", body);
    if (!g_ball_physics_probe.quick_entry_finite)
        report_ball_physics_failure(cpu, "before-quick-step");
}

static void notify_dxStepBody(CPUState* cpu) {
    observe_physics_body(cpu, "integrator-entry", cpu->gpr[3]);
    u32 body;
    if (!ball_state_log_enabled() ||
        !ball_physics_addresses(cpu, NULL, NULL, &body) ||
        cpu->gpr[3] != body)
        return;
    const bool finite = log_ball_physics_probe(cpu, "integrator-entry", false);
    if (!finite && g_ball_physics_probe.quick_entry_valid &&
        g_ball_physics_probe.quick_entry_finite) {
        log_ball_contact_joints(cpu, "integrator-entry", body);
        report_ball_physics_failure(cpu, "quick-step-solver");
    }
}

static void notify_PhysicsAIBallPostUpdate(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    const bool finite = log_ball_physics_probe(cpu, "ode-post-update", false);
    if (!finite && g_ball_physics_probe.quick_entry_valid &&
        g_ball_physics_probe.quick_entry_finite)
        report_ball_physics_failure(cpu, "quick-step-integration");
}

static void notify_cBallPostPhysicsUpdate(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    const bool finite =
        log_ball_physics_probe(cpu, "game-post-physics-entry", false);
    if (!finite)
        report_ball_physics_failure(cpu, "before-game-copy");
}

static void notify_cBallUpdateOrientation(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    const bool finite =
        log_ball_physics_probe(cpu, "game-update-orientation", false);
    if (!finite)
        report_ball_physics_failure(cpu, "inside-game-copy");
}

static void notify_dBodySetPosition(CPUState* cpu) {
    if (ball_state_log_enabled())
        log_nonfinite_body_set(cpu, "position", cpu->gpr[3], cpu->fpr[1],
                               cpu->fpr[2], cpu->fpr[3]);
    u32 body;
    if (!ball_state_log_enabled() ||
        !ball_physics_addresses(cpu, NULL, NULL, &body) ||
        cpu->gpr[3] != body)
        return;
    ++g_ball_physics_probe.position_sets;
    const bool finite = isfinite(cpu->fpr[1]) && isfinite(cpu->fpr[2]) &&
                        isfinite(cpu->fpr[3]);
    if (finite && g_ball_physics_probe.position_sets > 20u &&
        (g_ball_physics_probe.position_sets % 60u) != 0u)
        return;
    fprintf(stderr,
            "[ball-physics-set] kind=position count=%u step=%llu "
            "value=% .9g,% .9g,% .9g finite=%u lr=0x%08X\n",
            g_ball_physics_probe.position_sets,
            (unsigned long long)g_ball_physics_probe.quick_step,
            cpu->fpr[1], cpu->fpr[2], cpu->fpr[3], finite ? 1u : 0u, cpu->lr);
    if (!finite)
        report_ball_physics_failure(cpu, "dBodySetPosition");
}

static void notify_dBodySetLinearVel(CPUState* cpu) {
    if (ball_state_log_enabled())
        log_nonfinite_body_set(cpu, "linear-velocity", cpu->gpr[3],
                               cpu->fpr[1], cpu->fpr[2], cpu->fpr[3]);
    u32 body;
    if (!ball_state_log_enabled() ||
        !ball_physics_addresses(cpu, NULL, NULL, &body) ||
        cpu->gpr[3] != body)
        return;
    ++g_ball_physics_probe.velocity_sets;
    const bool finite = isfinite(cpu->fpr[1]) && isfinite(cpu->fpr[2]) &&
                        isfinite(cpu->fpr[3]);
    if (finite && g_ball_physics_probe.velocity_sets > 20u &&
        (g_ball_physics_probe.velocity_sets % 60u) != 0u)
        return;
    fprintf(stderr,
            "[ball-physics-set] kind=velocity count=%u step=%llu "
            "value=% .9g,% .9g,% .9g finite=%u lr=0x%08X\n",
            g_ball_physics_probe.velocity_sets,
            (unsigned long long)g_ball_physics_probe.quick_step,
            cpu->fpr[1], cpu->fpr[2], cpu->fpr[3], finite ? 1u : 0u, cpu->lr);
    if (!finite)
        report_ball_physics_failure(cpu, "dBodySetLinearVel");
}

static void notify_dBodySetAngularVel(CPUState* cpu) {
    if (ball_state_log_enabled())
        log_nonfinite_body_set(cpu, "angular-velocity", cpu->gpr[3],
                               cpu->fpr[1], cpu->fpr[2], cpu->fpr[3]);
}

static void notify_dBodySetRotation(CPUState* cpu) {
    if (!ball_state_log_enabled() ||
        !guest_ram_range_valid(cpu, cpu->gpr[4], 44u))
        return;
    const u32 matrix = cpu->gpr[4];
    bool finite = true;
    for (u32 row = 0; row < 3u; ++row)
        finite = finite && guest_vec3_finite(cpu, matrix + row * 16u);
    if (!finite)
        fprintf(stderr,
                "[physics-body-set-nonfinite] kind=rotation step=%llu "
                "body=0x%08X object=0x%08X matrix=0x%08X "
                "pc=0x%08X lr=0x%08X\n",
                (unsigned long long)g_ball_physics_probe.quick_step,
                cpu->gpr[3],
                guest_ram_range_valid(cpu, cpu->gpr[3], 20u)
                    ? mem_read32(cpu, cpu->gpr[3] + 0x0Cu)
                    : 0u,
                matrix, cpu->pc, cpu->lr);
}

static void notify_dBodySetForce(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    log_character_force_write(cpu, "set");
    log_nonfinite_body_set(cpu, "force", cpu->gpr[3], cpu->fpr[1],
                           cpu->fpr[2], cpu->fpr[3]);
}

static void notify_dBodyAddForce(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    log_character_force_write(cpu, "add");
    log_nonfinite_body_set(cpu, "add-force", cpu->gpr[3], cpu->fpr[1],
                           cpu->fpr[2], cpu->fpr[3]);
}

static void notify_PhysicsUpdate(CPUState* cpu) {
    if (guest_ram_range_valid(cpu, cpu->gpr[3], 4u))
        observe_physics_world(cpu, "physics-update-entry",
                              mem_read32(cpu, cpu->gpr[3]));
}

static void notify_PhysicsWorldPreUpdate(CPUState* cpu) {
    if (guest_ram_range_valid(cpu, cpu->gpr[3], 4u))
        observe_physics_world(cpu, "world-pre-update-entry",
                              mem_read32(cpu, cpu->gpr[3]));
}

static void notify_PhysicsWorldUpdate(CPUState* cpu) {
    if (guest_ram_range_valid(cpu, cpu->gpr[3], 4u))
        observe_physics_world(cpu, "world-update-entry",
                              mem_read32(cpu, cpu->gpr[3]));
}

#ifdef ED_AURORA

static bool guest_backchain_contains(CPUState* cpu, u32 start, u32 end) {
    if (cpu->lr >= start && cpu->lr < end)
        return true;
    u32 sp = cpu->gpr[1];
    const u32 ram_end = GC_RAM_BASE + cpu->ram_size;
    for (unsigned frame = 0; frame < 24u; ++frame) {
        if (sp < GC_RAM_BASE || sp + 8u > ram_end)
            break;
        const u32 caller = mem_read32(cpu, sp);
        if (caller <= sp || caller < GC_RAM_BASE || caller + 8u > ram_end)
            break;
        const u32 ret = mem_read32(cpu, caller + 4u);
        if (ret >= start && ret < end)
            return true;
        sp = caller;
    }
    return false;
}

static void notify_DrawableBallRender(CPUState* cpu) {
    if (!ball_state_log_enabled())
        return;
    static unsigned render_count = 0;
    ++render_count;
    if (render_count > 20u && (render_count % 60u) != 0u)
        return;

    const u32 snapshot_ball = cpu->gpr[3];
    const u32 ball = mem_read32(cpu, 0x80373664u); // g_pBall
    const u32 drawable = ball ? mem_read32(cpu, ball + 0x20u) : 0u;
    fprintf(stderr,
            "[ball-state] render=%u guest-frame=%llu snapshot=0x%08X "
            "visible=%u owner-index=%d pos=% .7g,% .7g,% .7g "
            "ball=0x%08X owner=0x%08X sim=% .7g,% .7g,% .7g "
            "drawable=0x%08X world=% .7g,% .7g,% .7g "
            "translation=% .7g,% .7g,% .7g\n",
            render_count,
            (unsigned long long)(cpu->timebase / 675000ull),
            snapshot_ball, (unsigned)mem_read8(cpu, snapshot_ball + 4u),
            (int)(s8)mem_read8(cpu, snapshot_ball + 6u),
            (double)guest_read_f32(cpu, snapshot_ball + 0x18u),
            (double)guest_read_f32(cpu, snapshot_ball + 0x1Cu),
            (double)guest_read_f32(cpu, snapshot_ball + 0x20u),
            ball, ball ? mem_read32(cpu, ball + 0x24u) : 0u,
            ball ? (double)guest_read_f32(cpu, ball + 0x40u) : 0.0,
            ball ? (double)guest_read_f32(cpu, ball + 0x44u) : 0.0,
            ball ? (double)guest_read_f32(cpu, ball + 0x48u) : 0.0,
            drawable,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x34u) : 0.0,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x38u) : 0.0,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x3Cu) : 0.0,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x58u) : 0.0,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x5Cu) : 0.0,
            drawable ? (double)guest_read_f32(cpu, drawable + 0x60u) : 0.0);
}

// GXLoadPosMtxImm(MtxPtr mtx, u32 pnIdx): every 3D actor/camera modelview is
// loaded here. The frame-end gx_modelview snapshot only catches the LAST matrix
// (a 2D/overlay layer), so to tell whether the recomp ever applies the real 3D
// camera tilt we sample the matrices loaded mid-frame. To avoid flooding we log
// only matrices with a meaningful rotation (|row1.z| or |row2.y| > 0.1, the
// camera-tilt elements) plus a per-frame count of how many loads carried tilt.
static unsigned g_posmtx_loads_this_frame = 0;
static unsigned g_posmtx_tilted_this_frame = 0;
static unsigned g_posmtx_logged = 0;
static void notify_GXLoadPosMtxImm(CPUState* cpu) {
    static int matrix_log_enabled = -1;
    if (matrix_log_enabled < 0)
        matrix_log_enabled = getenv("ED_MATRIX_LOG") != NULL ? 1 : 0;
    const bool ball_load =
        ball_state_log_enabled() &&
        guest_backchain_contains(cpu, 0x8011DF10u, 0x8011E38Cu);
    if (!matrix_log_enabled && !ball_load)
        return;
    const u32 mtx_addr = hle_arg_u32(cpu, 0);
    const u32 pn_idx = hle_arg_u32(cpu, 1);
    u8 raw[48];
    copy_guest_to_host(cpu, mtx_addr, raw, sizeof raw);
    float m[12];
    for (int i = 0; i < 12; i++) {
        u32 b = ((u32)raw[i * 4] << 24) | ((u32)raw[i * 4 + 1] << 16) |
                ((u32)raw[i * 4 + 2] << 8) | (u32)raw[i * 4 + 3];
        memcpy(&m[i], &b, sizeof(float));
    }
    if (ball_load) {
        static unsigned ball_matrix_count = 0;
        ++ball_matrix_count;
        if (ball_matrix_count <= 40u || (ball_matrix_count % 60u) == 0u) {
            fprintf(stderr,
                    "[ball-posmtx] load=%u guest-frame=%llu begin=%u "
                    "addr=0x%08X pn=%u lr=0x%08X\n"
                    "  % .7g % .7g % .7g % .7g\n"
                    "  % .7g % .7g % .7g % .7g\n"
                    "  % .7g % .7g % .7g % .7g\n",
                    ball_matrix_count,
                    (unsigned long long)(cpu->timebase / 675000ull),
                    g_gx_begin_count, mtx_addr, pn_idx, cpu->lr,
                    (double)m[0], (double)m[1], (double)m[2], (double)m[3],
                    (double)m[4], (double)m[5], (double)m[6], (double)m[7],
                    (double)m[8], (double)m[9], (double)m[10], (double)m[11]);
        }
    }
    if (!matrix_log_enabled)
        return;
    ++g_posmtx_loads_this_frame;
    // Row1.z = m[6], Row2.y = m[9] carry the camera pitch/tilt rotation.
    const float tilt = (m[6] < 0 ? -m[6] : m[6]) + (m[9] < 0 ? -m[9] : m[9]);
    if (tilt > 0.1f) {
        ++g_posmtx_tilted_this_frame;
        if (g_posmtx_logged < 60u) {
            ++g_posmtx_logged;
            fprintf(stderr,
                    "[posmtx] id=%u TILTED:\n  % .5g % .5g % .5g % .5g\n"
                    "  % .5g % .5g % .5g % .5g\n  % .5g % .5g % .5g % .5g\n",
                    pn_idx, (double)m[0], (double)m[1], (double)m[2], (double)m[3],
                    (double)m[4], (double)m[5], (double)m[6], (double)m[7],
                    (double)m[8], (double)m[9], (double)m[10], (double)m[11]);
        }
    }
}

static void notify_GXLoadTexObj(CPUState* cpu) {
    record_GXLoadTexObj(cpu, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1));
}

static void notify_GXLoadTlut(CPUState* cpu) {
    u32 slot = hle_arg_u32(cpu, 1);
    if (slot >= GX_MAX_TLUTS)
        return;
    u32 obj = hle_arg_u32(cpu, 0);
    u32 load_tlut0 = mem_read32(cpu, obj + 4u);
    u32 guest_data = GC_RAM_BASE | ((load_tlut0 & 0x001FFFFFu) << 5);
    u32 format = (mem_read32(cpu, obj) >> 10) & 3u;
    u16 entries = mem_read16(cpu, obj + 8u);
    u32 data_bytes = (u32)entries * 2u;
    u32 data_hash = guest_hash(cpu, guest_data, data_bytes, &data_bytes);
    const u32 version =
        gx_tlut_resource_version(format, entries, data_bytes, data_hash);
    GxTlutBinding* binding = &g_tluts[slot];
    binding->valid = true;
    binding->object = version;
    binding->guest_data = guest_data;
    binding->format = format;
    binding->entries = entries;
    binding->data_bytes = data_bytes;
    binding->data_hash = data_hash;
    binding->version = version;
    binding->emitted_version = 0;
}

static void emit_gx_resource_metadata(CPUState* cpu) {
    for (u32 slot = 0; slot < GX_MAX_TLUTS; slot++) {
        GxTlutBinding* binding = &g_tluts[slot];
        if (!binding->valid)
            continue;
        if (binding->emitted_version == binding->version)
            continue;
        void* data = graphics_guest_pointer(cpu, binding->guest_data, NULL);
        dol_platform_load_tlut_guest((u8)slot, binding->guest_data, data,
                                     binding->format, binding->entries,
                                     binding->object, binding->version);
        binding->emitted_version = binding->version;
    }

    for (u32 slot = 0; slot < GX_MAX_TEXTURES; slot++) {
        GxTextureBinding* binding = &g_textures[slot];
        if (!binding->valid)
            continue;
        if (binding->emitted_version == binding->version)
            continue;
        void* data = graphics_guest_pointer(cpu, binding->guest_data, NULL);
        if (g_graphics_log && g_gx_begin_count == 1 && data != NULL) {
            u64 pixels = (u64)binding->width * binding->height;
            u32 bytes = (binding->format == 0u || binding->format == 8u ||
                         binding->format == 14u)
                            ? (u32)((pixels + 1u) / 2u)
                            : (binding->format == 1u || binding->format == 2u ||
                               binding->format == 9u)
                                  ? (u32)pixels
                                  : (binding->format == 6u) ? (u32)(pixels * 4u)
                                                            : (u32)(pixels * 2u);
            const u8* source = (const u8*)data;
            u32 nonzero = 0;
            u32 hash = 2166136261u;
            for (u32 i = 0; i < bytes; i++) {
                nonzero += source[i] != 0;
                hash = (hash ^ source[i]) * 16777619u;
            }
            fprintf(stderr, "[gfx] tex-data slot=%u bytes=%u nonzero=%u hash=%08X\n",
                    slot, bytes, nonzero, hash);
        }
        if (g_graphics_log && g_gx_begin_count < 12)
            fprintf(stderr,
                    "[gfx] tex slot=%u obj=0x%08X data=0x%08X host=%p "
                    "%ux%u fmt=%u tlut=%u flags=0x%02X ver=%u\n",
                    slot, binding->object, binding->guest_data, data,
                    binding->width, binding->height, binding->format,
                    binding->tlut, binding->flags, binding->version);
        if (g_movie_log && binding->format == 1u) {
            const unsigned movie_tex_seq = ++g_movie_texture_load_count;
            if (movie_tex_seq < 96u || (movie_tex_seq % 60u) == 0u) {
                fprintf(stderr,
                        "[movie] draw-tex slot=%u data=0x%08X %ux%u fmt=I8 "
                        "bytes=%u hash=%08X ver=%u begin=%u seq=%u\n",
                        slot, binding->guest_data, binding->width, binding->height,
                        binding->data_bytes, binding->data_hash, binding->version,
                        g_gx_begin_count, movie_tex_seq);
            }
        }
        dol_platform_load_texture_guest(
            (u8)slot, binding->guest_data, data, binding->width,
            binding->height, binding->format, binding->tlut,
            (binding->flags & 1u) != 0, binding->object, binding->version);
        binding->emitted_version = binding->version;
    }
}

static void notify_GXBegin(CPUState* cpu) {
    ++g_gx_begin_count;
    if (ball_state_log_enabled() &&
        guest_backchain_contains(cpu, 0x8011DF10u, 0x8011E38Cu)) {
        fprintf(stderr,
                "[ball-draw] guest-frame=%llu begin=%u prim=%u fmt=%u "
                "count=%u lr=0x%08X\n",
                (unsigned long long)(cpu->timebase / 675000ull),
                g_gx_begin_count, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1),
                hle_arg_u32(cpu, 2), cpu->lr);
    }
    if (g_graphics_log && g_gx_begin_count <= 12)
        fprintf(stderr,
                "[gfx] begin #%u prim=%u fmt=%u count=%u lr=0x%08X\n",
                g_gx_begin_count, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1),
                hle_arg_u32(cpu, 2), cpu->lr);
    if (g_graphics_log && g_gx_begin_count == 1) {
        u32 packet = cpu->gpr[30];
        fprintf(stderr,
                "[gfx] packet=0x%08X index=0x%08X vertices=%u prim=%u "
                "streams=%u stream-list=0x%08X\n",
                packet, mem_read32(cpu, packet + 4u), mem_read16(cpu, packet + 8u),
                mem_read8(cpu, packet + 0x0Au), mem_read8(cpu, packet + 0x0Bu),
                mem_read32(cpu, packet + 0x0Cu));
        fprintf(stderr,
                "[gfx] packet-state texture=%08X%08X material=0x%08X "
                "program=0x%08X raster=0x%08X matrix=0x%08X "
                "textures=%08X,%08X,%08X,%08X,%08X,%08X "
                "texconfig=%u user-key=0x%08X material-set=0x%08X\n",
                mem_read32(cpu, packet + 0x10u),
                mem_read32(cpu, packet + 0x14u),
                mem_read32(cpu, packet + 0x18u),
                mem_read32(cpu, packet + 0x1Cu),
                mem_read32(cpu, packet + 0x20u),
                mem_read32(cpu, packet + 0x24u),
                mem_read32(cpu, packet + 0x28u),
                mem_read32(cpu, packet + 0x2Cu),
                mem_read32(cpu, packet + 0x30u),
                mem_read32(cpu, packet + 0x34u),
                mem_read32(cpu, packet + 0x38u),
                mem_read32(cpu, packet + 0x3Cu),
                mem_read8(cpu, packet + 0x40u),
                mem_read32(cpu, packet + 0x42u),
                mem_read32(cpu, packet + 0x46u));
        fprintf(stderr,
                "[gfx] state view=%u program=0x%08X texconfig=0x%08X "
                "viewport=%08X,%08X,%08X,%08X\n",
                mem_read32(cpu, 0x80374010u), mem_read32(cpu, 0x80372FA4u),
                mem_read32(cpu, 0x80374024u), mem_read32(cpu, 0x8032C238u),
                mem_read32(cpu, 0x8032C23Cu), mem_read32(cpu, 0x8032C240u),
                mem_read32(cpu, 0x8032C244u));
    }
}

static void notify_GXCopyTex(CPUState* cpu) {
    u32 address = hle_arg_u32(cpu, 0);
    void* data = graphics_guest_pointer(cpu, address, NULL);
    dol_platform_set_copy_destination_guest(address, data);
}

// GXCopyDisp(void* dest, GXBool clear) copies the EFB to the external frame
// buffer -- this is the game's real frame boundary (one per rendered frame).
// Drive Aurora's present here so each game frame is drained, rendered, and
// reset on its own. Presenting on VIWaitForRetrace instead let the front-end's
// load/transition loop (which renders many frames between retraces) pile every
// frame's geometry into a single Aurora frame packet, overflowing its fixed
// per-frame vertex/index staging buffers (ByteBuffer::resize abort). Aurora
// presents the EFB directly, so the stubbed display copy is harmless; we only
// need the boundary signal.
// Dump the game's GL/glx transform globals (G4QE01 addresses) as big-endian
// floats so the recomp's per-frame matrices can be diffed against Dolphin's
// View->Memory read of the same addresses. Gated by ED_MATRIX_LOG; rate
// limited so a long run does not flood. The conclusion fork: matching guest
// matrices + missing geometry -> bug is downstream (XF emission/Aurora); a
// degenerate/diverging matrix -> upstream recomp matrix math.
static void matrix_log_floats(CPUState* cpu, const char* name, u32 addr,
                              u32 count) {
    u8 raw[64];
    if (count * 4u > sizeof(raw))
        count = (u32)(sizeof(raw) / 4u);
    copy_guest_to_host(cpu, addr, raw, count * 4u);
    fprintf(stderr, "[matrix] %s @0x%08X:", name, addr);
    for (u32 i = 0; i < count; i++) {
        u32 bits = ((u32)raw[i * 4 + 0] << 24) | ((u32)raw[i * 4 + 1] << 16) |
                   ((u32)raw[i * 4 + 2] << 8) | (u32)raw[i * 4 + 3];
        float f;
        memcpy(&f, &bits, sizeof(f));
        if ((i & 3u) == 0u)
            fprintf(stderr, "\n  ");
        fprintf(stderr, " % .6g", (double)f);
    }
    fprintf(stderr, "\n");
}

static void matrix_log_frame(CPUState* cpu) {
    static int s_enabled = -1;
    static unsigned s_frame = 0;
    if (s_enabled < 0)
        s_enabled = getenv("ED_MATRIX_LOG") != NULL ? 1 : 0;
    if (!s_enabled)
        return;
    ++s_frame;
    if (s_frame > 20u && (s_frame % 60u) != 0u)
        return;
    fprintf(stderr, "[matrix] ---- frame %u ----\n", s_frame);
    matrix_log_floats(cpu, "gx_proj     ", 0x8032C090u, 16u); // projection 4x4
    matrix_log_floats(cpu, "gx_modelview", 0x8032C0D0u, 12u); // camera x object
    matrix_log_floats(cpu, "gx_mview    ", 0x8032C060u, 12u); // view (camera)
    // How many of this frame's GXLoadPosMtxImm loads carried a real 3D rotation.
    // Resolves whether the recomp ever applies the camera tilt (H2) or never
    // does (H1) — independent of the last-set frame-end gx_modelview.
    fprintf(stderr, "[matrix] posmtx loads=%u tilted=%u\n",
            g_posmtx_loads_this_frame, g_posmtx_tilted_this_frame);
    g_posmtx_loads_this_frame = 0;
    g_posmtx_tilted_this_frame = 0;
}

static void notify_GXCopyDisp(CPUState* cpu) {
    // TEMP DIAG (G013 cutscene): observe the guest transition-state flags each
    // frame so a live goal celebration can discriminate "guest chose not to
    // render the world" from "host skipped the draws". Gated by env.
    {
        static int s_cutscene_diag = -1;
        if (s_cutscene_diag < 0)
            s_cutscene_diag = getenv("ED_CUTSCENE_DIAG") != NULL ? 1 : 0;
        if (s_cutscene_diag) {
            static u64 s_diag_frame = 0;
            u8 render_world = mem_read8(cpu, 0x8037273Cu); // g_bRenderWorld
            // Log only transitions / every 60th frame to cut spam; always log
            // when world is off (H3-adjacent guest skip).
            static u8 s_prev_rw = 0xFFu;
            u64 fr = ++s_diag_frame;
            if (render_world != s_prev_rw || render_world == 0u ||
                (fr % 60u) == 0u)
                fprintf(stderr, "[cutscene] frame=%llu g_bRenderWorld=%u\n",
                        (unsigned long long)fr, render_world);
            s_prev_rw = render_world;
        }
    }
    matrix_log_frame(cpu);
    if (g_frame_array_bytes > g_frame_array_bytes_peak)
        g_frame_array_bytes_peak = g_frame_array_bytes;
    if (g_graphics_log && g_frame_array_calls)
        fprintf(stderr,
                "[gfx] frame array uploads: calls=%u bytes=%llu (%.2f MB) peak=%.2f MB cap=8MB\n",
                g_frame_array_calls,
                (unsigned long long)g_frame_array_bytes,
                (double)g_frame_array_bytes / (1024.0 * 1024.0),
                (double)g_frame_array_bytes_peak / (1024.0 * 1024.0));
    g_frame_array_bytes = 0;
    g_frame_array_calls = 0;
    movie_cadence_present(cpu);
}

static void notify_VIConfigure(CPUState* cpu) {
    u32 mode = hle_arg_u32(cpu, 0);
    if (!mode)
        return;
    if (g_graphics_log)
        fprintf(stderr,
                "[gfx] VIConfigure mode=0x%08X tv=%u fb=%ux%u xfb=%u vi=%ux%u\n",
                mode, mem_read32(cpu, mode), mem_read16(cpu, mode + 4u),
                mem_read16(cpu, mode + 6u), mem_read16(cpu, mode + 8u),
                mem_read16(cpu, mode + 0x0Eu), mem_read16(cpu, mode + 0x10u));
    dol_platform_configure_vi(
        mem_read32(cpu, mode),
        mem_read16(cpu, mode + 4u),
        mem_read16(cpu, mode + 6u),
        mem_read16(cpu, mode + 8u),
        mem_read16(cpu, mode + 0x0Eu),
        mem_read16(cpu, mode + 0x10u));
}

// E7 Virtual XFB: latch guest XFB address for present-from-XFB.
static void notify_VISetNextFrameBuffer(CPUState* cpu) {
    u32 fb = hle_arg_u32(cpu, 0);
    dol_platform_set_next_xfb(fb & 0x1FFFFFFFu);
}

// The frame is presented at VIFlush, not at GXCopyDisp as the Strikers host
// did: this game copies the frame (GXCopyDisp), then points the VI at it
// (VISetNextFrameBuffer) and flushes. Presenting on entry to GXCopyDisp showed
// the VI's buffer before its display copy existed, which was a black window.
static void notify_VIFlush(CPUState* cpu) {
    (void)cpu;
    dol_platform_flush_xfb();
    mmio_fifo_dump_note("present", 0, 0);
    dol_platform_present();
}

// TEMP DIAG (G013 H3): guest glxSwapSetBlack / VISetBlack. Gated by
// ED_CUTSCENE_DIAG. Discriminates "guest left VI black latched" from
// host skip paths (H1/H2). Does not alter black state — observe only.
static void notify_glxSwapSetBlack(CPUState* cpu) {
    static int s_cutscene_diag = -1;
    if (s_cutscene_diag < 0)
        s_cutscene_diag = getenv("ED_CUTSCENE_DIAG") != NULL ? 1 : 0;
    if (!s_cutscene_diag)
        return;
    fprintf(stderr, "[cutscene] glxSwapSetBlack black=%u lr=0x%08X\n",
            cpu->gpr[3] & 0xFFu, cpu->lr);
}

static void notify_VISetBlack(CPUState* cpu) {
    // E7: always latch black into the platform (present-from-XFB respects it).
    dol_platform_set_xfb_black((cpu->gpr[3] & 0xFFu) != 0u);
    {
        static int s_cutscene_diag = -1;
        if (s_cutscene_diag < 0)
            s_cutscene_diag = getenv("ED_CUTSCENE_DIAG") != NULL ? 1 : 0;
        if (s_cutscene_diag)
            fprintf(stderr, "[cutscene] VISetBlack black=%u lr=0x%08X\n",
                    cpu->gpr[3] & 0xFFu, cpu->lr);
    }
}

static void notify_VIWaitForRetrace(CPUState* cpu) {
    ++g_vi_wait_count;
    if (g_graphics_log && (g_vi_wait_count <= 12u || g_vi_wait_count % 60u == 0u)) {
        u32 manager = mem_read32(cpu, 0x803742A4u);
        u32 active = manager ? mem_read32(cpu, manager + 0xA04u) : 0u;
        fprintf(stderr, "[gfx] retrace=%u async-manager=0x%08X active=0x%08X",
                g_vi_wait_count, manager, active);
        if (active) {
            u32 entry = mem_read32(cpu, active);
            fprintf(stderr,
                    " entry=0x%08X file=0x%08X callback=0x%08X buffer=0x%08X "
                    "size=%u position=%u phase=%u remaining=%u",
                    entry, mem_read32(cpu, entry + 8u), mem_read32(cpu, entry + 0x0Cu),
                    mem_read32(cpu, entry + 0x10u), mem_read32(cpu, entry + 0x14u),
                    mem_read32(cpu, entry + 0x18u), mem_read32(cpu, entry + 0x20u),
                    mem_read32(cpu, entry + 0x24u));
        }
        fputc('\n', stderr);
    }
    // The frame is presented from GXCopyDisp (the real frame boundary); the VI
    // retrace only paces the game (handled by the retrace interrupt).
}

static void hle_PADInit(CPUState* cpu) {
    hle_set_u32(cpu, dol_platform_pad_init() ? 1u : 0u);
}

// The game's pause menu (inventory, map, magick, options), where L and R page
// it: its button icons show bumpers there and triggers in play (controls.cpp).
// Entering sets a small-data flag and pushes a render state; leaving pops the
// state and clears the flag, except on the two exits to an area change or a
// cutscene, which leave the flag set until the next area loads. So the menu is
// open while both hold. The two r13 offsets come from the code
// (find_game_menu); 0 when it was not found.
static s32 g_menu_flag_offset, g_menu_depth_offset;

static bool game_menu_open(CPUState* cpu) {
    const u32 sda = cpu->gpr[13];
    if (g_menu_flag_offset == 0 || sda < GC_RAM_BASE + 0x8000u ||
        sda - GC_RAM_BASE > cpu->ram_size - 0x8000u)
        return false;  // not found, or before the game set r13
    return mem_read32(cpu, sda + (u32)g_menu_flag_offset) != 0u &&
           (s32)mem_read32(cpu, sda + (u32)g_menu_depth_offset) > 0;
}

// A cutscene, where RB or Tab fast-forwards (controls.cpp): one of the movies is
// open, or a scene plays in the letterbox bars. The game's scene flag is set
// while one plays, and the bars' height is a float it keeps at 60 while they
// show (also on the title screen, where the flag is clear) and 0 in play,
// 0xBC into an object whose address one function loads. Both from the code
// (find_letterbox); 0 when not found.
static u32 g_letterbox_height;
static s32 g_scene_flag_offset;
static bool sda_ready(const CPUState* cpu);
static void hold_stats(CPUState* cpu);
static void apply_debug_views(CPUState* cpu);
static void spawn_requested(CPUState* cpu);

// Whether a cutscene plays (as the fast-forward prompt has it): set at each pad
// read, read at each frame for the picture (hle_frame_boundary).
static volatile bool g_cutscene_now;

static bool cutscene_playing(CPUState* cpu) {
    if (g_movie_file != 0u)
        return true;
    return g_letterbox_height != 0u && g_scene_flag_offset != 0 && sda_ready(cpu) &&
           mem_read32(cpu, cpu->gpr[13] + (u32)g_scene_flag_offset) != 0u &&
           guest_read_f32(cpu, g_letterbox_height) > 0.0f;
}

static void quick_swap(CPUState* cpu, bool pressed);
static void hle_PADRead(CPUState* cpu) {
    u32 out = hle_arg_u32(cpu, 0);
    DolPadState state[4];
    memset(state, 0, sizeof state);
    controls_set_game_menu(game_menu_open(cpu));
    g_cutscene_now = cutscene_playing(cpu);
    controls_set_cutscene(g_cutscene_now);
    controls_note_frame(cpu->timebase / 675000ull);
    hold_stats(cpu);
    apply_debug_views(cpu);
    spawn_requested(cpu);
    u32 motor_mask = dol_platform_pad_read(state);
    if (camera_pad_buttons(cpu, state[0].button))
        state[0].stick_x = state[0].stick_y = 0;
    interrupt_set_speed(controls_fast_forward() ? 4u : 1u);
    if (g_auto_input) {
        const u64 frame = cpu->timebase / 675000ull;
        if (frame >= 135u && ((frame - 135u) % 90u) < 12u) {
            state[0].button |= 0x0100u;
            state[0].analog_a = 0xFFu;
            if (g_auto_input_last_pulse != frame) {
                fprintf(stderr, "[input] scripted A at frame %llu\n",
                        (unsigned long long)frame);
                g_auto_input_last_pulse = frame;
            }
        }
        state[0].error = 0;
    }
    if (g_auto_input_once_frame != 0) {
        const u64 frame = cpu->timebase / 675000ull;
        if (frame >= g_auto_input_once_frame &&
            frame < g_auto_input_once_frame + 8u &&
            g_auto_input_once_sent != g_auto_input_once_frame) {
            state[0].button |= 0x0100u;
            state[0].analog_a = 0xFFu;
            state[0].error = 0;
            fprintf(stderr, "[input] one-shot A at frame %llu\n",
                    (unsigned long long)frame);
            g_auto_input_once_sent = g_auto_input_once_frame;
        }
    }
    if (g_auto_skip_card_prompt) {
        const u64 frame = cpu->timebase / 675000ull;
        u16 scripted = 0;
        const char* action = NULL;
        if (frame >= 360u && frame < 372u) {
            scripted = 0x0004u; // PAD_BUTTON_DOWN
            action = "Down";
        } else if (frame >= 420u && frame < 432u) {
            scripted = 0x0100u; // PAD_BUTTON_A
            action = "A";
        }
        if (scripted != 0) {
            state[0].button |= scripted;
            if (scripted == 0x0004u)
                state[0].stick_y = -80;
            if (scripted == 0x0100u)
                state[0].analog_a = 0xFFu;
            state[0].error = 0;
            if (g_auto_skip_card_last_pulse != frame) {
                fprintf(stderr, "[input] card-prompt %s at frame %llu\n",
                        action, (unsigned long long)frame);
                g_auto_skip_card_last_pulse = frame;
            }
        }
    }
    if (input_script_apply(cpu, &state[0].button, &state[0].stick_x,
                           &state[0].stick_y, &state[0].analog_a))
        state[0].error = 0;
    if (skip_intro_apply(cpu, &state[0].button, state[0].stick_x, state[0].stick_y,
                         &state[0].analog_a))
        state[0].error = 0;
    mash_to_gameplay_apply(cpu, &state[0].button, &state[0].stick_x,
                           &state[0].analog_a);
    if (g_mash_to_gameplay)
        state[0].error = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 p = out + i * 12u;
        mem_write16(cpu, p, state[i].button);
        mem_write8(cpu, p + 2u, (u8)state[i].stick_x);
        mem_write8(cpu, p + 3u, (u8)state[i].stick_y);
        mem_write8(cpu, p + 4u, (u8)state[i].substick_x);
        mem_write8(cpu, p + 5u, (u8)state[i].substick_y);
        mem_write8(cpu, p + 6u, state[i].trigger_left);
        mem_write8(cpu, p + 7u, state[i].trigger_right);
        mem_write8(cpu, p + 8u, state[i].analog_a);
        mem_write8(cpu, p + 9u, state[i].analog_b);
        mem_write8(cpu, p + 10u, (u8)state[i].error);
        mem_write8(cpu, p + 11u, 0);
    }
    hle_set_u32(cpu, motor_mask);
    quick_swap(cpu, controls_take_swap());  // last: it may go on in the game
}

static void hle_PADReset(CPUState* cpu) {
    bool reset = dol_platform_pad_reset(hle_arg_u32(cpu, 0));
    hle_set_u32(cpu, (reset || g_mash_to_gameplay) ? 1u : 0u);
}

static void hle_PADRecalibrate(CPUState* cpu) {
    bool recalibrated = dol_platform_pad_recalibrate(hle_arg_u32(cpu, 0));
    hle_set_u32(cpu, (recalibrated || g_mash_to_gameplay) ? 1u : 0u);
}

static void hle_PADControlMotor(CPUState* cpu) {
    dol_platform_pad_control_motor(hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1));
}

static void hle_PADSetSpec(CPUState* cpu) {
    dol_platform_pad_set_spec(hle_arg_u32(cpu, 0));
}
#else
// Deterministic controller pulses for headless integration tests. Port 1 always
// reports a connected controller (with nothing pressed unless scripted): this
// game parks on its "controller unplugged" screen otherwise.
static bool headless_scripted_pad(CPUState* cpu,
                                  u16* buttons,
                                  s8* stick_x,
                                  s8* stick_y,
                                  u8* analog_a) {
    const bool connected = true;
    const u64 frame = cpu->timebase / 675000ull;
    if (g_auto_input) {
        const bool pressed = frame >= 135u && ((frame - 135u) % 90u) < 12u;
        if (pressed) {
            *buttons |= 0x0100u;
            *analog_a = 0xFFu;
            if (g_auto_input_last_pulse != frame) {
                fprintf(stderr, "[input] scripted A at frame %llu\n",
                        (unsigned long long)frame);
                g_auto_input_last_pulse = frame;
            }
        }
    }
    (void)input_script_apply(cpu, buttons, stick_x, stick_y, analog_a);
    (void)skip_intro_apply(cpu, buttons, *stick_x, *stick_y, analog_a);
    mash_to_gameplay_apply(cpu, buttons, stick_x, analog_a);
    return connected;
}

static void hle_PADInit(CPUState* cpu) {
    hle_set_u32(cpu, 1u);
}

static void hle_PADRead(CPUState* cpu) {
    const u32 out = hle_arg_u32(cpu, 0);
    u16 buttons = 0;
    s8 stick_x = 0;
    s8 stick_y = 0;
    u8 analog_a = 0;
    const bool connected =
        headless_scripted_pad(cpu, &buttons, &stick_x, &stick_y, &analog_a);
    for (u32 i = 0; i < 4u; i++) {
        const u32 p = out + i * 12u;
        mem_write16(cpu, p, i == 0u ? buttons : 0u);
        mem_write8(cpu, p + 2u, (u8)(i == 0u ? stick_x : 0));
        mem_write8(cpu, p + 3u, (u8)(i == 0u ? stick_y : 0));
        for (u32 byte = 4u; byte < 8u; byte++)
            mem_write8(cpu, p + byte, 0u);
        mem_write8(cpu, p + 8u, i == 0u ? analog_a : 0u);
        mem_write8(cpu, p + 9u, 0u);
        mem_write8(cpu, p + 10u, (u8)((i == 0u && connected) ? 0 : -1));
        mem_write8(cpu, p + 11u, 0u);
    }
    hle_set_u32(cpu, 0u);
}

static void hle_PADReset(CPUState* cpu) {
    hle_set_u32(cpu, 1u);
}

static void hle_PADRecalibrate(CPUState* cpu) {
    hle_set_u32(cpu, 1u);
}

static void hle_PADControlMotor(CPUState* cpu) {
    (void)cpu;
}

static void hle_PADSetSpec(CPUState* cpu) {
    (void)cpu;
}
#endif

// ---------------------------------------------------------------------------
// Handler registry
// ---------------------------------------------------------------------------
// Aurora-implemented SDK functions, matched by name against the generated table.
static const HleEntry kHandlers[] = {
    { "OSReport",          hle_OSReport },
    { "ARInit",            hle_ARInit },
    { "ARGetBaseAddress",  hle_ARGetBaseAddress },
    { "ARGetSize",         hle_ARGetSize },
    { "ARGetDMAStatus",    hle_ARGetDMAStatus },
    { "ARStartDMA",        hle_ARStartDMA },
    { "CARDInit",          hle_CARDInit },
    { "CARDProbe",         hle_CARDProbe },
    { "CARDProbeEx",       hle_CARDProbeEx },
    { "CARDGetResultCode", hle_CARDGetResultCode },
    { "CARDGetFastMode",   hle_CARDGetFastMode },
    { "CARDGetXferredBytes", hle_CARDGetXferredBytes },
    { "CARDMountAsync",    hle_CARDMountAsync },
    { "CARDCheckExAsync",  hle_CARDCheckExAsync },
    { "CARDCheckAsync",    hle_CARDCheckAsync },
    { "CARDFreeBlocks",    hle_CARDFreeBlocks },
    { "CARDOpen",          hle_CARDOpen },
    { "CARDCreateAsync",   hle_CARDCreateAsync },
    { "CARDDeleteAsync",   hle_CARDDeleteAsync },
    { "CARDGetStatus",     hle_CARDGetStatus },
    { "CARDSetStatusAsync", hle_CARDSetStatusAsync },
    { "CARDGetSerialNo",   hle_CARDGetSerialNo },
    { "CARDUnmount",       hle_CARDUnmount },
    { "CARDClose",         hle_CARDClose },
    { "CARDReadAsync",     hle_CARDReadAsync },
    { "CARDWriteAsync",    hle_CARDWriteAsync },
};

// Functions intercepted by address rather than by Aurora name. These are host-
// owned hardware/OS boundaries below (or beside) the public SDK API: either a
// helper that busy-waits on unmodeled hardware (skipped) or a device the host
// implements itself (DVD, served from the ISO). Addresses are from the decomp
// symbol map (G4QE01).
typedef struct {
    u32         address;
    HleHandler  fn;
    const char* name;
} HleAddrEntry;

static const HleAddrEntry kAddrHandlers[] = {
    // DSP boot handshake: polls a DSP mailbox bit that never changes without a
    // modeled DSP. Audio is routed through Aurora, so skip the hardware init.
    { 0u, hle_noop,                     "__OSInitAudioSystem" },
    // Its counterpart on OSResetSystem: resets the DSP and waits for the reset
    // bit to clear, which it never does here (the game over's restart hung).
    { 0u, hle_noop,                     "__OSStopAudioSystem" },
    // AI sample-rate-converter calibration: times transitions of the AI sample
    // counter (__AIRegs[2]), which never ticks without modeled AI hardware.
    // Aurora owns audio, so skip the calibration (its result feeds only AI regs).
    { 0u, hle_noop,                     "__AI_SRC_INIT" },
    // MusyX's CPU-side sequencer and voice engine run unchanged. Only skip the
    // physical DSP task boot; audio.c executes the resulting AX command lists.
    { 0u, hle_salInitDsp,                "salInitDsp" },
    { 0u, hle_ARQPostRequest,            "ARQPostRequest" },
    { 0u, hle_return_zero,                "DSPCheckMailToDSP" },
    // Cache maintenance: this host has no dcache/icache model, so the SDK range
    // helpers would only loop dcbf/dcbi/dcbst/icbi (each a no-op through the
    // instruction fallback and a return to run_loop) over every 32-byte line:
    // ~0.6 MB a frame, 4.5 M round trips in 7 s at the "rats" cutscene. Skip them.
    { 0u, hle_noop,                     "DCInvalidateRange" },
    { 0u, hle_noop,                     "DCFlushRange" },
    { 0u, hle_noop,                     "DCStoreRange" },
    { 0u, hle_noop,                     "DCFlushRangeNoSync" },
    { 0u, hle_noop,                     "DCStoreRangeNoSync" },
    { 0u, hle_noop,                     "ICInvalidateRange" },
    // DVD: host serves the disc file system from the ISO (see DVD handlers).
    { 0u, hle_DVDInit,                  "DVDInit" },
    { 0u, hle_DVDConvertPathToEntrynum, "DVDConvertPathToEntrynum" },
    { 0u, hle_DVDFastOpen,              "DVDFastOpen" },
    { 0u, hle_DVDOpen,                  "DVDOpen" },
    { 0u, hle_DVDChangeDir,             "DVDChangeDir" },
    { 0u, hle_DVDGetCurrentDir,         "DVDGetCurrentDir" },
    { 0u, hle_DVDClose,                 "DVDClose" },
    { 0u, hle_DVDReadAsyncPrio,         "DVDReadAsyncPrio" },
    { 0u, hle_DVDGetCommandBlockStatus, "DVDGetCommandBlockStatus" },
    { 0u, hle_DVDGetDriveStatus,        "DVDGetDriveStatus" },
    { 0u, hle_DVDReadPrio,              "DVDReadPrio" },
    { 0u, hle_DVDReadAbsAsyncPrio,      "DVDReadAbsAsyncPrio" },
    { 0u, hle_DVDReadDiskID,            "DVDReadDiskID" },
    { 0u, hle_DVDInquiryAsync,          "DVDInquiryAsync" },
    { 0u, hle_DVDCancelAsync,           "DVDCancelAsync" },
    { 0u, hle_DVDCancel,                "DVDCancel" },
    { 0u, hle_DVDCancelAll,             "DVDCancelAll" },
    { 0u, hle_DVDCheckDisk,             "DVDCheckDisk" },
    { 0u, hle_DVDGetCurrentDiskID,      "DVDGetCurrentDiskID" },
    { 0u, hle_DVDReset,                 "DVDReset" },
    { 0u, hle_DVDPrepareStreamAsync,    "DVDPrepareStreamAsync" },
    { 0u, hle_DVDPrepareStreamAbsAsync, "DVDPrepareStreamAbsAsync" },
    { 0u, hle_DVDCancelStreamAsync,     "DVDCancelStreamAsync" },
    { 0u, hle_DVDStopStreamAtEndAsync,  "DVDStopStreamAtEndAsync" },
    { 0u, hle_DVDGetStreamErrorStatusAsync, "DVDGetStreamErrorStatusAsync" },
    { 0u, hle_DVDGetStreamPlayAddrAsync, "DVDGetStreamPlayAddrAsync" },
    // CARDFormatAsync is present in G4QE01 but absent from Aurora's SDK header
    // intersection, so it is registered by its exact game address.
    { 0u, hle_CARDFormatAsync,           "CARDFormatAsync" },
    { 0u, hle_OSGetResetButtonState,    "OSGetResetButtonState" },
    { 0u, hle___OSReboot,               "__OSReboot" },
    { 0u, hle_Reset,                    "Reset" },
    // Locked-cache DMA helpers. THP video decode writes into the 0xE0000000
    // scratch area and uses these to move rows into MEM1 texture planes.
    { 0u, hle_LCStoreBlocks,             "LCStoreBlocks" },
    { 0u, hle_LCLoadBlocks,              "LCLoadBlocks" },
    { 0u, hle_LCStoreData,               "LCStoreData" },
    { 0u, hle_noop,                      "LCQueueWait" },
#ifdef ED_AURORA
    { 0u, hle_PSMTXConcat,                "PSMTXConcat" },
    { 0u, hle_GXSetArray,                "GXSetArray" },
    { 0u, hle_GXBegin,                   "GXBegin" },
    { 0u, hle_GXCallDisplayList,          "GXCallDisplayList" },
#endif
    { 0u, hle_PADReset,                  "PADReset" },
    { 0u, hle_PADRecalibrate,            "PADRecalibrate" },
    { 0u, hle_PADInit,                   "PADInit" },
    { 0u, hle_PADRead,                   "PADRead" },
    { 0u, hle_PADControlMotor,           "PADControlMotor" },
    { 0u, hle_PADSetSpec,                "PADSetSpec" },
};

// Functions to trace (log name + first args) without intercepting: the
// recompiled body still runs. A debugging aid for bringing up the OS scheduler,
// VI, and interrupt paths. Enabled with ED_HLE_LOG=1.
typedef struct {
    u32         address;
    const char* name;
} HleTraceEntry;

static HleTraceEntry kTrace[] = {
    { 0u, "GXGetGPStatus" },
    { 0u, "GXGetFifoStatus" },
    { 0u, "GXEnableBreakPt" },
    { 0u, "GXDisableBreakPt" },
    { 0u, "OSSendMessage" },
    { 0u, "OSReceiveMessage" },
    { 0u, "VISetPostRetraceCallback" },
    { 0u, "VISetPreRetraceCallback" },
    { 0u, "GXSetBreakPtCallback" },
    { 0u, "GXSetDrawDoneCallback" },
    { 0u, "GXSetDrawDone" },
    { 0u, "GXFinishInterruptHandler" },
    { 0u, "OSJamMessage" },
    { 0u, "OSDisableScheduler" },
    { 0u, "VISetBlack" },
    { 0u, "GXCopyDisp" },
    { 0u, "VISetNextFrameBuffer" },
    { 0u, "OSEnableScheduler" },
    { 0u, "ARInit" },
    { 0u, "ARGetBaseAddress" },
    { 0u, "ARGetSize" },
    { 0u, "VIInit" },
    { 0u, "VIWaitForRetrace" },
    { 0u, "VIConfigure" },
    { 0u, "VISetNextFrameBuffer" },
    { 0u, "OSLoadContext" },
    { 0u, "__OSReschedule" },
    { 0u, "OSResumeThread" },
    { 0u, "__OSInterruptInit" },
    { 0u, "OSSleepThread" },
    { 0u, "OSSuspendThread" },
    { 0u, "GXSetDrawDone" },
    { 0u, "GXFinishInterruptHandler" },
};

static const char* trace_name(u32 address) {
    for (size_t i = 0; i < sizeof kTrace / sizeof kTrace[0]; i++)
        if (kTrace[i].address == address)
            return kTrace[i].name;
    return NULL;
}

// Notify hooks run *alongside* the recompiled function (it still executes), to
// observe a call and drive host state -- unlike kAddrHandlers, which replace it.

// FinishQueue in GXMisc.c for G4QE01. A thread sleeps here (in GXWaitDrawDone)
// only while a draw-done token is in flight (DrawDone == 0), so the wait itself
// is the faithful trigger for the Pixel Engine FINISH interrupt. By the time
// execution reaches this OSSleepThread call external interrupts are disabled, so
// committing here enqueues the waiter before interrupt_poll can deliver FINISH,
// matching a GPU completing submitted work. This covers both the standalone
// GXSetDrawDone+GXWaitDrawDone pair and the inlined GXDrawDone() (which never
// calls the standalone GXSetDrawDone -- the loading-screen GXDrawDone() used to
// hang here forever because nothing armed the finish).
#define GX_FINISH_QUEUE ED_GX_FINISH_QUEUE

// This game sets a draw-done callback and calls GXSetDrawDone once a frame
// without ever waiting in GXWaitDrawDone; the callback, run from the PE finish
// interrupt, receives the message the main loop sends just after. Raise the
// interrupt once the GPU would have finished, after that send.
static void notify_GXSetDrawDone(CPUState* cpu) {
    camera_held_end(cpu);  // the frame is drawn: what the player holds as the game has it
    interrupt_defer_pe_finish();
}

static void notify_GXSetDrawSync(CPUState* cpu) {
    interrupt_commit_pe_token((u16)hle_arg_u32(cpu, 0));
}

static void notify_PPCMtwpar(CPUState* cpu) {
    (void)cpu;
    mmio_write_gather_reset();
}

// The breakpoint moves to the current write pointer: the GPU can now run up to
// there, through the tokens held behind the old breakpoint (interrupt.c).
static void notify_GXEnableBreakPt(CPUState* cpu) {
    (void)cpu;
    interrupt_gp_breakpoint_moved();
}

static void notify_OSSleepThread(CPUState* cpu) {
    if (hle_arg_u32(cpu, 0) == GX_FINISH_QUEUE)
        interrupt_commit_pe_finish();
}

static void notify_DSPSendMailToDSP(CPUState* cpu) {
    audio_dsp_mail(cpu, hle_arg_u32(cpu, 0));
}

// B2.1 measure: per-entry call counts for certificate-demanded MusyX API surface.
// Names are G4QE01 symbols; addresses from symbols.txt / certificate_G4QE01.json.
typedef struct {
    u32 address;
    const char* name;
    u64 calls;
} AudioApiCounter;

static AudioApiCounter g_audio_api[] = {
    { 0u, "sndInit", 0 },
    { 0u, "sndQuit", 0 },
    { 0u, "sndIsInstalled", 0 },
    { 0u, "sndSetHooks", 0 },
    { 0u, "sndFXStartParaInfo", 0 },
    { 0u, "sndFXKeyOff", 0 },
    { 0u, "sndFXCheck", 0 },
    { 0u, "sndFXCtrl", 0 },
    { 0u, "sndFXCtrl14", 0 },
    { 0u, "sndFXAssignVolGroup2FXId", 0 },
    { 0u, "sndVolume", 0 },
    { 0u, "sndSilence", 0 },
    { 0u, "sndOutputMode", 0 },
    { 0u, "sndSetAuxProcessingCallbacks", 0 },
    { 0u, "sndStreamActivate", 0 },
    { 0u, "sndStreamDeactivate", 0 },
    { 0u, "sndStreamAllocEx", 0 },
    { 0u, "sndStreamFree", 0 },
    { 0u, "sndStreamMixParameterEx", 0 },
    { 0u, "sndStreamARAMUpdate", 0 },
    { 0u, "sndStreamLPFParameter", 0 },
    { 0u, "sndStreamADPCMParameter", 0 },
    { 0u, "sndStreamFrq", 0 },
    { 0u, "sndPushGroup", 0 },
    { 0u, "sndPopGroup", 0 },
    { 0u, "sndSeqPlayEx", 0 },
    { 0u, "sndStackSetCurrent", 0 },
    { 0u, "sndStackGetSize", 0 },
    { 0u, "sndStackAdd", 0 },
    { 0u, "sndStackGetARAMAddressRange", 0 },
    { 0u, "sndStackGetAvailableSampleMemory", 0 },
    { 0u, "sndSetSampleDataUploadCallback", 0 },
    { 0u, "sndAddEmitter2StudioPara", 0 },
    { 0u, "sndUpdateEmitter", 0 },
    { 0u, "sndRemoveEmitter", 0 },
    { 0u, "sndCheckEmitter", 0 },
    { 0u, "sndEmitterVoiceID", 0 },
    { 0u, "sndAddListenerEx", 0 },
    { 0u, "sndUpdateListener", 0 },
    { 0u, "sndRemoveListener", 0 },
    { 0u, "sndPitchUpOne", 0 },
    { 0u, "sndGetPitch", 0 },
    { 0u, "sndSin", 0 },
    { 0u, "sndAuxCallbackPrepareReverbSTD", 0 },
    { 0u, "sndAuxCallbackUpdateSettingsReverbSTD", 0 },
    { 0u, "sndAuxCallbackShutdownReverbSTD", 0 },
    { 0u, "sndAuxCallbackPrepareReverbHI", 0 },
    { 0u, "sndAuxCallbackUpdateSettingsReverbHI", 0 },
    { 0u, "sndAuxCallbackShutdownReverbHI", 0 },
    { 0u, "sndAuxCallbackPrepareDelay", 0 },
    { 0u, "sndAuxCallbackUpdateSettingsDelay", 0 },
    { 0u, "sndAuxCallbackShutdownDelay", 0 },
    { 0u, "sndAuxCallbackPrepareChorus", 0 },
    { 0u, "sndAuxCallbackUpdateSettingsChorus", 0 },
    { 0u, "sndAuxCallbackShutdownChorus", 0 },
};

static void notify_audio_api(CPUState* cpu) {
    for (size_t i = 0; i < sizeof g_audio_api / sizeof g_audio_api[0]; i++) {
        if (g_audio_api[i].address == cpu->pc) {
            g_audio_api[i].calls++;
            if (g_audio_log && (g_audio_api[i].calls <= 8u ||
                                (g_audio_api[i].calls % 64u) == 0u))
                fprintf(stderr,
                        "[audio] API %s #%llu r3=0x%08X r4=0x%08X r5=0x%08X\n",
                        g_audio_api[i].name,
                        (unsigned long long)g_audio_api[i].calls, cpu->gpr[3],
                        cpu->gpr[4], cpu->gpr[5]);
            return;
        }
    }
    if (g_audio_log)
        fprintf(stderr, "[audio] API 0x%08X r3=0x%08X r4=0x%08X r5=0x%08X\n",
                cpu->pc, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
}

void hle_audio_api_report(void) {
    if (!g_audio_log)
        return;
    u64 total = 0;
    u32 fired = 0;
    for (size_t i = 0; i < sizeof g_audio_api / sizeof g_audio_api[0]; i++) {
        if (g_audio_api[i].calls) {
            fired++;
            total += g_audio_api[i].calls;
        }
    }
    fprintf(stderr,
            "[audio] API report: entries=%zu fired=%u total_calls=%llu\n",
            sizeof g_audio_api / sizeof g_audio_api[0], fired,
            (unsigned long long)total);
    for (size_t i = 0; i < sizeof g_audio_api / sizeof g_audio_api[0]; i++) {
        if (g_audio_api[i].calls)
            fprintf(stderr, "[audio]   %-40s %llu\n", g_audio_api[i].name,
                    (unsigned long long)g_audio_api[i].calls);
    }
    for (size_t i = 0; i < sizeof g_audio_api / sizeof g_audio_api[0]; i++) {
        if (!g_audio_api[i].calls)
            fprintf(stderr, "[audio]   %-40s 0 (demanded, never called)\n",
                    g_audio_api[i].name);
    }
}

static void notify_OSResetSystem(CPUState* cpu) {
    fprintf(stderr,
            "[reset] OSResetSystem mode=%u code=0x%08X force-menu=%u lr=0x%08X\n",
            cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->lr);
}

static void notify_SetNextState(CPUState* cpu) {
    if (g_mash_to_gameplay && g_mash_side_assigned &&
        !g_mash_route_complete) {
        if (g_mash_prematch && cpu->gpr[3] == 0x00000002u) {
            g_mash_route_complete = true;
            fprintf(stderr,
                    "[input] gameplay reached; controller is now neutral\n");
        } else if (!g_mash_prematch && cpu->gpr[3] == 0x00000100u) {
            g_mash_prematch = true;
            fprintf(stderr,
                    "[input] prematch reached; mashing A only\n");
        }
    }
    if (!g_state_log)
        return;
    const u32 manager = mem_read32(cpu, 0x803742B8u);
    fprintf(stderr,
            "[state] SetNextState next=0x%08X manager=0x%08X "
            "current=0x%08X pending=0x%08X lr=0x%08X\n",
            cpu->gpr[3], manager,
            manager ? mem_read32(cpu, manager + 8u) : 0u,
            manager ? mem_read32(cpu, manager + 0x0Cu) : 0u, cpu->lr);
}

static void notify_TaskManagerStartup(CPUState* cpu) {
    if (g_state_log)
        fprintf(stderr,
                "[state] TaskManager::Startup initial=0x%08X old=0x%08X "
                "lr=0x%08X timebase=%llu\n",
                cpu->gpr[3], mem_read32(cpu, 0x803742B8u), cpu->lr,
                (unsigned long long)cpu->timebase);
}

static void fe_route_pad_state(CPUState* cpu,
                               u16* buttons,
                               s8* stick_x,
                               s8* stick_y,
                               s8* err,
                               u16* just_pressed) {
    *buttons = 0;
    *stick_x = 0;
    *stick_y = 0;
    *err = -1;
    *just_pressed = 0;
    const u32 current = mem_read32(cpu, 0x80372FF0u); // PadStatus::s_Current
    if (current >= GC_RAM_BASE && current + 12u <= GC_RAM_BASE + cpu->ram_size) {
        *buttons = mem_read16(cpu, current);
        *stick_x = (s8)mem_read8(cpu, current + 2u);
        *stick_y = (s8)mem_read8(cpu, current + 3u);
        *err = (s8)mem_read8(cpu, current + 10u);
    }
    const u32 categories = mem_read32(cpu, 0x80372FF8u); // platpad.cpp padStatus
    if (categories >= GC_RAM_BASE &&
        categories + 0x382u <= GC_RAM_BASE + cpu->ram_size) {
        *just_pressed = mem_read16(cpu, categories + 0x380u);
    }
}

static bool fe_route_should_log(CPUState* cpu,
                                u16 buttons,
                                u16 just_pressed,
                                u64* last_frame) {
    const u64 frame = cpu->timebase / 675000ull;
    if (*last_frame == frame)
        return false;
    if (buttons != 0u || just_pressed != 0u || (frame % 120u) == 0u) {
        *last_frame = frame;
        return true;
    }
    return false;
}

static void notify_SHMainMenuUpdate(CPUState* cpu) {
    if (!g_state_log)
        return;
    static u64 s_last_frame = ~(u64)0;
    static s32 s_last_index = -999;
    const u32 self = cpu->gpr[3];
    const s32 index = (s32)mem_read32(cpu, self + 0x228u);
    const s32 count = (s32)mem_read32(cpu, self + 0x22Cu);
    const u32 flags = mem_read32(cpu, self + 0x234u);
    u16 buttons = 0;
    u16 just_pressed = 0;
    s8 stick_x = 0;
    s8 stick_y = 0;
    s8 err = -1;
    fe_route_pad_state(cpu, &buttons, &stick_x, &stick_y, &err, &just_pressed);
    const bool changed = index != s_last_index;
    if (changed || fe_route_should_log(cpu, buttons, just_pressed, &s_last_frame)) {
        fprintf(stderr,
                "[fe-route] main-menu frame=%llu self=0x%08X index=%d/%d "
                "flags=0x%08X pad=%04X jp=%04X stick=%d,%d err=%d%s\n",
                (unsigned long long)(cpu->timebase / 675000ull), self, index,
                count, flags, buttons, just_pressed, stick_x, stick_y, err,
                changed ? " index-change" : "");
        s_last_index = index;
    }
}

static void notify_IChooseSideCheckControllers(CPUState* cpu) {
    const u32 self = cpu->gpr[3];
    if (g_mash_to_gameplay && (s32)mem_read32(cpu, self) >= 0)
        g_mash_side_assigned = true;
    if (!g_state_log)
        return;
    static u64 s_last_frame = ~(u64)0;
    static s32 s_last_sides[4] = { -999, -999, -999, -999 };
    static u8 s_last_ready = 0xFFu;
    s32 sides[4];
    u8 ready = 0;
    for (u32 i = 0; i < 4u; ++i) {
        sides[i] = (s32)mem_read32(cpu, self + i * 4u);
        ready |= (mem_read8(cpu, self + 0x10u + i) != 0u) ? (u8)(1u << i) : 0u;
    }
    const s32 disabled_side = (s32)cpu->gpr[4];
    const s32 context = (s32)mem_read32(cpu, self + 0x9Cu);
    u16 buttons = 0;
    u16 just_pressed = 0;
    s8 stick_x = 0;
    s8 stick_y = 0;
    s8 err = -1;
    fe_route_pad_state(cpu, &buttons, &stick_x, &stick_y, &err, &just_pressed);
    bool changed = ready != s_last_ready;
    for (u32 i = 0; i < 4u; ++i)
        changed |= sides[i] != s_last_sides[i];
    if (changed || fe_route_should_log(cpu, buttons, just_pressed, &s_last_frame)) {
        fprintf(stderr,
                "[fe-route] choose-side frame=%llu self=0x%08X disabled=%d "
                "context=%d sides=%d,%d,%d,%d ready=0x%X pad=%04X jp=%04X "
                "stick=%d,%d err=%d%s\n",
                (unsigned long long)(cpu->timebase / 675000ull), self,
                disabled_side, context, sides[0], sides[1], sides[2], sides[3],
                ready, buttons, just_pressed, stick_x, stick_y, err,
                changed ? " side-change" : "");
        for (u32 i = 0; i < 4u; ++i)
            s_last_sides[i] = sides[i];
        s_last_ready = ready;
    }
}

static void notify_IChooseSidePositionController(CPUState* cpu) {
    if (!g_state_log)
        return;
    const u32 self = cpu->gpr[3];
    const s32 pad = (s32)cpu->gpr[4];
    if (pad < 0 || pad >= 4)
        return;
    const s32 side = (s32)mem_read32(cpu, self + (u32)pad * 4u);
    fprintf(stderr,
            "[fe-route] position-controller frame=%llu self=0x%08X pad=%d "
            "side=%d tween=%u vis=%u\n",
            (unsigned long long)(cpu->timebase / 675000ull), self, pad, side,
            cpu->gpr[5] != 0u, cpu->gpr[6] != 0u);
}

static void notify_MovieStart(CPUState* cpu) {
    if (!g_movie_log)
        return;
    char filename[256];
    hle_read_cstr(cpu, hle_arg_u32(cpu, 0), filename, sizeof filename);
    fprintf(stderr, "[movie] MovieStart file='%s' sound=%u loop=%u lr=0x%08X\n",
            filename, hle_arg_u32(cpu, 1), hle_arg_u32(cpu, 2), cpu->lr);
}

static void notify_MovieStop(CPUState* cpu) {
    if (g_movie_log)
        fprintf(stderr, "[movie] MovieStop lr=0x%08X\n", cpu->lr);
}

static void notify_MoviePlay(CPUState* cpu) {
    static unsigned count = 0;
    if (!g_movie_log)
        return;
    ++count;
    if (count <= 120u || (count % 60u) == 0u)
        fprintf(stderr, "[movie] MoviePlay #%u lr=0x%08X\n", count, cpu->lr);
}

static void notify_THPSimpleOpen(CPUState* cpu) {
    if (!g_movie_log)
        return;
    char filename[256];
    hle_read_cstr(cpu, hle_arg_u32(cpu, 0), filename, sizeof filename);
    fprintf(stderr, "[movie] THPSimpleOpen file='%s' lr=0x%08X\n",
            filename, cpu->lr);
}

static void notify_THPSimpleSetBuffer(CPUState* cpu) {
    if (g_movie_log)
        fprintf(stderr, "[movie] THPSimpleSetBuffer buffer=0x%08X lr=0x%08X\n",
                hle_arg_u32(cpu, 0), cpu->lr);
}

static void notify_THPSimplePreLoad(CPUState* cpu) {
    if (g_movie_log)
        fprintf(stderr, "[movie] THPSimplePreLoad loop=%u lr=0x%08X\n",
                hle_arg_u32(cpu, 0), cpu->lr);
}

static void notify_THPSimpleDecode(CPUState* cpu) {
    static unsigned count = 0;
    if (!g_movie_log)
        return;
    ++count;
    if (count <= 120u || (count % 60u) == 0u)
        fprintf(stderr, "[movie] THPSimpleDecode #%u audio-track=%d lr=0x%08X\n",
                count, (s32)hle_arg_u32(cpu, 0), cpu->lr);
}

static void notify_THPVideoDecode(CPUState* cpu) {
    static unsigned count = 0;
    if (!g_movie_log)
        return;
    ++count;
    if (count <= 120u || (count % 60u) == 0u)
        fprintf(stderr,
                "[movie] THPVideoDecode #%u frame=0x%08X y=0x%08X "
                "u=0x%08X v=0x%08X work=0x%08X lr=0x%08X\n",
                count, hle_arg_u32(cpu, 0), hle_arg_u32(cpu, 1),
                hle_arg_u32(cpu, 2), hle_arg_u32(cpu, 3),
                hle_arg_u32(cpu, 4), cpu->lr);
}

static u32 movie_plane_hash(CPUState* cpu, u32 guest_data, u32 bytes) {
    u32 hash_bytes = bytes;
    return guest_hash(cpu, guest_data, hash_bytes, &hash_bytes);
}

static void log_thp_simple_control(CPUState* cpu, const char* tag,
                                   unsigned count) {
    const u32 base = THP_SIMPLE_CONTROL;
    const u32 y = mem_read32(cpu, base + 0x15Cu);
    const u32 u = mem_read32(cpu, base + 0x160u);
    const u32 v = mem_read32(cpu, base + 0x164u);
    const u32 next_decode = mem_read32(cpu, base + 0x7Cu);
    const u32 read_idx = mem_read32(cpu, base + 0x80u);
    const u32 rb_index = next_decode < 16u ? next_decode : 0u;
    const u32 rb = base + 0x9Cu + rb_index * 12u;
    const u32 rb_ptr = mem_read32(cpu, rb + 0u);
    const u32 rb_frame = mem_read32(cpu, rb + 4u);
    const u32 rb_valid = mem_read32(cpu, rb + 8u);
    fprintf(stderr,
            "[movie] %s #%u ret=%d hid2=0x%08X open=%u playing=%u "
            "audio=%u loop=%u audioExist=%u nextDecode=%u readIdx=%u "
            "nextSize=%u frameCount=%u texFrame=%d rb[%u]={ptr=0x%08X "
            "frame=%u valid=%u} y=0x%08X:%08X u=0x%08X:%08X "
            "v=0x%08X:%08X\n",
            tag, count, (s32)cpu->gpr[3], cpu->hid2,
            mem_read32(cpu, base + 0x68u),
            mem_read8(cpu, base + 0x6Cu), mem_read8(cpu, base + 0x6Du),
            mem_read8(cpu, base + 0x6Eu), mem_read8(cpu, base + 0x6Fu),
            next_decode, read_idx, mem_read32(cpu, base + 0x84u),
            mem_read32(cpu, base + 0x88u),
            (s32)mem_read32(cpu, base + 0x168u), rb_index, rb_ptr, rb_frame,
            rb_valid, y, movie_plane_hash(cpu, y, 512u * 416u),
            u, movie_plane_hash(cpu, u, 256u * 208u),
            v, movie_plane_hash(cpu, v, 256u * 208u));
}

static void notify_THPVideoDecodeReturn(CPUState* cpu) {
    static unsigned count = 0;
    if (!g_movie_log)
        return;
    ++count;
    if ((s32)cpu->gpr[3] != 0 || count <= 120u || (count % 60u) == 0u)
        log_thp_simple_control(cpu, "THPVideoDecodeReturn", count);
}

static void notify_THPSimpleDecodeReturn(CPUState* cpu) {
    static unsigned count = 0;
    if (!g_movie_log)
        return;
    ++count;
    const s32 ret = (s32)cpu->gpr[3];
    const bool unusual = ret != 0 && ret != 3;
    if (unusual || count <= 120u || (count % 60u) == 0u)
        log_thp_simple_control(cpu, "THPSimpleDecodeReturn", count);
}

static void notify_LCEnable(CPUState* cpu) {
    if (g_movie_log)
        fprintf(stderr, "[movie] LCEnable entry hid2=0x%08X lr=0x%08X\n",
                cpu->hid2, cpu->lr);
}

static void notify_LCDisable(CPUState* cpu) {
    if (g_movie_log)
        fprintf(stderr, "[movie] LCDisable entry hid2=0x%08X lr=0x%08X\n",
                cpu->hid2, cpu->lr);
}


static const HleAddrEntry kNotify[] = {
    { 0u, notify_OSSleepThread,  "OSSleepThread" },
    { 0u, notify_GXSetDrawSync,  "GXSetDrawSync" },
    { 0u, notify_GXSetDrawDone,  "GXSetDrawDone" },
    { 0u, notify_GXEnableBreakPt, "GXEnableBreakPt" },
    { 0u, notify_PPCMtwpar,       "PPCMtwpar" },
    { 0u, notify_DSPSendMailToDSP, "DSPSendMailToDSP" },
    // B2.1: full certificate-demanded MusyX API surface (notify-only counters).
    { 0u, notify_audio_api, "sndInit" },
    { 0u, notify_audio_api, "sndQuit" },
    { 0u, notify_audio_api, "sndIsInstalled" },
    { 0u, notify_audio_api, "sndSetHooks" },
    { 0u, notify_audio_api, "sndFXStartParaInfo" },
    { 0u, notify_audio_api, "sndFXKeyOff" },
    { 0u, notify_audio_api, "sndFXCheck" },
    { 0u, notify_audio_api, "sndFXCtrl" },
    { 0u, notify_audio_api, "sndFXCtrl14" },
    { 0u, notify_audio_api, "sndFXAssignVolGroup2FXId" },
    { 0u, notify_audio_api, "sndVolume" },
    { 0u, notify_audio_api, "sndSilence" },
    { 0u, notify_audio_api, "sndOutputMode" },
    { 0u, notify_audio_api, "sndSetAuxProcessingCallbacks" },
    { 0u, notify_audio_api, "sndStreamActivate" },
    { 0u, notify_audio_api, "sndStreamDeactivate" },
    { 0u, notify_audio_api, "sndStreamAllocEx" },
    { 0u, notify_audio_api, "sndStreamFree" },
    { 0u, notify_audio_api, "sndStreamMixParameterEx" },
    { 0u, notify_audio_api, "sndStreamARAMUpdate" },
    { 0u, notify_audio_api, "sndStreamLPFParameter" },
    { 0u, notify_audio_api, "sndStreamADPCMParameter" },
    { 0u, notify_audio_api, "sndStreamFrq" },
    { 0u, notify_audio_api, "sndPushGroup" },
    { 0u, notify_audio_api, "sndPopGroup" },
    { 0u, notify_audio_api, "sndSeqPlayEx" },
    { 0u, notify_audio_api, "sndStackSetCurrent" },
    { 0u, notify_audio_api, "sndStackGetSize" },
    { 0u, notify_audio_api, "sndStackAdd" },
    { 0u, notify_audio_api, "sndStackGetARAMAddressRange" },
    { 0u, notify_audio_api, "sndStackGetAvailableSampleMemory" },
    { 0u, notify_audio_api, "sndSetSampleDataUploadCallback" },
    { 0u, notify_audio_api, "sndAddEmitter2StudioPara" },
    { 0u, notify_audio_api, "sndUpdateEmitter" },
    { 0u, notify_audio_api, "sndRemoveEmitter" },
    { 0u, notify_audio_api, "sndCheckEmitter" },
    { 0u, notify_audio_api, "sndEmitterVoiceID" },
    { 0u, notify_audio_api, "sndAddListenerEx" },
    { 0u, notify_audio_api, "sndUpdateListener" },
    { 0u, notify_audio_api, "sndRemoveListener" },
    { 0u, notify_audio_api, "sndPitchUpOne" },
    { 0u, notify_audio_api, "sndGetPitch" },
    { 0u, notify_audio_api, "sndSin" },
    { 0u, notify_audio_api, "sndAuxCallbackPrepareReverbSTD" },
    { 0u, notify_audio_api, "sndAuxCallbackUpdateSettingsReverbSTD" },
    { 0u, notify_audio_api, "sndAuxCallbackShutdownReverbSTD" },
    { 0u, notify_audio_api, "sndAuxCallbackPrepareReverbHI" },
    { 0u, notify_audio_api, "sndAuxCallbackUpdateSettingsReverbHI" },
    { 0u, notify_audio_api, "sndAuxCallbackShutdownReverbHI" },
    { 0u, notify_audio_api, "sndAuxCallbackPrepareDelay" },
    { 0u, notify_audio_api, "sndAuxCallbackUpdateSettingsDelay" },
    { 0u, notify_audio_api, "sndAuxCallbackShutdownDelay" },
    { 0u, notify_audio_api, "sndAuxCallbackPrepareChorus" },
    { 0u, notify_audio_api, "sndAuxCallbackUpdateSettingsChorus" },
    { 0u, notify_audio_api, "sndAuxCallbackShutdownChorus" },
    { 0u, notify_OSResetSystem,    "OSResetSystem" },
    { 0u, notify_LCEnable,          "LCEnable" },
    { 0u, notify_LCDisable,         "LCDisable" },
#ifdef ED_AURORA
    { 0u, notify_GXCopyDisp,      "GXCopyDisp" },
    { 0u, notify_GXCopyTex,       "GXCopyTex" },
    { 0u, notify_GXLoadTexObj,    "GXLoadTexObj" },
    { 0u, notify_GXLoadTlut,      "GXLoadTlut" },
    { 0u, notify_GXLoadPosMtxImm, "GXLoadPosMtxImm" },
    { 0u, notify_VIWaitForRetrace,"VIWaitForRetrace" },
    { 0u, notify_VIConfigure,     "VIConfigure" },
    { 0u, notify_VIFlush,         "VIFlush" },
    { 0u, notify_VISetNextFrameBuffer, "VISetNextFrameBuffer" },
    { 0u, notify_VISetBlack,      "VISetBlack" },
#endif
};

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------
// Lowest address holding loaded code. A call below this is a branch through an
// uninitialized/optional function pointer (e.g. a NULL callback hook).
#define HLE_CODE_BASE 0x80003000u
#define HLE_CODE_LIMIT 0x80240000u  // past the end of text in GEDE01 and GEDP01
#define HLE_DISPATCH_COUNT ((HLE_CODE_LIMIT - HLE_CODE_BASE) / 4u)

static HleDispatchEntry g_hle_dispatch[HLE_DISPATCH_COUNT];

// Table entries name their function; the address comes from the symbol table
// built from the user's DOL (tools/symbols.py), so one table serves every build.
static u32 hle_entry_address(u32 address, const char* name) {
    return address != 0u ? address : sdk_symbol_address(name);
}

static HleDispatchEntry* hle_dispatch_entry(u32 address) {
    if (address < HLE_CODE_BASE || address >= HLE_CODE_LIMIT ||
        (address & 3u) != 0u)
        return NULL;
    return &g_hle_dispatch[(address - HLE_CODE_BASE) / 4u];
}

static void initialize_hle_dispatch(void) {
    memset(g_hle_dispatch, 0, sizeof g_hle_dispatch);
    for (size_t i = 0; i < sizeof kTrace / sizeof kTrace[0]; i++)
        kTrace[i].address = sdk_symbol_address(kTrace[i].name);
    for (size_t i = 0; i < sizeof g_audio_api / sizeof g_audio_api[0]; i++)
        g_audio_api[i].address = sdk_symbol_address(g_audio_api[i].name);
#ifdef ED_AURORA
    g_gx_dirty_state_helper = sdk_symbol_address("__GXSetDirtyState");
    g_gx_flush_prim_helper = sdk_symbol_address("__GXSendFlushPrim");
#endif

    for (size_t i = 0; i < sizeof kHandlers / sizeof kHandlers[0]; i++) {
        HleDispatchEntry* entry =
            hle_dispatch_entry(sdk_symbol_address(kHandlers[i].name));
        if (entry != NULL)
            entry->intercept = kHandlers[i].fn;
    }
    // ED_GX_HLE=1 keeps the Strikers host's GX shortcuts (GXSetArray, GXBegin,
    // GXCallDisplayList), which feed the live Aurora gx layer. gxcore, the
    // default renderer, decodes the game's own FIFO stream and resolves arrays
    // and display lists from guest memory, so by default they are left out.
    const char* gx_hle = getenv("ED_GX_HLE");
    const bool use_gx_hle = gx_hle != NULL && gx_hle[0] == '1';
    for (size_t i = 0; i < sizeof kAddrHandlers / sizeof kAddrHandlers[0]; i++) {
        if (!use_gx_hle && (strcmp(kAddrHandlers[i].name, "GXSetArray") == 0 ||
                            strcmp(kAddrHandlers[i].name, "GXBegin") == 0 ||
                            strcmp(kAddrHandlers[i].name, "GXCallDisplayList") == 0))
            continue;
        HleDispatchEntry* entry =
            hle_dispatch_entry(hle_entry_address(kAddrHandlers[i].address, kAddrHandlers[i].name));
        if (entry != NULL)
            entry->intercept = kAddrHandlers[i].fn;
    }
    for (size_t i = 0; i < sizeof kNotify / sizeof kNotify[0]; i++) {
        // The texture and TLUT bindings feed only the live Aurora gx layer
        // (emit_gx_resource_metadata, from the GX shortcuts above). gxcore reads
        // textures from the FIFO stream itself, so without ED_GX_HLE these hooks
        // would only hash every loaded texture on the game thread (and run the
        // Strikers host's THP movie-plane check, which reads a G4QE01 address).
        if (!use_gx_hle && (strcmp(kNotify[i].name, "GXLoadTexObj") == 0 ||
                            strcmp(kNotify[i].name, "GXLoadTlut") == 0))
            continue;
        HleDispatchEntry* entry =
            hle_dispatch_entry(hle_entry_address(kNotify[i].address, kNotify[i].name));
        if (entry != NULL)
            entry->notify = kNotify[i].fn;
    }
}

#ifdef ED_AURORA
extern CPUState dolrecomp_cpu;  // main.c
static void sync_widescreen_option(CPUState* cpu);
static bool continue_book_reload(CPUState* cpu);

// Once a game frame (VIFlush): the frames per second in the window title,
// refreshed each second (ED_NO_FPS=1 leaves the title alone), the game's
// widescreen option, and the in-game menu.
void hle_frame_boundary(void) {
    report_frame();  // the hang watchdog's sign of life
    // Wherever fast-forward is offered (a movie, or a scene in the black bars,
    // the Tome's chapter pages among them) the picture is shown as video is:
    // its white at video's white, with no HDR highlights and no glow.
    const bool as_video = g_movie_file != 0u || g_cutscene_now;
    aurora_hdr_set_movie(as_video);
    {
        static int was = -1;
        if ((int)as_video != was && getenv("ED_MOVIE_LOG") != NULL)
            fprintf(stderr, "[movie] shown as video: %s (movie file 0x%08X) at frame %llu\n", as_video ? "yes" : "no",
                    g_movie_file, (unsigned long long)(dolrecomp_cpu.timebase / 675000ull));
        was = as_video;
    }
    static int fps_env = -1;
    static unsigned frames;
    static struct timespec mark;
    static bool shown;
    if (fps_env < 0)
        fps_env = getenv("ED_NO_FPS") == NULL;
    const bool fps_on = fps_env && g_settings.fps_counter;
    if (!fps_on && shown) {
        VISetWindowTitle("Eternal Darkness");
        shown = false;
    }
    if (fps_on) {
        shown = true;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        frames++;
        if (mark.tv_sec == 0) {
            mark = now;
            frames = 0;
        } else {
            const double dt = (double)(now.tv_sec - mark.tv_sec) +
                              (double)(now.tv_nsec - mark.tv_nsec) * 1e-9;
            if (dt >= 1.0) {
                char title[64];
                snprintf(title, sizeof title, "Eternal Darkness \u2014 %.0f fps",
                         (double)frames / dt);
                VISetWindowTitle(title);
                mark = now;
                frames = 0;
            }
        }
    }
    sync_widescreen_option(&dolrecomp_cpu);
    // Esc / the controller's Back button opens the in-game menu here, at
    // a frame boundary, with the frame just drawn behind it.
    frontend_frame();
}
#endif

static bool hle_dispatch(CPUState* cpu, u32 address) {
    if (address == HLE_CALLBACK_RETURN && g_irq_callback.stage != 0u) {
        continue_irq_callback(cpu);
        return true;
    }
#ifdef ED_AURORA
    if (address == HLE_DISPLAY_LIST_RETURN && g_display_list_call.active) {
        continue_GXCallDisplayList(cpu);
        return true;
    }
    if (address == HLE_GX_BEGIN_RETURN && g_gx_begin.active) {
        continue_GXBegin(cpu);
        return true;
    }
    if (address == HLE_BOOK_RETURN && continue_book_reload(cpu))
        return true;
#endif

    // Call through a NULL (or near-NULL) function pointer. GameCube SDK code
    // calls optional callback hooks (thread-switch callbacks, etc.) that default
    // to NULL; the recompiled `blrl` already saved the return address in lr, so
    // model the absent callback as a no-op and return to the caller instead of
    // halting. Loud + counted so genuine wild branches stay visible.
    if (address < HLE_CODE_BASE) {
        // __OSInitMemoryProtection calls Config24MB (Config48MB on a 48 MB
        // devkit) through its physical address with translation off, to set
        // the BATs. There is no MMU here: skip it, and say so by name.
        if (address != 0u) {
            const u32 cached = address | GC_RAM_BASE;
            const char* config = cached == sdk_symbol_address("Config24MB")   ? "Config24MB"
                                 : cached == sdk_symbol_address("Config48MB") ? "Config48MB"
                                                                              : NULL;
            if (config != NULL) {
                fprintf(stderr, "[hle] %s (real-mode call) skipped\n", config);
                hle_return(cpu);
                return true;
            }
        }
        static unsigned long null_calls = 0;
        if (cpu->lr >= HLE_CODE_BASE) {
            if (g_hle_log || null_calls < 8)
                fprintf(stderr,
                        "[hle] null-pointer call to 0x%08X from lr=0x%08X "
                        "(treating as no-op callback, #%lu)\n",
                        address, cpu->lr, ++null_calls);
            else
                ++null_calls;
            hle_return(cpu);
            return true;
        }
        return false;  // lr also bad -> let the runtime stop and report
    }

    // ED_TRACE_FN=name[,name...]: log each call of those functions with its
    // caller and first arguments, without the full ED_HLE_LOG firehose.
    if (g_trace_fn_count != 0u) {
        for (u32 i = 0; i < g_trace_fn_count; i++)
            if (g_trace_fn[i] == address)
            {
                char name[16];
                const char* sym = sdk_symbol_name(address);
                if (sym == NULL) {
                    snprintf(name, sizeof name, "0x%08X", address);
                    sym = name;
                }
                fprintf(stderr, "[fn] %s lr=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X "
                        "f1=%g f2=%g f3=%g msr.fp=%u",
                        sym, cpu->lr, cpu->gpr[3],
                        cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], cpu->fpr[1],
                        cpu->fpr[2], cpu->fpr[3], (cpu->msr >> 13) & 1u);
                // ED_TRACE_R3=off,off..: also print the words at r3+off (hex
                // and as float), for reading fields of the object passed in r3.
                const char* offs = getenv("ED_TRACE_R3");
                for (const char* o = offs; o != NULL && *o != '\0';) {
                    char* end;
                    u32 off = (u32)strtoul(o, &end, 0);
                    u32 ea = cpu->gpr[3] + off;
                    if (ea >= 0x80000000u && ea < 0x81800000u) {
                        u32 w = mem_read32(cpu, ea);
                        float f;
                        memcpy(&f, &w, 4);
                        fprintf(stderr, " [%u]=0x%08X(%g)", off, w, f);
                    }
                    o = *end == ',' ? end + 1 : end;
                    if (end == o && *end != ',') break;
                }
                fputc('\n', stderr);
            }
    }
    // ED_DL_CHECK=1: at each GXCallDisplayList, summarise the list's bytes
    // (non-zero count, draw-opcode count, FNV hash, first bytes).
    {
        static int dl_check = -1;
        static u32 call_dl;
        if (dl_check < 0) {
            dl_check = getenv("ED_DL_CHECK") != NULL;
            call_dl = sdk_symbol_address("GXCallDisplayList");
        }
        if (dl_check && address == call_dl) {
            const u32 base = cpu->gpr[3], size = cpu->gpr[4];
            u32 nonzero = 0, draws = 0;
            u64 h = 1469598103934665603ull;
            u8 head[12] = {0};
            for (u32 i = 0; i < size && i < 0x100000u; i++) {
                const u8 b = mem_read8(cpu, base + i);
                if (i < sizeof head) head[i] = b;
                nonzero += b != 0u;
                h = (h ^ b) * 1099511628211ull;
            }
            // Walk the command stream from the start while it parses simply.
            for (u32 i = 0; i < size;) {
                const u8 c = mem_read8(cpu, base + i);
                if (c == 0x00u) { i++; continue; }
                if (c == 0x08u) { i += 6; continue; }
                if (c == 0x10u) { u32 n = (mem_read16(cpu, base + i + 1) & 0xFu) + 1u; i += 5 + 4 * n; continue; }
                if (c == 0x61u) { i += 5; continue; }
                if ((c & 0xF8u) >= 0x20u && (c & 0xF8u) <= 0x38u) { i += 5; continue; }
                if ((c & 0xC0u) == 0x80u) { draws++; break; }
                break;
            }
            fprintf(stderr, "[dl] lr=0x%08X addr=0x%08X size=0x%X nonzero=%u first_draw=%u fnv=%016llx head=%02X%02X%02X%02X%02X%02X%02X%02X\n",
                    cpu->lr, base, size, nonzero, draws, (unsigned long long)h,
                    head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7]);
        }
    }
#ifdef ED_AURORA
    // With the GX thread the backend runs this on the main thread after the
    // frame is shown (dol_aurora_set_frame_hook).
    if (address == g_call_prof_vi && g_call_prof_vi != 0u &&
        !dol_aurora_gx_threaded())
        hle_frame_boundary();
#endif
    if (g_call_prof_fn != 0u) {
        if (address == g_call_prof_fn) {
            for (u32 i = 0; i < 64u; i++)
                if (g_call_prof[i].lr == cpu->lr || g_call_prof[i].n == 0u) {
                    g_call_prof[i].lr = cpu->lr;
                    g_call_prof[i].n++;
                    break;
                }
        } else if (address == g_call_prof_vi) {
            static u32 frame;
            fprintf(stderr, "[callprof] %u:", frame++);
            for (u32 i = 0; i < 64u && g_call_prof[i].n != 0u; i++)
                fprintf(stderr, " %08X=%u", g_call_prof[i].lr, g_call_prof[i].n);
            fputc('\n', stderr);
            memset(g_call_prof, 0, sizeof g_call_prof);
        }
    }
    HleDispatchEntry* entry = hle_dispatch_entry(address);
    if (entry == NULL)
        return false;

    if (entry->intercept != NULL) {
        if (g_hle_log) {
            const char* name = sdk_symbol_name(address);
            if (name == NULL) {
                for (size_t i = 0;
                     i < sizeof kAddrHandlers / sizeof kAddrHandlers[0]; i++)
                    if (kAddrHandlers[i].address == address) {
                        name = kAddrHandlers[i].name;
                        break;
                    }
            }
            fprintf(stderr, "[hle] %-28s 0x%08X -> host\n",
                    name != NULL ? name : "(unnamed)", address);
        }
        g_hle_tail_call = false;
        g_hle_passthrough = false;
        entry->intercept(cpu);
        if (!g_hle_passthrough) {
            if (!g_hle_tail_call)
                hle_return(cpu);
            return true;
        }
    }

    // Observe-only hooks: drive host state, then fall through so the recompiled
    // function still runs.
    if (entry->notify != NULL)
        entry->notify(cpu);

    if (g_hle_log) {
        const char* tn = trace_name(address);
        if (tn != NULL)
            fprintf(stderr, "[trace] %-22s lr=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X\n",
                    tn, cpu->lr, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
        const char* name = sdk_symbol_name(address);
        if (name != NULL)
            fprintf(stderr, "[hle] %-28s 0x%08X (recompiled)\n", name,
                    address);
    }
    return false;
}

static DolMemoryCard* open_card(const char* path, const char* slot) {
    DolMemoryCardConfig config;
    memset(&config, 0, sizeof config);
    config.path = path;
    config.size_mbits = 4;
    config.encoding = 0;
    memcpy(config.game_code, ED_GAME_ID, 4);
    memcpy(config.company, ED_GAME_ID + 4, 2);
    DolMemoryCard* card = dol_card_open(&config);
    if (card == NULL)
        return NULL;

    u16 size_mbits = 0;
    u32 sector_size = 0;
    if (dol_card_probe(card, &size_mbits, &sector_size) != DOL_CARD_RESULT_READY) {
        dol_card_close(card);
        return NULL;
    }
    fprintf(stderr,
            "[card] slot %s: %s (%u Mbit, %u-byte sectors, serial %016llX)\n", slot,
            path != NULL && path[0] != '\0' ? path : "(memory)",
            size_mbits, sector_size,
            (unsigned long long)dol_card_serial(card));
    return card;
}

bool hle_card_open(const char* path) {
    hle_card_close();
    g_memory_card = open_card(path, "A");
    return g_memory_card != NULL;
}

bool hle_card_open_b(const char* path) {
    dol_card_close(g_memory_card_b);
    g_memory_card_b = open_card(path, "B");
    return g_memory_card_b != NULL;
}

void hle_card_close(void) {
    dol_card_close(g_memory_card);
    g_memory_card = NULL;
    dol_card_close(g_memory_card_b);
    g_memory_card_b = NULL;
    g_callback_read = 0;
    g_callback_count = 0;
    g_callback_active = false;
    memset(&g_callback_context, 0, sizeof g_callback_context);
}

// Block chaining (DolRecomp cpu.h): generated code stays inside its chunk across
// loops, calls and returns unless the target is in this table. Every address
// hle_dispatch acts on is a stop: intercepts, notify hooks, VIFlush (the frame
// boundary), and the debug hooks (ED_TRACE_FN, ED_CALL_PROFILE, ED_DL_CHECK).
// ED_NO_CHAIN=1, or the full ED_HLE_LOG trace, sends every branch through
// hle_dispatch as before.
static u8 g_chain_stop[HLE_DISPATCH_COUNT];
const u8* dolrecomp_chain_stop;  // read by the generated code (generated.h)
u32 dolrecomp_chain_stop_base;
u32 dolrecomp_chain_stop_count;
u32 dolrecomp_chain_budget;  // shared by nested chunk calls (generated.h)
u32 dolrecomp_call_depth;
// The same table as one byte per word of MEM1, nonzero where a branch may
// chain, for chunks built with DOLRECOMP_STATIC_CPU (a constant target is one
// byte test). Only the HLE code range is ever written; the rest stays zero.
#define CHAIN_TABLE_SIZE 0x600000u  // generated.h DOLRECOMP_CHAIN_TABLE_SIZE
u8 dolrecomp_chain_table[CHAIN_TABLE_SIZE];

// Chain stops are read once, by publish_codegen_options (which also fills
// dolrecomp_chain_table): an intercept, notify or debug hook installed after
// it must call it again, or chunks keep chaining past the new hook.
static void chain_stop_at(u32 address) {
    if (address >= HLE_CODE_BASE && address < HLE_CODE_LIMIT)
        g_chain_stop[(address - HLE_CODE_BASE) / 4u] = 1u;
}

// Fast RAM access in the generated code (generated.h): bit 0 loads, bit 1
// stores, bit 2 write-gather pipe stores (mmio.c dolrecomp_wgp_write).
// ED_NO_FASTMEM=1 sends every access through mem_read / mem_write;
// ED_STORE_WATCH keeps RAM stores there so the watch sees them.
u8 dolrecomp_fast_ram;

static void publish_codegen_options(void) {
    dolrecomp_fast_ram = getenv("ED_NO_FASTMEM") != NULL ? 0u
                         : getenv("ED_STORE_WATCH") != NULL ? 5u : 7u;
    dolrecomp_chain_stop = NULL;
    u8* const chain_ok = &dolrecomp_chain_table[(HLE_CODE_BASE - 0x80000000u) / 4u];
    memset(chain_ok, 0, HLE_DISPATCH_COUNT);
    if (getenv("ED_NO_CHAIN") != NULL || g_hle_log)
        return;
    for (u32 i = 0; i < HLE_DISPATCH_COUNT; i++)
        g_chain_stop[i] = g_hle_dispatch[i].intercept != NULL ||
                          g_hle_dispatch[i].notify != NULL;
    chain_stop_at(g_call_prof_vi);
    chain_stop_at(g_call_prof_fn);
    chain_stop_at(sdk_symbol_address("GXCallDisplayList"));
    for (u32 i = 0; i < g_trace_fn_count; i++)
        chain_stop_at(g_trace_fn[i]);
    dolrecomp_chain_stop_base = HLE_CODE_BASE;
    dolrecomp_chain_stop_count = HLE_DISPATCH_COUNT;
    dolrecomp_chain_stop = g_chain_stop;
    for (u32 i = 0; i < HLE_DISPATCH_COUNT; i++)
        chain_ok[i] = g_chain_stop[i] == 0u;
}

// MSL's memcpy, memset and a forward byte copy sit at the start of text in this
// game and copy one byte per loop pass (lbzu/stbu: four guest instructions a
// byte, ~4 M passes a second in the cutscene that follows the "rats" quote, where
// the main thread then starves the Vorbis speech decoder). Done natively when the
// whole range is in MEM1; anywhere else, byte by byte through the bus as before.
// Found by their instructions, so either disc's DOL works.
static bool mem1_span(const CPUState* cpu, u32 address, u32 size) {
    return guest_ram_range_valid(cpu, address, size);
}

// memcpy(dst, src, n): copies backwards when src < dst, else forwards (memmove).
static void hle_msl_memcpy(CPUState* cpu) {
    const u32 dst = hle_arg_u32(cpu, 0);
    const u32 src = hle_arg_u32(cpu, 1);
    const u32 n = hle_arg_u32(cpu, 2);
    if (n != 0u) {
        if (mem1_span(cpu, dst, n) && mem1_span(cpu, src, n))
            memmove(cpu->ram + (dst - GC_RAM_BASE), cpu->ram + (src - GC_RAM_BASE), n);
        else if (src < dst)
            for (u32 i = n; i-- > 0u;)
                mem_write8(cpu, dst + i, mem_read8(cpu, src + i));
        else
            for (u32 i = 0; i < n; i++)
                mem_write8(cpu, dst + i, mem_read8(cpu, src + i));
    }
    hle_set_u32(cpu, dst);
}

// The forward-only copy: a byte loop, so an overlapping dst inside the source
// repeats the leading bytes; keep that.
static void hle_msl_copy_forward(CPUState* cpu) {
    const u32 dst = hle_arg_u32(cpu, 0);
    const u32 src = hle_arg_u32(cpu, 1);
    const u32 n = hle_arg_u32(cpu, 2);
    if (n != 0u) {
        if (mem1_span(cpu, dst, n) && mem1_span(cpu, src, n) &&
            (dst <= src || dst - src >= n))
            memmove(cpu->ram + (dst - GC_RAM_BASE), cpu->ram + (src - GC_RAM_BASE), n);
        else
            for (u32 i = 0; i < n; i++)
                mem_write8(cpu, dst + i, mem_read8(cpu, src + i));
    }
}

// memset(dst, c, n) (the wrapper around __fill_mem): returns dst.
static void hle_msl_memset(CPUState* cpu) {
    const u32 dst = hle_arg_u32(cpu, 0);
    const u8 c = (u8)hle_arg_u32(cpu, 1);
    const u32 n = hle_arg_u32(cpu, 2);
    if (n != 0u) {
        if (mem1_span(cpu, dst, n))
            memset(cpu->ram + (dst - GC_RAM_BASE), c, n);
        else
            for (u32 i = 0; i < n; i++)
                mem_write8(cpu, dst + i, c);
    }
    hle_set_u32(cpu, dst);
}

static bool code_matches(CPUState* cpu, u32 address, const u32* words, size_t count) {
    for (size_t i = 0; i < count; i++)
        if (mem_read32(cpu, address + (u32)i * 4u) != words[i])
            return false;
    return true;
}

static void install_msl_memory_hle(CPUState* cpu) {
    if (getenv("ED_NO_MEM_HLE") != NULL)
        return;
    static const u32 kCopyForward[] = {0x3884FFFFu, 0x38C3FFFFu, 0x38A50001u, 0x4800000Cu,
                                       0x8C040001u, 0x9C060001u, 0x34A5FFFFu, 0x4082FFF4u,
                                       0x4E800020u};
    static const u32 kMemcpyHead[] = {0x7C041840u, 0x41800028u};
    static const u32 kMemcpyTail[] = {0x7C842A14u, 0x7CC32A14u, 0x38A50001u, 0x4800000Cu,
                                      0x8C04FFFFu, 0x9C06FFFFu, 0x34A5FFFFu, 0x4082FFF4u,
                                      0x4E800020u};
    static const u32 kMemsetWrapper[] = {0x9421FFF0u, 0x7C0802A6u, 0x90010014u, 0x93E1000Cu,
                                         0x7C7F1B78u, 0x4800001Du};
    static const u32 kFillMemHead[] = {0x28050020u, 0x5484063Eu, 0x38C3FFFFu};
    u32 found_memcpy = 0, found_memset = 0, found_forward = 0;
    // The first text section (to 0x80005600 on both discs): the USA's memcpy
    // is at 0x80005278, the PAL's at 0x800031EC.
    for (u32 a = HLE_CODE_BASE; a < HLE_CODE_BASE + 0x2600u; a += 4u) {
        if (!found_memcpy && code_matches(cpu, a, kMemcpyHead, 2) &&
            code_matches(cpu, a + 8u, kCopyForward, 9) &&
            code_matches(cpu, a + 0x2Cu, kMemcpyTail, 9))
            found_memcpy = a;
        else if (!found_memset && code_matches(cpu, a, kMemsetWrapper, 6) &&
                 code_matches(cpu, a + 0x30u, kFillMemHead, 3))
            found_memset = a;
        else if (!found_forward && mem_read32(cpu, a - 4u) == 0x4E800020u &&
                 code_matches(cpu, a, kCopyForward, 9) &&
                 (found_memcpy == 0u || a != found_memcpy + 8u))
            found_forward = a;
    }
    struct { u32 address; HleHandler fn; } found[] = {
        {found_memcpy, hle_msl_memcpy},
        {found_memset, hle_msl_memset},
        {found_forward, hle_msl_copy_forward},
    };
    for (size_t i = 0; i < sizeof found / sizeof found[0]; i++) {
        HleDispatchEntry* entry = hle_dispatch_entry(found[i].address);
        if (found[i].address != 0u && entry != NULL && entry->intercept == NULL)
            entry->intercept = found[i].fn;
    }
    fprintf(stderr, "[hle] native memcpy 0x%08X memset 0x%08X forward copy 0x%08X\n",
            found_memcpy, found_memset, found_forward);
}

// --- The other discs ----------------------------------------------------------
// The host's features name the game's code and data at PAL (GEDP01) addresses.
// The USA (GEDE01), Japanese (GEDJ01) and Korean (GEDW01) discs have the same
// code elsewhere: each address is listed with theirs, found by the function
// that holds it (the decomp's map, placed on each disc by tools/symbols.py)
// and the same instructions round it, checked word for word, or the data by
// its content, the small-data variables by the instructions that use them;
// where an instruction a check expects differs (a small-data offset, a call's
// distance) the disc's word is listed too. On any other disc nothing is
// known: ed_at gives 0, so each feature's own checks fail and it stays off.
typedef struct {
    u32 pal, usa, jpn, kor;
} EdDisc;

static const EdDisc kDiscAddresses[] = {
    {0x80018728u, 0x8001D91Cu, 0x80018664u, 0x8001865Cu},
    {0x80018734u, 0x8001D928u, 0x80018670u, 0x80018668u},
    {0x80018738u, 0x8001D92Cu, 0x80018674u, 0x8001866Cu},
    {0x80018808u, 0x8001D9FCu, 0x80018744u, 0x8001873Cu},
    {0x8001880Cu, 0x8001DA00u, 0x80018748u, 0x80018740u},
    {0x80028314u, 0x8002B668u, 0x80027D38u, 0x80027C3Cu},
    {0x80028318u, 0x8002B66Cu, 0x80027D3Cu, 0x80027C40u},
    {0x80028320u, 0x8002B674u, 0x80027D44u, 0x80027C48u},
    {0x8003121Cu, 0x80034708u, 0x80030C40u, 0x80030B44u},
    {0x800354F8u, 0x800389E0u, 0x80034F38u, 0x80034E3Cu},
    {0x80040E94u, 0x80043F44u, 0x800407E0u, 0x800406E4u},
    {0x80041868u, 0x80044918u, 0x800411B4u, 0x800410B8u},
    {0x800418CCu, 0x8004497Cu, 0x80041218u, 0x8004111Cu},
    {0x800623B0u, 0x8006534Cu, 0x80061D5Cu, 0x80061C68u},
    {0x80062E34u, 0x80065DD0u, 0x800627E0u, 0x800626ECu},
    {0x80062E38u, 0x80065DD4u, 0x800627E4u, 0x800626F0u},
    {0x80068EA8u, 0x8006BE44u, 0x80068854u, 0x80068760u},
    {0x800697C0u, 0x8006C75Cu, 0x8006916Cu, 0x80069078u},
    {0x800697ECu, 0x8006C788u, 0x80069198u, 0x800690A4u},
    {0x80069844u, 0x8006C7E0u, 0x800691F0u, 0x800690FCu},
    {0x8006A4A8u, 0x8006D444u, 0x80069E54u, 0x80069D60u},
    {0x8006DB70u, 0x80070AD8u, 0x8006D4FCu, 0x8006D408u},
    {0x8006DB80u, 0x80070AE8u, 0x8006D50Cu, 0x8006D418u},
    {0x800ABEB4u, 0x800AE844u, 0x800AB494u, 0x800AB3A4u},
    {0x800ABEB8u, 0x800AE848u, 0x800AB498u, 0x800AB3A8u},
    {0x800E5A14u, 0x800E7950u, 0x800E4DF8u, 0x800E4D08u},
    {0x80111078u, 0x80118AC4u, 0x801116A4u, 0x801115F0u},
    {0x80111234u, 0x80118C78u, 0x80111860u, 0x801117ACu},
    {0x80112D98u, 0x8011A79Cu, 0x801133C4u, 0x80113310u},
    {0x80116470u, 0x00000000u, 0x801169E0u, 0x8011692Cu},
    {0x80116CE8u, 0x8011DC24u, 0x80117258u, 0x801171A0u},
    {0x801188D0u, 0x8011F770u, 0x80118E40u, 0x80118D88u},
    {0x8011CA04u, 0x801237F0u, 0x8011CF60u, 0x8011CEA8u},
    {0x80123F70u, 0x8012AB2Cu, 0x801244C0u, 0x80124408u},
    {0x8012A89Cu, 0x80131458u, 0x8012ADECu, 0x8012AD34u},
    {0x80130684u, 0x80137178u, 0x80130CA8u, 0x80130BF0u},
    {0x801388CCu, 0x8013F3C0u, 0x80138EF0u, 0x80138E34u},
    {0x80150814u, 0x801578ACu, 0x80150E38u, 0x8014FBBCu},
    {0x80150818u, 0x801578B0u, 0x80150E3Cu, 0x8014FBC0u},
    {0x80150820u, 0x801578B8u, 0x80150E44u, 0x8014FBC8u},
    {0x80150990u, 0x80157A28u, 0x80150FB4u, 0x8014FD38u},
    {0x80164F30u, 0x8016C0A0u, 0x80165554u, 0x801642D8u},
    {0x80164F34u, 0x8016C0A4u, 0x80165558u, 0x801642DCu},
    {0x80165174u, 0x8016C38Cu, 0x80165798u, 0x8016451Cu},
    {0x80165178u, 0x8016C390u, 0x8016579Cu, 0x80164520u},
    {0x801A294Cu, 0x801AE6B0u, 0x801A2EFCu, 0x80218090u},
    {0x801A4884u, 0x801B05E8u, 0x801A4E34u, 0x80219FC8u},
    {0x801C54C0u, 0x801D1318u, 0x801C5A70u, 0x8019F94Cu},
    {0x801C7A98u, 0x801D38E8u, 0x801C8048u, 0x801A1F24u},
    {0x801D41D8u, 0x801DFFD0u, 0x801D4788u, 0x801AE664u},
    {0x801DCB58u, 0x801E8328u, 0x801DD51Cu, 0x801B73C0u},
    {0x801E4C1Cu, 0x801F0430u, 0x801E5580u, 0x801BF454u},
    {0x801E54BCu, 0x801F0CB0u, 0x801E5DD8u, 0x801BFCD4u},
    {0x801E58C8u, 0x801F10BCu, 0x801E61E4u, 0x801C00E0u},
    {0x801E58FCu, 0x801F10F0u, 0x801E6218u, 0x801C0114u},
    {0x801E9920u, 0x801F50ECu, 0x801EA1B8u, 0x801C40FCu},
    {0x801ECCE0u, 0x801F8598u, 0x801ED5C4u, 0x801C7460u},
    {0x801F2D84u, 0x801FE63Cu, 0x801F3668u, 0x801CD504u},
    {0x801F2D8Cu, 0x801FE644u, 0x801F3670u, 0x801CD50Cu},
    {0x801F2D98u, 0x801FE650u, 0x801F367Cu, 0x801CD518u},
    {0x801F2DB0u, 0x801FE668u, 0x801F3694u, 0x801CD530u},
    {0x801F5D18u, 0x802015A4u, 0x801F65FCu, 0x801D0494u},
    {0x801F6310u, 0x80201B9Cu, 0x801F6BF4u, 0x801D0A8Cu},
    {0x801F6344u, 0x80201BD0u, 0x801F6C28u, 0x801D0AC0u},
    {0x801F64C8u, 0x80201D54u, 0x801F6DACu, 0x801D0C44u},
    {0x801F64FCu, 0x80201D88u, 0x801F6DE0u, 0x801D0C78u},
    {0x801F8FD8u, 0x80204844u, 0x801F98BCu, 0x801D3754u},
    {0x80238810u, 0x80238908u, 0x80239130u, 0x80238570u},
    {0x8024DFC8u, 0x8024A2B8u, 0x8024A7E8u, 0x80249388u},
    {0x805DB410u, 0x8060B430u, 0x805C8970u, 0x805EEAD0u},
    {0x8060546Cu, 0x8063F00Cu, 0x805F568Cu, 0x805D37ACu},
    {0x8061F358u, 0x8064CB30u, 0x8060F4F8u, 0x8060E058u},
    {0x8061F35Cu, 0x8064CB34u, 0x8060F4FCu, 0x8060E05Cu},
    {0x8061F364u, 0x8064CB3Cu, 0x8060F504u, 0x8060E064u},
    {0x8061F36Cu, 0x8064CB44u, 0x8060F50Cu, 0x8060E06Cu},
    {0x8061F370u, 0x8064CB48u, 0x8060F510u, 0x8060E070u},
    {0x8061F37Cu, 0x8064CB54u, 0x8060F51Cu, 0x8060E07Cu},
    {0x8061F394u, 0x8064CB6Cu, 0x8060F534u, 0x8060E094u},
    {0x8061F3B4u, 0x8064CB8Cu, 0x8060F550u, 0x8060E0B0u},
    {0x8061F3D0u, 0x8064CBA8u, 0x8060F56Cu, 0x8060E0CCu},
    {0x8061F3D4u, 0x8064CBACu, 0x8060F570u, 0x8060E0D0u},
    {0x8061F3D8u, 0x8064CBB0u, 0x8060F574u, 0x8060E0D4u},
    {0x8061F3DCu, 0x8064CBB4u, 0x8060F578u, 0x8060E0D8u},
};

// The words the checks expect that differ (0: the PAL word), by PAL address.
static const EdDisc kDiscWords[] = {
    {0x80018734u, 0x806D9C68u, 0x806D9900u, 0x806D9900u},
    {0x80018738u, 0x808D9CA4u, 0x808D9934u, 0x808D9934u},
    {0x80018808u, 0x906D9CA4u, 0x906D9934u, 0x906D9934u},
    {0x80028314u, 0x800DA230u, 0x800D9F34u, 0x800D9F34u},
    {0x80041868u, 0x4BFEFDF1u, 0x4BFEFA8Du, 0x4BFEFA8Du},
    {0x800418CCu, 0x481BCC29u, 0x481B53E5u, 0x4818F379u},
    {0x800697ECu, 0x80CD9F54u, 0x80CD9BFCu, 0x80CD9BFCu},
    {0x80069844u, 0x800DA240u, 0x800D9F44u, 0x800D9F44u},
    {0x8006DB80u, 0x3883A2B8u, 0x3883A7E8u, 0x38839388u},
    {0x800ABEB4u, 0x48101DA5u, 0x480F99A1u, 0x4816EC25u},
    {0x80165174u, 0x4804425Du, 0x4803F69Du, 0x480B5AADu},
    {0x801F2D84u, 0x3C608064u, 0x3C60805Fu, 0x3C60805Du},
    {0x801F2D8Cu, 0x3863F00Cu, 0x3863568Cu, 0x386337ACu},
};

// The small-data variables read at r13 - offset.
static const EdDisc kDiscSmallData[] = {
    {24140u, 23380u, 24268u, 24276u},
    {24244u, 23480u, 24372u, 24380u},
    {24632u, 24000u, 24764u, 24764u},
    {25476u, 24748u, 25604u, 25604u},
    {26188u, 25436u, 26316u, 26316u},
    {26240u, 25496u, 26368u, 26368u},
    {26244u, 25500u, 26372u, 26372u},
};

static bool ed_is(const char* id) { return strcmp(ED_GAME_ID, id) == 0; }

// The column of the tables this disc reads (0 PAL, -1 none known).
static int ed_column(void) {
    static int column = -2;
    if (column == -2)
        column = ed_is("GEDP01") ? 0 : ed_is("GEDE01") ? 1 : ed_is("GEDJ01") ? 2 : ed_is("GEDW01") ? 3 : -1;
    return column;
}

static u32 ed_pick(const EdDisc* row, int column) {
    return column == 1 ? row->usa : column == 2 ? row->jpn : column == 3 ? row->kor : row->pal;
}

static const EdDisc* ed_row(const EdDisc* rows, size_t n, u32 pal) {
    for (size_t i = 0; i < n; i++)
        if (rows[i].pal == pal)
            return &rows[i];
    return NULL;
}

// This disc's address for a PAL one (0: not known here).
static u32 ed_at(u32 pal) {
    const int column = ed_column();
    if (column <= 0)
        return column == 0 ? pal : 0u;
    const EdDisc* row = ed_row(kDiscAddresses, sizeof kDiscAddresses / sizeof kDiscAddresses[0], pal);
    return row != NULL ? ed_pick(row, column) : 0u;
}

// The word a check expects at a PAL address, as this disc has it.
static u32 ed_word(u32 pal, u32 word) {
    const int column = ed_column();
    const EdDisc* row = column > 0 ? ed_row(kDiscWords, sizeof kDiscWords / sizeof kDiscWords[0], pal) : NULL;
    const u32 here = row != NULL ? ed_pick(row, column) : 0u;
    return here != 0u ? here : word;
}

// The instruction a PAL address holds there is at this disc's address (false
// when the address is not known here).
static bool ed_code_is(CPUState* cpu, u32 pal, u32 word) {
    const u32 at = ed_at(pal);
    return at != 0u && mem_read32(cpu, at) == ed_word(pal, word);
}

// A small-data variable's offset below r13, as this disc has it.
static u32 ed_sda(u32 pal_offset) {
    const int column = ed_column();
    const EdDisc* row =
        column > 0 ? ed_row(kDiscSmallData, sizeof kDiscSmallData / sizeof kDiscSmallData[0], pal_offset) : NULL;
    return row != NULL ? ed_pick(row, column) : pal_offset;
}

// The prologue's book shows a photo of Alex that the game makes by copying a
// frame to an XFB and reading it back on the CPU (fn_801F50EC in the USA
// decomp: YUYV to a texture, r3 = the XFB). Our copies reach RAM a frame or
// two late, so the photo was an older frame: the book page on the Steam Deck,
// a flash of the unfinished scene, eyes out of line with the 3D Alex. Before
// it reads, wait for that copy and write it (twice in the sequence).
static void hle_xfb_reader_notify(CPUState* cpu) {
#ifdef ED_AURORA
    dol_aurora_xfb_ram_sync(cpu->gpr[3]);
    // It converts the XFB (r3) to a whole-frame RGB565 texture (r4), 640x528
    // on PAL, which it then draws with point sampling over the screen, fading
    // it out: the end of the prologue's logo shot dropped to that blocky
    // low-res picture. Draw the copy itself, at render resolution, instead.
    dol_aurora_xfb_texture(cpu->gpr[3], cpu->gpr[4]);
#else
    (void)cpu;
#endif
    // Faded into the room after a load (the Tome photo): the camera options
    // keep the game's shot until the photo has gone.
    camera_hold_shot();
}

static void install_xfb_reader_sync(CPUState* cpu) {
    if (getenv("ED_NO_XFB_SYNC") != NULL)
        return;
    static const u32 kHead[] = {0x9421FFC0u, 0x7C0802A6u, 0x90010044u, 0xBF010020u,
                                0x7C982378u, 0x7C7B1B78u, 0x3B800000u};
    const u32 address = ed_at(0x801E9920u);
    HleDispatchEntry* entry = hle_dispatch_entry(address);
    if (entry == NULL || entry->notify != NULL || !code_matches(cpu, address, kHead, 7)) {
        fprintf(stderr, "[hle] XFB reader not found at 0x%08X: the book's photo may lag\n",
                address);
        return;
    }
    entry->notify = hle_xfb_reader_notify;
}

#ifdef ED_AURORA
// The game's own widescreen option: its camera projects at 16:9 (anamorphic,
// as for a widescreen TV) while this r13 word is 1 and at 4:3 while it is 0.
// The PAL disc's options menu flips it, in state 3 of its menu function; the
// USA disc has it only in a debug menu. The launcher's Aspect ratio drives it,
// so 16:9 is the game's wider view and never a stretched 4:3 picture: once a
// frame a value the game wrote anywhere else (boot, a save's options) goes
// back to the launcher's, and one the player chose in that menu becomes the
// launcher's. The card is never written here; the game saves what it holds.
static s32 g_widescreen_offset;        // the word's r13 offset, 0 = not found
static s32 g_options_state_offset;     // the PAL options menu's state word
// Calls of that menu in its toggle state, counted on the game thread. The sync
// runs on the main thread at each present, while the game goes on, so a call
// counts for the next three presents: the flip may land after the one that saw it.
static volatile u32 g_options_toggle_calls;
static int g_widescreen_seen = -1;     // the word as last seen or written

static bool sda_ready(const CPUState* cpu) {
    const u32 sda = cpu->gpr[13];
    return sda >= GC_RAM_BASE + 0x8000u && sda - GC_RAM_BASE <= cpu->ram_size - 0x8000u;
}

static void notify_options_menu(CPUState* cpu) {
    if (sda_ready(cpu) &&
        mem_read32(cpu, cpu->gpr[13] + (u32)g_options_state_offset) == 3u)
        g_options_toggle_calls = g_options_toggle_calls + 1u;
}

// The inventory book behind the game's menus comes in two shapes, a file per
// language for each (UBookIn?.tpl at 4:3, UWideIn?.tpl at 16:9, the same
// size). The game loads the one the word asks for into ARAM (load, given the
// language) and copies it into the menu's heap as the menu opens (copy); its
// options toggle makes both calls straight after the flip. A flip from the
// launcher only changes the word, so the book kept the other shape. Now when
// the menu opens, or draws a frame, over a book of the other shape, the game
// thread first makes the same calls (the copy only while the menu holds the
// book), then enters the menu function it was calling.
static struct {
    u32 load, copy;            // the game's two calls, 0 = not found
    u32 menu_open, menu_frame;
    s32 language_offset;       // r13 words: the language load takes,
    s32 size_offset;           // the size it answers (copy reads it),
    s32 menu_kind_offset;      // and 3 while the menu holds the book
    int loaded;                // the word as the book was last loaded, -1 unknown
    bool active;
    u32 stage;                 // 1 in load, 2 in copy; by file: 10 buffer, 11 read
    bool copy_after;
    // USA: the toggle reads the book's file itself (by_file): the buffer
    // getter, the reader (path, ARAM address, size, buffer, size), the two
    // files and where it goes; the toggle's copy returns to toggle_return.
    bool by_file;
    u32 buffer, read, wide_path, narrow_path, aram, size, toggle_return;
    u32 resume;                // the menu function, entered at the end
    HleSavedContext saved;     // its arguments and return address
} g_book = {.loaded = -1};

static int widescreen_word(CPUState* cpu) {
    return mem_read32(cpu, cpu->gpr[13] + (u32)g_widescreen_offset) != 0u;
}

static void notify_book_load(CPUState* cpu) {
    if (sda_ready(cpu))
        g_book.loaded = widescreen_word(cpu);
}

static void book_check(CPUState* cpu, u32 function, bool menu_up) {
    g_hle_passthrough = true;
    if (g_book.active || !sda_ready(cpu) || widescreen_word(cpu) == g_book.loaded)
        return;
    const u32 sda = cpu->gpr[13];
    save_callback_context(&g_book.saved, cpu);
    g_book.active = true;
    g_book.stage = 1u;
    g_book.copy_after =
        menu_up && mem_read32(cpu, sda + (u32)g_book.menu_kind_offset) == 3u;
    g_book.resume = function;
    fprintf(stderr, "[widescreen] the menu's book reloaded at %s%s\n",
            widescreen_word(cpu) ? "16:9" : "4:3", g_book.copy_after ? " (menu open)" : "");
    g_hle_passthrough = false;
    g_hle_tail_call = true;
    cpu->lr = HLE_BOOK_RETURN;
    if (g_book.by_file) {
        g_book.stage = 10u;
        cpu->pc = g_book.buffer;
        return;
    }
    cpu->gpr[3] = mem_read32(cpu, sda + (u32)g_book.language_offset);
    cpu->pc = g_book.load;
}

static void hle_book_menu_open(CPUState* cpu) {
    book_check(cpu, g_book.menu_open, false);
}

static void hle_book_menu_frame(CPUState* cpu) {
    book_check(cpu, g_book.menu_frame, true);
}

static bool continue_book_reload(CPUState* cpu) {
    if (!g_book.active)
        return false;
    if (g_book.stage == 10u) {
        // By file: the toggle's read, with the buffer just had.
        const u32 buffer = cpu->gpr[3];
        cpu->gpr[3] = widescreen_word(cpu) ? g_book.wide_path : g_book.narrow_path;
        cpu->gpr[4] = g_book.aram;
        cpu->gpr[5] = g_book.size;
        cpu->gpr[6] = buffer;
        cpu->gpr[7] = g_book.size;
        g_book.stage = 11u;
        cpu->lr = HLE_BOOK_RETURN;
        cpu->pc = g_book.read;
        return true;
    }
    if (g_book.stage == 11u)
        g_book.loaded = widescreen_word(cpu);
    if (g_book.stage == 1u || (g_book.stage == 11u && g_book.copy_after)) {
        if (g_book.stage == 1u) {
            mem_write32(cpu, cpu->gpr[13] + (u32)g_book.size_offset, cpu->gpr[3]);
            g_book.loaded = widescreen_word(cpu);
        }
        if (g_book.copy_after) {
            g_book.stage = 2u;
            cpu->lr = HLE_BOOK_RETURN;
            cpu->pc = g_book.copy;
            return true;
        }
    }
    const HleSavedContext* saved = &g_book.saved;
    memcpy(cpu->gpr, saved->gpr, sizeof saved->gpr);
    memcpy(cpu->fpr, saved->fpr, sizeof saved->fpr);
    memcpy(cpu->ps1, saved->ps1, sizeof saved->ps1);
    cpu->lr = saved->lr;
    cpu->ctr = saved->ctr;
    cpu->cr = saved->cr;
    cpu->xer = saved->xer;
    cpu->fpscr = saved->fpscr;
    cpu->pc = g_book.resume;
    g_book.active = false;
    return true;
}

static u32 bl_target(CPUState* cpu, u32 at);

// USA: the toggle reads the book's file itself. lwz r0, flag(r13); xori r0,
// r0, 1; cmpwi r0, 1; stw r0, flag(r13); bne narrow; then for each shape bl
// buffer, the path, the ARAM address and size (lis/addi), bl read(path, aram,
// size, buffer, size); then bl copy. The menu's start and frame are the Tome
// mode's (3) in the mode table, as on PAL.
static void notify_book_read(CPUState* cpu) {
    if (cpu->gpr[3] == g_book.wide_path)
        g_book.loaded = 1;
    else if (cpu->gpr[3] == g_book.narrow_path)
        g_book.loaded = 0;
}

static void notify_book_copy(CPUState* cpu) {
    if (cpu->lr == g_book.toggle_return)
        g_options_toggle_calls = g_options_toggle_calls + 1u;
}

static u32 lis_addi(CPUState* cpu, u32 lis_at, u32 addi_at) {
    const u32 hi = mem_read32(cpu, lis_at), lo = mem_read32(cpu, addi_at);
    if ((hi >> 26) != 15u || (lo >> 26) != 14u)
        return 0u;
    return ((hi & 0xFFFFu) << 16) + (u32)(s32)(s16)(lo & 0xFFFFu);
}

static void find_book_by_file(CPUState* cpu) {
    const u32 toggle = ed_at(0x80116CE8u), table = ed_at(0x80238810u);
    const u32 flag = 0x800D0000u | ((u32)g_widescreen_offset & 0xFFFFu);
    const bool shape = toggle != 0u && table != 0u && mem_read32(cpu, toggle) == flag &&
                       mem_read32(cpu, toggle + 4u) == 0x68000001u && mem_read32(cpu, toggle + 8u) == 0x2C000001u &&
                       mem_read32(cpu, toggle + 12u) == (0x900D0000u | (flag & 0xFFFFu));
    const u32 buffer = shape ? bl_target(cpu, toggle + 0x14u) : 0u, read = shape ? bl_target(cpu, toggle + 0x38u) : 0u;
    const u32 copy = shape ? bl_target(cpu, toggle + 0x68u) : 0u;
    const u32 open = shape ? mem_read32(cpu, table + 3u * 8u) : 0u, frame = shape ? mem_read32(cpu, table + 3u * 8u + 4u) : 0u;
    HleDispatchEntry* read_entry = read != 0u ? hle_dispatch_entry(read) : NULL;
    HleDispatchEntry* copy_entry = copy != 0u ? hle_dispatch_entry(copy) : NULL;
    HleDispatchEntry* open_entry = open != 0u ? hle_dispatch_entry(open) : NULL;
    HleDispatchEntry* frame_entry = frame != 0u ? hle_dispatch_entry(frame) : NULL;
    if (!shape || buffer == 0u || read == 0u || copy == 0u || bl_target(cpu, toggle + 0x40u) != buffer ||
        bl_target(cpu, toggle + 0x64u) != read || read_entry == NULL || read_entry->notify != NULL ||
        copy_entry == NULL || copy_entry->notify != NULL || open_entry == NULL || open_entry->intercept != NULL ||
        frame_entry == NULL || frame_entry->intercept != NULL || mem_read32(cpu, open) != 0x9421FFF0u ||
        mem_read32(cpu, frame) != 0x9421FFE0u) {
        fprintf(stderr, "[widescreen] the options menu's toggle not found: the launcher sets it\n");
        return;
    }
    g_book.by_file = true;
    g_book.buffer = buffer;
    g_book.read = read;
    g_book.copy = copy;
    g_book.wide_path = lis_addi(cpu, toggle + 0x18u, toggle + 0x28u);
    g_book.narrow_path = lis_addi(cpu, toggle + 0x44u, toggle + 0x54u);
    g_book.size = lis_addi(cpu, toggle + 0x1Cu, toggle + 0x2Cu);
    g_book.aram = lis_addi(cpu, toggle + 0x24u, toggle + 0x34u);
    g_book.toggle_return = toggle + 0x6Cu;
    g_book.menu_open = open;
    g_book.menu_frame = frame;
    g_book.menu_kind_offset = -(s32)ed_sda(26240u);  // the game's mode
    g_book.loaded = -1;
    g_book.active = false;
    read_entry->notify = notify_book_read;
    copy_entry->notify = notify_book_copy;
    open_entry->intercept = hle_book_menu_open;
    frame_entry->intercept = hle_book_menu_frame;
}

static u32 bl_target(CPUState* cpu, u32 at) {
    const u32 word = mem_read32(cpu, at);
    if ((word & 0xFC000003u) != 0x48000001u)
        return 0u;
    s32 offset = (s32)(word & 0x03FFFFFCu);
    if (offset & 0x02000000)
        offset -= 0x04000000;
    return at + (u32)offset;
}

// PAL: after the toggle's stw come bl load, stw r3, size(r13) and bl copy. The
// menu opens at 0x80111078 (lwz r0, kind(r13); cmpwi r0, 3; bl to the setup
// that calls copy) and draws each frame from 0x80111234.
static void find_book(CPUState* cpu, u32 toggle) {
    const u32 load = bl_target(cpu, toggle + 16u), copy = bl_target(cpu, toggle + 24u);
    const u32 keep = mem_read32(cpu, toggle + 20u);
    const u32 open = ed_at(0x80111078u), frame = ed_at(0x80111234u);
    const u32 kind_load = mem_read32(cpu, open + 0x114u);
    const u32 setup = bl_target(cpu, open + 0x140u);
    HleDispatchEntry* load_entry = hle_dispatch_entry(load);
    HleDispatchEntry* open_entry = hle_dispatch_entry(open);
    HleDispatchEntry* frame_entry = hle_dispatch_entry(frame);
    if (load == 0u || copy == 0u || (keep >> 16) != 0x906Du ||
        mem_read32(cpu, load + 0x18u) != (0x800D0000u | ((u32)g_widescreen_offset & 0xFFFFu)) ||
        mem_read32(cpu, open) != 0x9421FFF0u || mem_read32(cpu, open + 4u) != 0x7C0802A6u ||
        mem_read32(cpu, frame) != 0x9421FFE0u || mem_read32(cpu, frame + 4u) != 0x7C0802A6u ||
        (kind_load >> 16) != 0x800Du || mem_read32(cpu, open + 0x128u) != 0x2C000003u ||
        setup == 0u || bl_target(cpu, setup + 0x44u) != copy || load_entry == NULL ||
        load_entry->notify != NULL || open_entry == NULL || open_entry->intercept != NULL ||
        frame_entry == NULL || frame_entry->intercept != NULL) {
        fprintf(stderr, "[widescreen] the menu's book loader not found: it keeps its shape\n");
        return;
    }
    g_book.load = load;
    g_book.copy = copy;
    g_book.menu_open = open;
    g_book.menu_frame = frame;
    g_book.language_offset = (s16)(mem_read32(cpu, toggle + 4u) & 0xFFFFu);
    g_book.size_offset = (s16)(keep & 0xFFFFu);
    g_book.menu_kind_offset = (s16)(kind_load & 0xFFFFu);
    g_book.loaded = -1;
    g_book.active = false;
    load_entry->notify = notify_book_load;
    open_entry->intercept = hle_book_menu_open;
    frame_entry->intercept = hle_book_menu_frame;
}

static void find_widescreen_option(CPUState* cpu) {
    // The camera, before C_MTXPerspective: lwz r0, flag(r13) ... cmpwi r0, 1.
    const u32 camera = ed_at(0x801E4C1Cu);
    const u32 load = mem_read32(cpu, camera);
    bool compared = false;
    for (u32 k = 1; k <= 4u && !compared; k++)
        compared = mem_read32(cpu, camera + k * 4u) == 0x2C000001u;
    g_widescreen_offset = 0;
    g_options_state_offset = 0;
    g_widescreen_seen = -1;
    if ((load >> 16) != 0x800Du || !compared) {
        fprintf(stderr, "[widescreen] the game's option not found: 16:9 stretches its picture\n");
        return;
    }
    g_widescreen_offset = (s16)(load & 0xFFFFu);
    // The toggle (lwz r0, flag; lwz r3, language; xori r0, r0, 1; stw r0, flag
    // on the PAL, Japanese and Korean discs), its menu function and the state
    // word the function reads first. The USA's reads the book by file.
    const u32 toggle = ed_at(0x80116CE8u), menu = ed_at(0x80116470u);
    if (toggle != 0u && (mem_read32(cpu, toggle + 4u) >> 16) != 0x806Du) {
        find_book_by_file(cpu);
        return;
    }
    const u32 state_load = mem_read32(cpu, menu + 0x20u);
    HleDispatchEntry* entry = hle_dispatch_entry(menu);
    if (mem_read32(cpu, toggle) != load || (mem_read32(cpu, toggle + 4u) >> 16) != 0x806Du ||
        mem_read32(cpu, toggle + 8u) != 0x68000001u ||
        mem_read32(cpu, toggle + 12u) != (0x900D0000u | (load & 0xFFFFu)) ||
        mem_read32(cpu, menu) != 0x9421FF80u || mem_read32(cpu, menu + 4u) != 0x7C0802A6u ||
        (state_load >> 16) != 0x800Du || entry == NULL || entry->notify != NULL) {
        fprintf(stderr, "[widescreen] the options menu's toggle not found: the launcher sets it\n");
        return;
    }
    g_options_state_offset = (s16)(state_load & 0xFFFFu);
    entry->notify = notify_options_menu;
    find_book(cpu, toggle);
}

// The launcher's choice as the game's word: 16:9, 21:9 and 32:9 on, 4:3 off.
static int launcher_widescreen(void) {
    return g_settings.aspect != 1;
}

static void sync_widescreen_option(CPUState* cpu) {
    static u32 calls_seen;
    static int menu_presents;
    const u32 calls = g_options_toggle_calls;
    if (calls != calls_seen) {
        calls_seen = calls;
        menu_presents = 3;
    } else if (menu_presents > 0) {
        menu_presents--;
    }
    const bool chose = menu_presents > 0;
    static int wide = 2;  // turned back on in the game: the wide shape it had (16:9, 21:9 or 32:9)
    if (g_settings.aspect != 1)
        wide = g_settings.aspect;
    if (g_widescreen_offset == 0 || !sda_ready(cpu))
        return;
    const u32 address = cpu->gpr[13] + (u32)g_widescreen_offset;
    const int value = mem_read32(cpu, address) != 0u;
    if (g_widescreen_seen >= 0 && value != g_widescreen_seen && chose) {
        g_settings.aspect = value ? wide : 1;
        settings_apply();
        settings_save();
        fprintf(stderr, "[widescreen] chosen in the game's options: %s\n",
                !value ? "4:3" : wide == 5 ? "32:9" : wide == 4 ? "21:9" : "16:9");
    }
    const int want = launcher_widescreen();
    if (value != want) {
        mem_write32(cpu, address, (u32)want);
        fprintf(stderr, "[widescreen] the game's option set to %s\n", want ? "16:9" : "4:3");
    }
    g_widescreen_seen = want;
}
#endif

#ifdef ED_AURORA
// The camera options (camera.c): the game's own camera hands C_MTXLookAt its
// struct's eye (r4) and target (r6); camera.c can swap both for its own.
void camera_look_at(CPUState* cpu);
static u32 g_camera_look_at_return;

static s16 g_show_player_offset, g_show_followed_offset;

// The player's mode bits (r13 + offset), bit 2 while they look closely at
// something (B, until they return), from their setter: lwz r0,x(r13);
// andc r4,r0,r3; beq +8; or r4,r0,r3; cmplwi r4,0; stw r4,x(r13).
static s16 g_player_modes_offset;

static void find_player_modes(CPUState* cpu) {
    for (u32 at = HLE_CODE_BASE; at + 24u < HLE_CODE_LIMIT; at += 4u) {
        const u32 load = mem_read32(cpu, at);
        if ((load >> 16) != 0x800Du || mem_read32(cpu, at + 4u) != 0x7C041878u ||
            mem_read32(cpu, at + 8u) != 0x41820008u || mem_read32(cpu, at + 12u) != 0x7C041B78u ||
            mem_read32(cpu, at + 16u) != 0x28040000u || mem_read32(cpu, at + 20u) != (0x908D0000u | (load & 0xFFFFu)))
            continue;
        g_player_modes_offset = (s16)(load & 0xFFFFu);
        return;
    }
    fprintf(stderr, "[camera] the player's mode bits not found: looking closely is told by the game's zoom\n");
}

static u32 player_room(CPUState* cpu);  // with the spawn's

// The game's moving lights: twelve pointers at GAME_LIGHTS, the first counts
// most, each to one of the twelve lights at GAME_LIGHT_POOL (+0 id, +40 in use,
// +42 room, +52 place, +64 colour, +68 strength, +108 the function that runs
// it, SPELL_LIGHT_RUN for a cast's circle). It lights each corner of the room's
// surfaces with them, through everything, and the bodies: where the renderer
// has a spell's light of its own (room_light.c) this one is black for both.
#define GAME_LIGHTS 0x80604E60u
#define GAME_LIGHT_POOL 0x80604E90u
#define GAME_LIGHT_SIZE 0x7Cu
#define SPELL_LIGHT_RUN 0x801D6E00u
#define SPELL_LIGHT_STRENGTH 100000.0f
// The spells under way, linked by +20: +56 where the caster stood, +68 the id of
// its light, +4081 what it is (6: the circle, whose spell is at +644).
#define SPELLS_RUNNING 0x8061FCECu
#define SPELL_CIRCLE 6u
static u32 g_spell_light;        // the pool's entry that is ours to light, 0: none
static bool g_spell_lights_found;
static bool camera_collide(CPUState* cpu, const float start[3], const float end[3], float radius, float hit[3]);
static bool camera_collide_known(void);

// The spell whose light has this id: where its caster stood (the light's own
// height is kept between 10 and 600, wherever the room's floor is) and whether
// the circle is still being drawn. The creatures' lights of this kind have none.
static bool spell_of_light(CPUState* cpu, u32 id, RoomSpell* spell) {
    u32 o = mem_read32(cpu, SPELLS_RUNNING);
    for (int i = 0; i < 64 && guest_ram_range_valid(cpu, o, 0xFF8u); i++, o = mem_read32(cpu, o + 20u)) {
        const bool circle = mem_read8(cpu, o + 4081u) == SPELL_CIRCLE;
        const u32 s = circle ? mem_read32(cpu, o + 644u) : o;
        if (!guest_ram_range_valid(cpu, s, 0xFF8u) || mem_read32(cpu, s + 68u) != id)
            continue;
        float at[3];
        for (u32 c = 0; c < 3u; c++)
            at[c] = guest_read_f32(cpu, s + 56u + c * 4u);
        if (!isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]))
            return false;
        memcpy(spell->at, at, sizeof at);
        spell->cast = !circle;
        return true;
    }
    return false;
}

// How far a light may go from the caster each way round, a few ways a frame
// from when the spell begins; until then it stays by them.
static void spell_ways(CPUState* cpu, RoomSpell* spell) {
    static float free[ROOM_SPELL_WAYS];
    static u32 id;
    static int known;
    if (spell->id != id) {
        id = spell->id;
        known = 0;
        for (int i = 0; i < ROOM_SPELL_WAYS; i++)
            free[i] = 0.0f;
    }
    if (id == 0u)
        return;  // the next one is measured anew, whatever its number
    const float from[3] = {spell->at[0], spell->at[1], spell->at[2] + 150.0f};
    for (int n = 0; n < 4 && known < ROOM_SPELL_WAYS; n++, known++) {
        const float a = 6.2831853f * (float)known / ROOM_SPELL_WAYS, x = cosf(a), y = sinf(a);
        const float to[3] = {from[0] + x * 200.0f, from[1] + y * 200.0f, from[2]};
        float hit[3];
        free[known] = 170.0f;
        if (camera_collide_known() && camera_collide(cpu, from, to, 15.0f, hit))
            free[known] = fmaxf(0.0f, (hit[0] - from[0]) * x + (hit[1] - from[1]) * y - 30.0f);
    }
    memcpy(spell->free, free, sizeof free);
}

static void find_spell_light(CPUState* cpu, u32 room) {
    static u32 last;
    static float at[3];
    static bool cast;
    g_spell_light = 0u;
    RoomSpell spell = {0};
    // A scene has the lights (the game's 80157364): it hides a spell's, and holds it.
    if (g_spell_lights_found && mem_read16(cpu, 0x8059B1C0u) != 0xFFFFu && mem_read8(cpu, 0x8059B1C3u) != 0u &&
        mem_read32(cpu, 0x8059B20Cu) != 0u) {
        room_light_spell(&spell);
        return;
    }
    for (u32 i = 0; g_spell_lights_found && room_light_spells(room) && i < 12u; i++) {
        const u32 e = mem_read32(cpu, GAME_LIGHTS + i * 4u);
        if (e < GAME_LIGHT_POOL || e >= GAME_LIGHT_POOL + 12u * GAME_LIGHT_SIZE)
            break;  // not set up yet
        if (mem_read8(cpu, e + 40u) == 0u || mem_read16(cpu, e + 42u) != room ||
            mem_read32(cpu, e + 108u) != SPELL_LIGHT_RUN || mem_read32(cpu, e) == 0u)
            continue;
        const u32 rgba = mem_read32(cpu, e + 64u);
        const float strength = (float)(s32)mem_read32(cpu, e + 68u) / SPELL_LIGHT_STRENGTH;
        const u32 id = mem_read32(cpu, e);
        if (strength <= 0.0f || (g_spell_light != 0u && id != last))
            continue;
        if (!spell_of_light(cpu, id, &spell)) {
            if (id != last)
                continue;
            memcpy(spell.at, at, sizeof at);  // the spell is over, its light still fades
            spell.cast = cast;
        }
        for (u32 c = 0; c < 3u; c++)
            spell.color[c] = (float)(rgba >> (24u - c * 8u) & 255u) / 255.0f;
        spell.id = id;
        spell.power = strength < 1.0f ? strength : fminf(1.0f + 0.12f * (strength - 1.0f), 1.6f);
        g_spell_light = e;
        if (id == last)
            break;  // with two at once the first one stays
    }
    last = spell.id;
    memcpy(at, spell.at, sizeof at);
    cast = spell.cast;
    spell_ways(cpu, &spell);
    if (!room_light_spell(&spell))
        g_spell_light = 0u;  // ours still fades from the one before: this one stays the game's
}

// As the game loads a light into GX (fn(light, ..., r6 slot)): for the room's
// surfaces the entry's own, for a body one in a copy of the entry on the stack.
static void drop_spell_light(CPUState* cpu) {
    if (g_spell_light == 0u)
        return;
    const u32 lr = cpu->lr, entry = cpu->gpr[3] - 52u;
    if (lr == 0x801F2F18u || lr == 0x801F2F3Cu) {
        if (entry == g_spell_light) {
            // Only marked: a surface not yet drawn with our lights keeps it.
            const u32 ours = (cpu->gpr[1] - 0x640u) & ~15u;
            for (u32 o = 0; o < 20u; o += 4u)
                mem_write32(cpu, ours + o, mem_read32(cpu, cpu->gpr[3] + o));
            mem_write8(cpu, ours + 15u, ROOM_LIGHT_OURS);
            cpu->gpr[3] = ours;
        }
    } else if ((lr == 0x801E6770u || lr == 0x801E6794u || lr == 0x801E8B30u || lr == 0x801E8B54u ||
                lr == 0x801E8C7Cu || lr == 0x801E8CA0u) &&
               entry != g_spell_light && mem_read32(cpu, entry) == mem_read32(cpu, g_spell_light)) {
        mem_write8(cpu, cpu->gpr[3] + 15u, ROOM_LIGHT_OURS);
    }
}

static void notify_look_at(CPUState* cpu) {
    if (cpu->lr != g_camera_look_at_return)
        return;
    if (sda_ready(cpu)) {
        const bool hidden = g_show_player_offset != 0 &&
                            mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_show_player_offset) == 0u;
        const int looking = g_player_modes_offset == 0
                                ? -1
                                : (mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_player_modes_offset) & 2u) != 0u;
        camera_set_examining(hidden, looking);
    }
    camera_look_at(cpu);
    const u32 room = player_room(cpu);
    room_candles(cpu, ed_at(0x8058AFC0u));
    find_spell_light(cpu, room);
    // Which of the room's light sets is on (its light grids: area + 0x70).
    const u32 light_set = ed_at(0x8061FDA8u);
    room_light_camera(room, light_set != 0u ? (int)mem_read8(cpu, light_set) : -1, cpu->timebase / 675000ull);
}

// The game's collision, for the third-person camera's line test: the world a
// character collides with (fn(object)), the offset of the coordinates it
// collides in (the vector at object + 612), the segment builder (fn(out, start,
// end; f1 radius)) and the static world test (fn(object, world, segment,
// out, flags) -> the surface hit, or 0; out = the 24-byte hit).
static s16 g_camera_player_offset;
static u32 g_collide_world, g_collide_segment, g_collide_test;
static int g_collide_log = -1;

// The test is a query that must not hold the game: a call that runs past
// COLLIDE_MAX_BLOCKS (one ran on for seconds as the player picked up a gun;
// a test takes a few) is abandoned, and the camera goes without the game's
// collision for COLLIDE_REST_FRAMES.
#define COLLIDE_MAX_BLOCKS 200000u
#define COLLIDE_REST_FRAMES 300ull
#define COLLIDE_MAX_REACH 20000.0f
static unsigned long long g_collide_rest_until;

static bool collide_call(CPUState* cpu, u32 fn, const u32* args, int count, double f1, u32* result) {
    if (hle_guest_call_within(cpu, fn, args, count, f1, result, COLLIDE_MAX_BLOCKS))
        return true;
    g_collide_rest_until = cpu->timebase / 675000ull + COLLIDE_REST_FRAMES;
    fprintf(stderr, "[camera] the game's collision test 0x%08X ran on: none for %llu frames\n", fn,
            COLLIDE_REST_FRAMES);
    return false;
}

static bool camera_collide(CPUState* cpu, const float start[3], const float end[3], float radius, float hit[3]) {
    const u32 object = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_camera_player_offset);
    if (object < 0x80000000u || object - 0x80000000u >= cpu->ram_size)
        return false;
    if (cpu->timebase / 675000ull < g_collide_rest_until)
        return false;
    for (int i = 0; i < 3; i++)
        if (!isfinite(start[i]) || !isfinite(end[i]) || fabsf(start[i]) > 1e6f || fabsf(end[i]) > 1e6f ||
            fabsf(end[i] - start[i]) > COLLIDE_MAX_REACH)
            return false;
    if (!(isfinite(radius) && radius >= 0.0f && radius < 1000.0f))
        return false;
    // Scratch below the stack, above the frames hle_guest_call's callee makes.
    const u32 scratch = (cpu->gpr[1] - 0x200u) & ~15u;
    const u32 from = scratch, to = scratch + 16u, segment = scratch + 32u, out = scratch + 112u;
    const u32 offset_at = object + 612u;
    u32 world = 0, surface = 0;
    if (!collide_call(cpu, g_collide_world, &object, 1, 0.0, &world) || world == 0u)
        return false;
    float offset[3];
    for (u32 i = 0; i < 3u; i++) {
        offset[i] = guest_read_f32(cpu, offset_at + i * 4u);
        guest_write_f32(cpu, from + i * 4u, start[i] + offset[i]);
        guest_write_f32(cpu, to + i * 4u, end[i] + offset[i]);
    }
    const u32 segment_args[] = {segment, from, to};
    const u32 test_args[] = {object, world, segment, out, 0u};
    for (u32 i = 0; i < 3u; i++)
        if (!isfinite(offset[i]) || fabsf(offset[i]) > 1e6f)
            return false;
    if (!collide_call(cpu, g_collide_segment, segment_args, 3, radius, NULL) ||
        !collide_call(cpu, g_collide_test, test_args, 5, 0.0, &surface))
        return false;
    if (g_collide_log < 0)
        g_collide_log = getenv("ED_CAM_LOG") != NULL;
    if (g_collide_log && surface != 0u) {
        static unsigned shown;
        if (shown++ < 8u)
            fprintf(stderr, "[camera] hit 0x%08X: %.1f %.1f %.1f / %.1f %.1f %.1f (from %.1f %.1f %.1f to %.1f %.1f %.1f, offset %.1f %.1f %.1f)\n",
                    surface, guest_read_f32(cpu, out), guest_read_f32(cpu, out + 4u), guest_read_f32(cpu, out + 8u),
                    guest_read_f32(cpu, out + 12u), guest_read_f32(cpu, out + 16u), guest_read_f32(cpu, out + 20u),
                    start[0], start[1], start[2], end[0], end[1], end[2], offset[0], offset[1], offset[2]);
    }
    if (surface == 0u)
        return false;
    for (u32 i = 0; i < 3u; i++)
        hit[i] = guest_read_f32(cpu, out + i * 4u) - offset[i];
    return true;
}

static bool camera_collide_known(void) { return g_collide_world != 0u && g_collide_segment != 0u && g_collide_test != 0u; }

// The game fades out whatever is at or behind its camera (Alex, when its
// camera looks from her head at something she examines), measured from its
// camera's eye and target controllers. With another camera that is the wrong
// place: while the fade runs, the controllers hold the camera in use, and get
// their own values back as soon as it returns.
static u32 g_fade_fn, g_fade_eye, g_fade_target;
static bool g_fade_running;

static void hle_camera_fade(CPUState* cpu) {
    float eye[3], target[3];
    if (g_fade_running || !camera_view(eye, target)) {
        g_hle_passthrough = true;
        return;
    }
    u32 saved[6];
    for (u32 i = 0; i < 3u; i++) {
        saved[i] = mem_read32(cpu, g_fade_eye + i * 4u);
        saved[3 + i] = mem_read32(cpu, g_fade_target + i * 4u);
        guest_write_f32(cpu, g_fade_eye + i * 4u, eye[i]);
        guest_write_f32(cpu, g_fade_target + i * 4u, target[i]);
    }
    const u32 args[] = {cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]};
    g_fade_running = true;
    const bool ok = hle_guest_call(cpu, g_fade_fn, args, 3, cpu->fpr[1], NULL);
    g_fade_running = false;
    for (u32 i = 0; i < 3u; i++) {
        mem_write32(cpu, g_fade_eye + i * 4u, saved[i]);
        mem_write32(cpu, g_fade_target + i * 4u, saved[3 + i]);
    }
    if (!ok)
        fprintf(stderr, "[camera] the fade did not return\n");
    if (g_collide_log > 0) {
        static unsigned n;
        const u32 player = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_camera_player_offset);
        if (n++ % 30u == 0u)
            fprintf(stderr, "[camera] fade: player fade %.2f flags 0x%08X eye %.0f %.0f %.0f\n",
                    guest_read_f32(cpu, player + 684u), mem_read32(cpu, player + 596u), eye[0], eye[1], eye[2]);
    }
    // The nested dispatch passed itself through; this call is done here.
    g_hle_passthrough = false;
    g_hle_tail_call = false;
}

// The fade function (PAL, USA) and its controllers, from its own code:
// lis r5,hi; lis r4,hi; ...; addi r0,r5,target; ...; addi r4,r4,eye.
static void find_camera_fade(CPUState* cpu) {
    const u32 fn = ed_at(0x8011CA04u);
    const u32 lis5 = mem_read32(cpu, fn + 0x4Cu), lis4 = mem_read32(cpu, fn + 0x50u);
    const u32 add_target = mem_read32(cpu, fn + 0x58u), add_eye = mem_read32(cpu, fn + 0x64u);
    HleDispatchEntry* entry = hle_dispatch_entry(fn);
    if ((mem_read32(cpu, fn) >> 16) != 0x9421u || (lis5 >> 16) != 0x3CA0u || (lis4 >> 16) != 0x3C80u ||
        (add_target >> 16) != 0x3805u || (add_eye >> 16) != 0x3884u || entry == NULL ||
        entry->intercept != NULL || entry->notify != NULL) {
        fprintf(stderr, "[camera] the game's fade not found: it measures from its own camera\n");
        return;
    }
    g_fade_fn = fn;
    g_fade_target = ((lis5 & 0xFFFFu) << 16) + (u32)(s32)(s16)(add_target & 0xFFFFu);
    g_fade_eye = ((lis4 & 0xFFFFu) << 16) + (u32)(s32)(s16)(add_eye & 0xFFFFu);
    entry->intercept = hle_camera_fade;
    camera_set_controllers(g_fade_eye, g_fade_target);
}

// The game draws the player only while two flags are set; looking closely at
// something clears them, as its camera is then at the player's head. The
// third-person camera is not, so while it is in use the characters' draw loop
// runs with both set (and first person, at the player's head, with both
// clear), and they get the game's values back as soon as it returns. The
// setter (found by its code) gives the flags: fn(show) stores show at
// offset(r13), and at a second offset when the player is also the one the
// camera follows; the draw loop is the function that tests the first.
static u32 g_draw_characters;
static bool g_draw_characters_running;

static void hle_draw_characters(CPUState* cpu) {
    const int drawn = camera_player_drawn();
    if (g_draw_characters_running || drawn < 0 || !sda_ready(cpu)) {
        g_hle_passthrough = true;
        return;
    }
    const u32 show = cpu->gpr[13] + (u32)(s32)g_show_player_offset;
    const u32 followed = cpu->gpr[13] + (u32)(s32)g_show_followed_offset;
    const u32 saved_show = mem_read32(cpu, show), saved_followed = mem_read32(cpu, followed);
    mem_write32(cpu, show, (u32)drawn);
    mem_write32(cpu, followed, (u32)drawn);
    u32 args[8];
    for (int i = 0; i < 8; i++)
        args[i] = cpu->gpr[3 + i];
    g_draw_characters_running = true;
    const bool ok = hle_guest_call(cpu, g_draw_characters, args, 8, cpu->fpr[1], NULL);
    g_draw_characters_running = false;
    mem_write32(cpu, show, saved_show);
    mem_write32(cpu, followed, saved_followed);
    if (!ok)
        fprintf(stderr, "[camera] the characters' draw did not return\n");
    g_hle_passthrough = false;  // the nested dispatch passed itself through
    g_hle_tail_call = false;
}

static void find_show_player(CPUState* cpu) {
    static const u32 kHead[] = {0x9421FFF0u, 0x7C0802A6u, 0x90010014u, 0x93E1000Cu, 0x93C10008u, 0x7C7E1B78u};
    u32 setter = 0;
    for (u32 at = HLE_CODE_BASE; at + 64u < HLE_CODE_LIMIT && setter == 0; at += 4u) {
        if (mem_read32(cpu, at) != kHead[0] || !code_matches(cpu, at, kHead, 6))
            continue;
        const u32 store = mem_read32(cpu, at + 40u), store2 = mem_read32(cpu, at + 48u);
        if ((mem_read32(cpu, at + 24u) & 0xFC000003u) != 0x48000001u || mem_read32(cpu, at + 28u) != 0x7C7F1B78u ||
            (mem_read32(cpu, at + 32u) & 0xFC000003u) != 0x48000001u || mem_read32(cpu, at + 36u) != 0x7C1F1800u ||
            (store >> 16) != 0x93CDu || mem_read32(cpu, at + 44u) != 0x40820008u || (store2 >> 16) != 0x93CDu)
            continue;
        setter = at;
        g_show_player_offset = (s16)(store & 0xFFFFu);
        g_show_followed_offset = (s16)(store2 & 0xFFFFu);
    }
    // The draw loop: lwz r0,show(r13); cmpwi r0,0; bne +16, a little after
    // its stwu r1,-n(r1).
    const u32 test = 0x800D0000u | ((u32)g_show_player_offset & 0xFFFFu);
    for (u32 at = HLE_CODE_BASE; setter != 0 && at + 12u < HLE_CODE_LIMIT; at += 4u) {
        if (mem_read32(cpu, at) != test || mem_read32(cpu, at + 4u) != 0x2C000000u ||
            mem_read32(cpu, at + 8u) != 0x40820010u)
            continue;
        for (u32 back = 4u; back <= 0x100u; back += 4u)
            if ((mem_read32(cpu, at - back) >> 16) == 0x9421u) {
                HleDispatchEntry* entry = hle_dispatch_entry(at - back);
                if (entry == NULL || entry->notify != NULL || entry->intercept != NULL)
                    break;
                g_draw_characters = at - back;
                entry->intercept = hle_draw_characters;
                return;
            }
    }
    fprintf(stderr, "[camera] the player's draw flags not found: looking closely hides the player\n");
}

// A character's bone, worked out relative to its parent: fn(character, bone,
// out matrix, flag); camera.c follows the player's to their head.
static void notify_bone_matrix(CPUState* cpu) {
    camera_bone_matrix(cpu, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5]);
}

/* A character's update works out its bones (fn A(character, 0)), then skins
 * its mesh from them (fn B(..)): li r4,0; bl A; or r3,r29,r29; bl B, A
 * calling the bone function. Aiming in first person the player's skinning
 * runs with only their arms' bones (camera_skin_begin). */
static u32 g_bone_fn, g_skin_fn, g_skin_character;
static bool g_skin_running;

static void notify_character_bones(CPUState* cpu) {
    g_skin_character = cpu->gpr[3];
    camera_skin_begin(cpu, g_skin_character);
}

static void hle_skin(CPUState* cpu) {
    if (g_skin_running || !sda_ready(cpu)) {
        g_hle_passthrough = true;
        return;
    }
    u32 args[8];
    for (int i = 0; i < 8; i++)
        args[i] = cpu->gpr[3 + i];
    g_skin_running = true;
    const bool ok = hle_guest_call(cpu, g_skin_fn, args, 8, cpu->fpr[1], NULL);
    camera_skin_end(cpu, g_skin_character);
    g_skin_running = false;
    if (!ok)
        fprintf(stderr, "[camera] the characters' skinning did not return\n");
    g_hle_passthrough = false;
    g_hle_tail_call = false;
}

static void find_skinning(CPUState* cpu) {
    for (u32 at = HLE_CODE_BASE; g_bone_fn != 0u && at + 16u < HLE_CODE_LIMIT; at += 4u) {
        if (mem_read32(cpu, at) != 0x38800000u || mem_read32(cpu, at + 8u) != 0x7FA3EB78u)
            continue;
        const u32 a = bl_target(cpu, at + 4u), b = bl_target(cpu, at + 12u);
        if (a == 0u || b == 0u)
            continue;
        bool calls_bones = false;
        for (u32 c = a; c < a + 0x200u && !calls_bones; c += 4u)
            calls_bones = bl_target(cpu, c) == g_bone_fn;
        if (!calls_bones)
            continue;
        HleDispatchEntry* ea = hle_dispatch_entry(a);
        HleDispatchEntry* eb = hle_dispatch_entry(b);
        if (ea == NULL || eb == NULL || ea->notify != NULL || eb->notify != NULL || eb->intercept != NULL)
            break;
        ea->notify = notify_character_bones;
        eb->intercept = hle_skin;
        g_skin_fn = b;
        return;
    }
    fprintf(stderr, "[camera] the characters' skinning not found: first person aiming draws the whole player\n");
}

static void find_bone_matrix(CPUState* cpu) {
    // stwu r1,-32(r1); mflr r0; stw r0,36(r1); stmw r27,12(r1); or r29,r3,r3;
    // or r30,r4,r4; or r31,r5,r5; or r27,r6,r6; bl ...
    static const u32 kCode[] = {0x9421FFE0u, 0x7C0802A6u, 0x90010024u, 0xBF61000Cu,
                                0x7C7D1B78u, 0x7C9E2378u, 0x7CBF2B78u, 0x7CDB3378u};
    HleDispatchEntry* entry = NULL;
    for (u32 at = HLE_CODE_BASE; entry == NULL && at + 36u < HLE_CODE_LIMIT; at += 4u)
        if (mem_read32(cpu, at) == kCode[0] && code_matches(cpu, at, kCode, 8) &&
            (mem_read32(cpu, at + 32u) & 0xFC000003u) == 0x48000001u)
            entry = hle_dispatch_entry(at);
    if (entry == NULL || entry->notify != NULL || entry->intercept != NULL) {
        fprintf(stderr, "[camera] the characters' bones not found: first person at a set height\n");
        return;
    }
    entry->notify = notify_bone_matrix;
    for (u32 at = HLE_CODE_BASE; at + 36u < HLE_CODE_LIMIT; at += 4u)
        if (hle_dispatch_entry(at) == entry) {
            g_bone_fn = at;
            break;
        }
    find_skinning(cpu);
}

// The player object (position at +0), for the third-person camera: a pointer
// at r13 + offset that a small function compares its argument with:
// or r29,r3,r3; li r3,2; bl ...; lwz r0,offset(r13); or r31,r3,r3; cmplw r29,r0.
static void find_player(CPUState* cpu) {
    const u32 at = (ed_at(0x80123F70u)) + 0x18u;
    static const u32 kHead[] = {0x7C7D1B78u, 0x38600002u};
    const u32 load = mem_read32(cpu, at + 12u);
    if (!code_matches(cpu, at, kHead, 2) || (mem_read32(cpu, at + 8u) & 0xFC000003u) != 0x48000001u ||
        (load >> 16) != 0x800Du || mem_read32(cpu, at + 16u) != 0x7C7F1B78u ||
        mem_read32(cpu, at + 20u) != 0x7C1D0040u) {
        fprintf(stderr, "[camera] the player not found: no third-person camera\n");
        return;
    }
    g_camera_player_offset = (s16)(load & 0xFFFFu);
    camera_set_player_offset(g_camera_player_offset);
    // The collision functions (PAL, USA), each starting stwu r1,-n(r1), and
    // the offset's getter (addi r3,r3,612; blr).
    g_collide_world = ed_at(0x80123F70u);
    g_collide_segment = ed_at(0x801388CCu);
    g_collide_test = ed_at(0x80130684u);
    const u32 offset_getter = ed_at(0x801188D0u);
    const u32 fns[] = {g_collide_world, g_collide_segment, g_collide_test};
    for (int i = 0; i < 4; i++)
        if (i == 3 ? mem_read32(cpu, offset_getter) != 0x38630264u : (mem_read32(cpu, fns[i]) >> 16) != 0x9421u) {
            fprintf(stderr, "[camera] the game's collision not found: the camera goes through walls\n");
            return;
        }
    camera_set_collide(camera_collide);
}

// The same function's projection: C_MTXPerspective(mtx, fovy f1, aspect f2,
// near f3, far f4) from one of two calls (lr = call + 4), whose field of view
// the camera can replace with its own.
static u32 g_camera_perspective_return[2];

static void notify_perspective(CPUState* cpu) {
    if (cpu->lr == g_camera_perspective_return[0] || cpu->lr == g_camera_perspective_return[1]) {
        const double fov = camera_field_of_view((float)cpu->fpr[1]);
        cpu->fpr[1] = fov;
        cpu->ps1[1] = fov;
        const double near = camera_near_plane((float)cpu->fpr[3], cpu->timebase / 675000ull);
        cpu->fpr[3] = near;
        cpu->ps1[3] = near;
    }
}

static void find_camera_perspective(CPUState* cpu, u32 from) {
    const u32 perspective = sdk_symbol_address("C_MTXPerspective");
    HleDispatchEntry* entry = hle_dispatch_entry(perspective);
    int found = 0;
    for (u32 at = from; at < from + 0x100u && found < 2; at += 4u) {
        const u32 bl = mem_read32(cpu, at);
        if ((bl & 0xFC000003u) == 0x48000001u && at + (u32)(((s32)(bl << 6)) >> 6 & ~3) == perspective)
            g_camera_perspective_return[found++] = at + 4u;
    }
    if (found == 0 || entry == NULL || entry->notify != NULL) {
        fprintf(stderr, "[camera] the game's projection not found: third person zooms with it\n");
        return;
    }
    entry->notify = notify_perspective;
}

// The call, a little after the widescreen check in the same function:
// or r4,r28,r28; addi r3,r31,396; addi r5,r1,24; addi r6,r28,12; bl C_MTXLookAt.
/* r3 at a call, from the lis/addi/li before it (from `from`); 0: unknown. */
static u32 r3_at_call(CPUState* cpu, u32 from, u32 call) {
    u32 value[32] = {0};
    bool known[32] = {false};
    for (u32 at = from; at < call; at += 4u) {
        const u32 w = mem_read32(cpu, at);
        const u32 op = w >> 26, rt = (w >> 21) & 31u, ra = (w >> 16) & 31u;
        const s32 simm = (s16)(w & 0xFFFFu);
        if (op == 15u && ra == 0u)
            value[rt] = (w & 0xFFFFu) << 16, known[rt] = true;  // lis
        else if (op == 14u && ra == 0u)
            value[rt] = (u32)simm, known[rt] = true;  // li
        else if (op == 14u && known[ra])
            value[rt] = value[ra] + (u32)simm, known[rt] = true;  // addi
        else if ((w & 0xFC000001u) == 0x48000001u)
            known[3] = false;  // a call's result
        else if (op == 14u || op == 15u)
            known[rt] = false;
    }
    return known[3] ? value[3] : 0u;
}

/* The game's draw-done callback (set once at boot, so found in the code: the
 * GXSetDrawDoneCallback call's argument) receives a message the main loop
 * sends just after GXSetDrawDone, blocking, inside the finish interrupt. The
 * deferred finish waits for that message (interrupt.c). */
static void find_finish_queue(CPUState* cpu) {
    const u32 set_callback = sdk_symbol_address("GXSetDrawDoneCallback");
    const u32 receive = sdk_symbol_address("OSReceiveMessage");
    if (set_callback == 0u || receive == 0u)
        return;
    for (u32 at = 0x80003100u; at < 0x80400000u; at += 4u) {
        const u32 w = mem_read32(cpu, at);
        if ((w & 0xFC000003u) != 0x48000001u || bl_target(cpu, at) != set_callback)
            continue;
        const u32 callback = r3_at_call(cpu, at - 32u, at);
        if (callback < 0x80003100u || callback >= 0x80400000u)
            continue;
        for (u32 c = callback; c < callback + 0x200u; c += 4u) {
            const u32 cw = mem_read32(cpu, c);
            if (cw == 0x4E800020u)
                break;  // blr
            if ((cw & 0xFC000003u) == 0x48000001u && bl_target(cpu, c) == receive) {
                const u32 queue = r3_at_call(cpu, callback, c);
                if (queue >= 0x80000000u && queue < 0x81800000u) {
                    interrupt_set_finish_queue(queue);
                    fprintf(stderr, "[gx] draw-done callback 0x%08X waits on queue 0x%08X\n", callback, queue);
                    return;
                }
            }
        }
    }
    fprintf(stderr, "[gx] draw-done callback's queue not found\n");
}

static void find_camera(CPUState* cpu) {
    const u32 from = ed_at(0x801E4C1Cu);
    const u32 look_at = sdk_symbol_address("C_MTXLookAt");
    // The camera's matrix is at +0x18C in its object (+0x1C8 on the USA disc).
    const u32 kArgs[] = {0x7F84E378u, ed_is("GEDE01") ? 0x387F01C8u : 0x387F018Cu, 0x38A10018u, 0x38DC000Cu};
    HleDispatchEntry* entry = hle_dispatch_entry(look_at);
    for (u32 at = from; at < from + 0x200u && entry != NULL; at += 4u) {
        const u32 bl = mem_read32(cpu, at + 16u);
        const u32 target = at + 16u + (u32)(((s32)(bl << 6)) >> 6 & ~3);
        if (code_matches(cpu, at, kArgs, 4) && (bl & 0xFC000003u) == 0x48000001u && target == look_at &&
            entry->notify == NULL) {
            g_camera_look_at_return = at + 20u;
            entry->notify = notify_look_at;
            find_player(cpu);
            find_camera_perspective(cpu, from - 0x40u);
            find_camera_fade(cpu);
            find_show_player(cpu);
            find_bone_matrix(cpu);
            find_player_modes(cpu);
            return;
        }
    }
    fprintf(stderr, "[camera] the game's camera not found: only its own fixed cameras\n");
}

// The pause menu's flag and render-state depth (game_menu_open), from the one
// setter of the flag (flag = r3 != 0) and the reset of the depth to 0.
static void find_game_menu(CPUState* cpu) {
    const u32 setter = ed_at(0x800E5A14u);
    const u32 reset = ed_at(0x801ECCE0u);
    static const u32 kSetter[] = {0x7C0300D0u, 0x7C001B78u, 0x54000FFEu};  // neg, or, srwi
    const u32 flag_store = mem_read32(cpu, setter + 12u);  // stw r0, flag(r13)
    const u32 depth_store = mem_read32(cpu, reset + 4u);   // stw r0, depth(r13)
    if (!code_matches(cpu, setter, kSetter, 3) || (flag_store >> 16) != 0x900Du ||
        mem_read32(cpu, setter + 16u) != 0x4E800020u || mem_read32(cpu, reset) != 0x38000000u ||
        (depth_store >> 16) != 0x900Du || mem_read32(cpu, reset + 8u) != 0x4E800020u) {
        fprintf(stderr, "[hle] pause menu flag not found: L/R icons show triggers there too\n");
        return;
    }
    g_menu_flag_offset = (s16)(flag_store & 0xFFFFu);
    g_menu_depth_offset = (s16)(depth_store & 0xFFFFu);
}

// The scene flag and the letterbox bars' height (cutscene_playing): the
// flag's getter (lwz r3, flag(r13); blr), and a function that loads the bars'
// object's address (lis r4; lis r3; addi r4, r4) and sets one of its flags
// (li r0, 1).
static void find_letterbox(CPUState* cpu) {
    const u32 getter = ed_at(0x8012A89Cu);
    const u32 at = ed_at(0x801D41D8u);
    const u32 load = mem_read32(cpu, getter);
    const u32 high = mem_read32(cpu, at);
    const u32 low = mem_read32(cpu, at + 8u);
    if ((load >> 16) != 0x806Du || mem_read32(cpu, getter + 4u) != 0x4E800020u ||
        (high >> 16) != 0x3C80u || (mem_read32(cpu, at + 4u) >> 16) != 0x3C60u ||
        (low >> 16) != 0x3884u || mem_read32(cpu, at + 12u) != 0x38000001u) {
        fprintf(stderr, "[hle] letterbox not found: only the movies fast-forward\n");
        return;
    }
    g_scene_flag_offset = (s16)(load & 0xFFFFu);
    g_letterbox_height = (high << 16) + (u32)(s32)(s16)(low & 0xFFFFu) + 0xBCu;
}

// The debug menu's Invincible (frontend.cpp). Every change to a character's
// health goes through one function, fn(character, health) (the one the Action
// Replay "unlimited health" code cuts out): the health is a halfword in the
// character's stats. For the player's character (whose +52 is the player
// object, as the game's own search for it compares) a lower health becomes
// the health it has, so hits and the drain at zero sanity do nothing and
// healing still works.
static bool g_invincible;
static bool g_one_hit_kills;  // any other character's lower health becomes 0
static bool g_health_found, g_inner_health_found, g_part_damage_found;
static u32 player_character(CPUState* cpu);
static s16 g_health_stats_offset, g_health_offset;
static unsigned g_health_blocked;

// ED_HEALTH_LOG=1: each change to the player's health.
static void hle_set_health(CPUState* cpu) {
    static int log = -1;
    if (log < 0)
        log = getenv("ED_HEALTH_LOG") != NULL;
    g_hle_passthrough = true;
    if (!g_invincible && !log)
        return;
    const u32 character = cpu->gpr[3];
    const u32 player = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_camera_player_offset);
    if (!guest_ram_range_valid(cpu, character, 56u) || player == 0u)
        return;
    const u32 stats = mem_read32(cpu, character + (u32)(s32)g_health_stats_offset);
    if (!guest_ram_range_valid(cpu, stats + (u32)(s32)g_health_offset, 2u))
        return;
    const s16 health = (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset);
    const s16 wanted = (s16)cpu->gpr[4];
    if (mem_read32(cpu, character + 52u) != player)
        return;
    if (log)
        fprintf(stderr, "[debug] player health %d -> %d (from 0x%08X)%s\n", health, wanted, cpu->lr,
                g_invincible && wanted < health ? ", kept" : "");
    if (!g_invincible || wanted >= health)
        return;
    cpu->gpr[4] = (u32)(s32)health;
    if (g_health_blocked++ % 100u == 0u)
        fprintf(stderr, "[debug] invincible: health stays at %d (the game set %d; %u so far)\n", health, wanted,
                g_health_blocked);
}

// The setter's inner part, fn(stats, health): the outer one (above) passes
// the player's changes through it, and the game's hits (on enemies, and some
// on the player) call it directly. Invincible keeps a lower health for the
// player's stats here too; One-hit kills takes anyone else's to 0.
// ED_HEALTH_LOG=1: each change.
static void hle_set_health_inner(CPUState* cpu) {
    static int log = -1;
    if (log < 0)
        log = getenv("ED_HEALTH_LOG") != NULL;
    g_hle_passthrough = true;
    if (!g_one_hit_kills && !g_invincible && !log)
        return;
    const u32 stats = cpu->gpr[3];
    const u32 character = player_character(cpu);
    if (!guest_ram_range_valid(cpu, stats + (u32)(s32)g_health_offset, 2u) || character == 0u)
        return;
    const bool player = mem_read32(cpu, character + (u32)(s32)g_health_stats_offset) == stats;
    const s16 health = (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset);
    const s16 wanted = (s16)cpu->gpr[4];
    if (log)
        fprintf(stderr, "[debug] %sstats 0x%08X health %d -> %d (from 0x%08X)\n", player ? "player " : "", stats,
                health, wanted, cpu->lr);
    if (wanted >= health)
        return;
    if (player) {
        if (!g_invincible)
            return;
        cpu->gpr[4] = (u32)(s32)health;
        if (g_health_blocked++ % 100u == 0u)
            fprintf(stderr, "[debug] invincible: health stays at %d (the game set %d directly; %u so far)\n", health,
                    wanted, g_health_blocked);
        return;
    }
    if (!g_one_hit_kills || wanted <= 0)
        return;
    cpu->gpr[4] = 0u;
    fprintf(stderr, "[debug] one-hit kill: stats 0x%08X health %d -> 0 (the game set %d)\n", stats, health, wanted);
}

// A hit's damage to one body part, fn(hit, hitter, base): the base, or three
// times or half of it between creatures of opposed alignments. In the hit
// code (0x80062E34) the caller takes it off the hit part's points (actor
// block +234 + 2 x part) and clamps at 0: enemies are hurt part by part, and
// their health (stats +48) never changes. One-hit kills: a hit by the player
// on anyone else takes the whole part. ED_HEALTH_LOG=1: each call.
#define PART_HIT_RETURN 0x80062E38u
static void hle_part_damage(CPUState* cpu) {
    static int log = -1;
    if (log < 0)
        log = getenv("ED_HEALTH_LOG") != NULL;
    g_hle_passthrough = true;
    if (!g_one_hit_kills && !log)
        return;
    const u32 me = player_character(cpu);
    if (log)
        fprintf(stderr, "[debug] part damage: hit 0x%08X%s by 0x%08X%s base %d (from 0x%08X)\n", cpu->gpr[3],
                cpu->gpr[3] == me ? " (player)" : "", cpu->gpr[4], cpu->gpr[4] == me ? " (player)" : "",
                (s16)cpu->gpr[5], cpu->lr);
    if (g_one_hit_kills && cpu->lr == ed_at(PART_HIT_RETURN) && me != 0u && cpu->gpr[4] == me && cpu->gpr[3] != me) {
        cpu->gpr[5] = 9999u;
        fprintf(stderr, "[debug] one-hit kill: 0x%08X takes the whole part\n", cpu->gpr[3]);
    }
}

// The debug menu's Light around you: the game keeps a light of its own on the
// player, every frame, a little above them (the object at 0x8060546C, GX
// light 7, range 20000), always black, and only in the second colour channel
// (COLOR1), which almost nothing draws with. While on, as the game loads it
// (fn(light, pos, ..., slot, ..., spot) at 0x801E54BC) it takes the colour and
// a point light's falloff with distance, as a cast spell's light has (the
// spot argument: direction, distance at +12, cutoff +14, distance function
// +15, spot function +16, here in scratch below the stack); and as the game
// sets its channels (fn(color0 lights, color1 lights) at 0x801E58C8) light 7
// joins COLOR0, the lights models are lit by.
#define PLAYER_LIGHT 0x8060546Cu
#define PLAYER_LIGHT_REACH 350u  // the distance its light falls off over
static u32 g_player_light_colour;  // RGBA, 0 = the game's own (black)
static bool g_player_light_found;

static void hle_light_load(CPUState* cpu) {
    g_hle_passthrough = true;
    drop_spell_light(cpu);
    if (g_player_light_colour == 0u || cpu->gpr[3] != ed_at(PLAYER_LIGHT))
        return;
    mem_write32(cpu, ed_at(PLAYER_LIGHT) + 12u, g_player_light_colour);
    const u32 spot = (cpu->gpr[1] - 0x600u) & ~15u;
    guest_write_f32(cpu, spot, 0.0f);
    guest_write_f32(cpu, spot + 4u, 0.0f);
    guest_write_f32(cpu, spot + 8u, -1.0f);
    mem_write16(cpu, spot + 12u, (u16)PLAYER_LIGHT_REACH);
    mem_write8(cpu, spot + 14u, 90u);
    mem_write8(cpu, spot + 15u, 2u);  // GX_DA_MEDIUM
    mem_write8(cpu, spot + 16u, 0u);  // GX_SP_OFF
    cpu->gpr[9] = spot;
}

static void hle_light_channels(CPUState* cpu) {
    g_hle_passthrough = true;
    if (g_player_light_colour != 0u)
        cpu->gpr[3] |= 0x80u;
}

void hle_set_player_light(u32 rgba) {
    if (rgba != g_player_light_colour)
        fprintf(stderr, "[debug] light around the player: 0x%08X\n", rgba);
    g_player_light_colour = g_player_light_found ? rgba : 0u;
}

u32 hle_player_light(void) { return g_player_light_colour; }
bool hle_player_light_available(void) { return g_player_light_found; }

// ED_LIGHT_LOG=1 (testing): each light object the game loads into GX, once
// per new object (fn(light, ...) at 0x801E54BC), with its colour and the
// words after it, and each 120 frames how many it loaded.
static void log_light_load(CPUState* cpu) {
    static u32 seen[512];
    static int n;
    const u32 light = cpu->gpr[3];
    for (int i = 0; i < n; i++)
        if (seen[i] == light)
            return;
    if (n < 512)
        seen[n++] = light;
    if (!guest_ram_range_valid(cpu, light, 48u))
        return;
    fprintf(stderr, "[light] new 0x%08X from 0x%08X r4 0x%08X r5 0x%08X r7 %u r8 0x%08X r9 0x%08X:", light, cpu->lr,
            cpu->gpr[4], cpu->gpr[5], cpu->gpr[7] & 0xFFu, cpu->gpr[8], cpu->gpr[9]);
    for (u32 o = 0; o < 48u; o += 4u)
        fprintf(stderr, " %08X", mem_read32(cpu, light + o));
    fprintf(stderr, "\n");
}

// The setter (PAL, USA): stwu r1,-16(r1) ... lwz r3, stats(r3) ... bl set;
// li r0, 1, where set reads and writes the health (lha r3, health(r30); sth
// r31, health(r30)); and the search for the player's character: lwz r0,
// 52(r3); cmplw r0, r31.
static void find_health_setter(CPUState* cpu) {
    const u32 fn = ed_at(0x801F64FCu);
    const u32 load = mem_read32(cpu, fn + 0x18u);
    const u32 bl = mem_read32(cpu, fn + 0x24u);
    const u32 set = fn + 0x24u + (u32)(((s32)(bl << 6)) >> 6 & ~3);
    const u32 read = mem_read32(cpu, set + 0x30u);
    const u32 write = mem_read32(cpu, set + 0x34u);
    HleDispatchEntry* entry = hle_dispatch_entry(fn);
    if (mem_read32(cpu, fn) != 0x9421FFF0u || (load >> 16) != 0x8063u || (bl & 0xFC000003u) != 0x48000001u ||
        mem_read32(cpu, fn + 0x28u) != 0x38000001u || (read >> 16) != 0xA87Eu || (write >> 16) != 0xB3FEu ||
        (read & 0xFFFFu) != (write & 0xFFFFu) || mem_read32(cpu, fn - 0x198u) != 0x80030034u ||
        mem_read32(cpu, fn - 0x194u) != 0x7C00F840u || g_camera_player_offset == 0 || entry == NULL ||
        entry->intercept != NULL || entry->notify != NULL) {
        fprintf(stderr, "[debug] the game's health not found: no Invincible\n");
        return;
    }
    g_health_stats_offset = (s16)(load & 0xFFFFu);
    g_health_offset = (s16)(read & 0xFFFFu);
    entry->intercept = hle_set_health;
    g_health_found = true;
    // The player's light: lis r3, 0x8060; addi r3, r3, 21612 (0x8060546C) ...
    // li r6, 20000; bl init ... li r6, 7; ... bl load (0x801E54BC).
    HleDispatchEntry* light_load = ed_at(0x801E54BCu) != 0u ? hle_dispatch_entry(ed_at(0x801E54BCu)) : NULL;
    if (ed_code_is(cpu, 0x801F2D84u, 0x3C608060u) && ed_code_is(cpu, 0x801F2D8Cu, 0x3863546Cu) &&
        ed_code_is(cpu, 0x801F2D98u, 0x38C04E20u) && ed_code_is(cpu, 0x801F2DB0u, 0x38C00007u) &&
        ed_code_is(cpu, 0x801E54BCu, 0x9421FF50u) && light_load != NULL && light_load->intercept == NULL &&
        light_load->notify == NULL) {
        HleDispatchEntry* channels = hle_dispatch_entry(ed_at(0x801E58C8u));
        if (ed_code_is(cpu, 0x801E58C8u, 0x9421FF60u) && ed_code_is(cpu, 0x801E58FCu, 0x7C7D1B78u) &&
            channels != NULL && channels->intercept == NULL && channels->notify == NULL) {
            light_load->intercept = hle_light_load;
            channels->intercept = hle_light_channels;
            g_player_light_found = true;
            // Its place in the PAL disc only: bl load twice.
            g_spell_lights_found = ed_at(SPELL_LIGHT_RUN) == SPELL_LIGHT_RUN && ed_column() == 0 &&
                                   (mem_read32(cpu, 0x801F2F14u) & 0xFC000003u) == 0x48000001u &&
                                   (mem_read32(cpu, 0x801F2F38u) & 0xFC000003u) == 0x48000001u;
        }
        if (getenv("ED_LIGHT_LOG") != NULL)
            light_load->notify = log_light_load;
    }
    const char* test_light = getenv("ED_PLAYER_LIGHT");  // testing: RRGGBBAA
    if (test_light != NULL)
        hle_set_player_light((u32)strtoul(test_light, NULL, 16));
    HleDispatchEntry* part = ed_at(0x800623B0u) != 0u ? hle_dispatch_entry(ed_at(0x800623B0u)) : NULL;
    if (ed_code_is(cpu, 0x800623B0u, 0x9421FFE0u) && ed_code_is(cpu, PART_HIT_RETURN - 4u, 0x4BFFF57Du) &&
        part != NULL && part->intercept == NULL &&
        part->notify == NULL) {
        part->intercept = hle_part_damage;
        g_part_damage_found = true;
    }
    HleDispatchEntry* inner = hle_dispatch_entry(set);
    if (mem_read32(cpu, set) == 0x9421FFF0u && inner != NULL && inner->intercept == NULL && inner->notify == NULL) {
        inner->intercept = hle_set_health_inner;
        g_inner_health_found = true;
    }
}

void hle_set_invincible(bool on) {
    if (on != g_invincible)
        fprintf(stderr, "[debug] invincible %s\n", on ? "on" : "off");
    g_invincible = on && g_health_found;
}

bool hle_invincible(void) { return g_invincible; }

void hle_set_one_hit_kills(bool on) {
    if (on != g_one_hit_kills)
        fprintf(stderr, "[debug] one-hit kills %s\n", on ? "on" : "off");
    g_one_hit_kills = on && g_part_damage_found;
}

bool hle_one_hit_kills_available(void) { return g_part_damage_found; }

bool hle_one_hit_kills(void) { return g_one_hit_kills; }
bool hle_invincible_available(void) { return g_health_found; }

// The debug menu's Sanity, Infinite magick and Infinite stamina: at every pad
// read the player's stat is set, to its most (the game's own maximum for it,
// from fn(character, stat, &most)) or, for Sanity's Always empty, to 0. The
// game's stat setter, fn(character, stat, value, notify), keeps them as
// halfwords in a block its actor points to: bl actor (lwz r3, actor(r3);
// blr) ... lwz r3, block(r31); sth r28, sanity(r3) for stat 1, and the same
// for magick (stat 2) and stamina (stat 3, which running drains; the game
// never shows it but for the stamina meter below). The player's character is
// found as the game finds it: the list from its getter (lwz r3, list(r13)),
// the first and each next at +4, the one whose +52 is the player object.
enum { STAT_SANITY = 1, STAT_MAGICK = 2, STAT_STAMINA = 3 };
static int g_sanity_mode;  // 0 the game's own, 1 always full, 2 always empty
static bool g_infinite_magick, g_infinite_stamina;
static bool g_sanity_found;
static s16 g_sanity_actor_offset, g_sanity_block_offset, g_sanity_offset, g_character_list_offset;
static s16 g_magick_offset, g_stamina_offset;
static u32 g_max_stat_fn;
static u32 g_player_character;  // the last one found, while its +52 is still the player
static unsigned g_stat_holds;

static u32 player_character(CPUState* cpu) {
    if (!sda_ready(cpu))
        return 0u;
    const u32 player = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_camera_player_offset);
    if (player == 0u)
        return 0u;
    if (guest_ram_range_valid(cpu, g_player_character, 56u) && mem_read32(cpu, g_player_character + 52u) == player)
        return g_player_character;
    u32 node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (guest_ram_range_valid(cpu, node, 56u) && mem_read32(cpu, node + 52u) == player)
            return g_player_character = node;
    }
    return 0u;
}

// Hold one of the player's stats at value, or at its most when value < 0.
static void hold_stat(CPUState* cpu, u32 character, int stat, s16 offset, int value) {
    const u32 actor = mem_read32(cpu, character + (u32)(s32)g_sanity_actor_offset);
    if (!guest_ram_range_valid(cpu, actor + (u32)(s32)g_sanity_block_offset, 4u))
        return;
    const u32 at = mem_read32(cpu, actor + (u32)(s32)g_sanity_block_offset) + (u32)(s32)offset;
    if (!guest_ram_range_valid(cpu, at, 2u))
        return;
    if (value < 0) {
        // Its most, by the game's own function, into scratch below the stack.
        const u32 most = (cpu->gpr[1] - 0x200u) & ~15u;
        const u32 args[] = {character, (u32)stat, most};
        u32 found = 0;
        mem_write16(cpu, most, 0u);
        if (!hle_guest_call(cpu, g_max_stat_fn, args, 3, 0.0, &found) || found == 0u)
            return;
        value = (s16)mem_read16(cpu, most);
        if (value <= 0)
            return;
    }
    const s16 was = (s16)mem_read16(cpu, at);
    if (was == value)
        return;
    mem_write16(cpu, at, (u16)value);
    if (g_stat_holds++ % 100u == 0u)
        fprintf(stderr, "[debug] stat %d held: %d -> %d (%u so far)\n", stat, was, value, g_stat_holds);
}

// Invincible's main part: the developers' own, a flag in the player's stats
// (+8, 0x800) that the health setter obeys (no change) and the health getter
// answers with 150. A grab in chapter 9 still killed with only the setters
// held (above): its kill reads health through the getter after a change the
// setters never saw. Set at each pad read while on (a new character, a state
// load); taken off again, when Invincible goes off, only where it was set here.
#define GOD_FLAG 0x800u
static u32 g_god_stats;  // the stats it was set in, 0 when none

static void hold_invincible(CPUState* cpu) {
    if (!g_invincible && g_god_stats == 0u)
        return;
    const u32 character = player_character(cpu);
    const u32 stats = character != 0u ? mem_read32(cpu, character + (u32)(s32)g_health_stats_offset) : 0u;
    if (!g_invincible) {
        if (stats == g_god_stats && guest_ram_range_valid(cpu, stats, 64u))
            mem_write32(cpu, stats + 8u, mem_read32(cpu, stats + 8u) & ~GOD_FLAG);
        g_god_stats = 0u;
        return;
    }
    if (!guest_ram_range_valid(cpu, stats, 64u) || (mem_read32(cpu, stats + 8u) & GOD_FLAG) != 0u)
        return;
    mem_write32(cpu, stats + 8u, mem_read32(cpu, stats + 8u) | GOD_FLAG);
    g_god_stats = stats;
    fprintf(stderr, "[debug] invincible: the game's own flag set in stats 0x%08X\n", stats);
}

// ED_HEALTH_LOG=1 (testing): each pad read, any character whose health
// changed since the last, however it changed (the setters log their own).
static void watch_health(CPUState* cpu) {
    static int log = -1;
    static u32 seen[1024];  // by place in the list (it keeps its order)
    static s16 had[1024];
    if (log < 0)
        log = getenv("ED_HEALTH_LOG") != NULL;
    if (!log || !sda_ready(cpu))
        return;
    static int listed;
    const bool list = getenv("ED_HEALTH_LIST") != NULL && listed++ == 30;
    u32 node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (!guest_ram_range_valid(cpu, node, 56u))
            break;
        const u32 stats = mem_read32(cpu, node + (u32)(s32)g_health_stats_offset);
        const u32 actor = mem_read32(cpu, node + (u32)(s32)g_sanity_actor_offset);
        if (list && guest_ram_range_valid(cpu, stats, 64u) && guest_ram_range_valid(cpu, actor, 160u)) {
            const u32 obj = mem_read32(cpu, node + 52u);
            float pos[3] = {0, 0, 0};
            if (guest_ram_range_valid(cpu, obj, 16u))
                for (int j = 0; j < 3; j++)
                    pos[j] = guest_read_f32(cpu, obj + (u32)j * 4u);
            fprintf(stderr, "[list] %3d char 0x%08X type %u class %u stats 0x%08X health %d flags 0x%08X at %.0f %.0f %.0f\n",
                    i, node, mem_read16(cpu, actor + 152u), mem_read8(cpu, actor + 158u), stats,
                    (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset), mem_read32(cpu, stats + 8u), pos[0], pos[1],
                    pos[2]);
        }
        if (!guest_ram_range_valid(cpu, stats + (u32)(s32)g_health_offset, 2u) || !guest_ram_range_valid(cpu, actor, 160u))
            continue;
        const s16 health = (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset);
        const u32 flags = mem_read32(cpu, stats + 8u);
        static u32 had_flags[1024];
        if (seen[i] == node && had[i] != health)
            fprintf(stderr, "[watch] character 0x%08X (type %u, class %u, stats 0x%08X) health %d -> %d\n", node,
                    mem_read16(cpu, actor + 152u), mem_read8(cpu, actor + 158u), stats, had[i], health);
        if (seen[i] == node && had_flags[i] != flags)
            fprintf(stderr, "[watch] character 0x%08X (type %u) flags 0x%08X -> 0x%08X\n", node,
                    mem_read16(cpu, actor + 152u), had_flags[i], flags);
        seen[i] = node;
        had[i] = health;
        had_flags[i] = flags;
    }
    // Characters that left the list.
    static u32 last_set[1024];
    static int last_count;
    u32 now_set[1024];
    int now_count = 0;
    node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (!guest_ram_range_valid(cpu, node, 56u))
            break;
        now_set[now_count++] = node;
    }
    for (int a = 0; a < last_count; a++) {
        int b = 0;
        while (b < now_count && now_set[b] != last_set[a])
            b++;
        if (b == now_count)
            fprintf(stderr, "[watch] character 0x%08X left the list\n", last_set[a]);
    }
    memcpy(last_set, now_set, sizeof(u32) * (size_t)now_count);
    last_count = now_count;
}

// ED_DIFF_NEAREST=1 (testing): the nearest creature's character, actor and
// actor+140 blocks compared each pad read; halfwords that change are logged.
static void diff_nearest(CPUState* cpu) {
    static int on = -1;
    static u32 who, base[3];
    static u8 copy[3][1024];
    static const u32 kSize[3] = {64u, 1024u, 1024u};
    if (on < 0)
        on = getenv("ED_DIFF_NEAREST") != NULL;
    if (!on || !sda_ready(cpu))
        return;
    const u32 me = player_character(cpu);
    const u32 pobj = me != 0u ? mem_read32(cpu, me + 52u) : 0u;
    if (!guest_ram_range_valid(cpu, pobj, 16u))
        return;
    float best = 1e30f;
    u32 near = 0u, node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (!guest_ram_range_valid(cpu, node, 56u))
            break;
        const u32 actor = mem_read32(cpu, node + (u32)(s32)g_sanity_actor_offset);
        const u32 obj = mem_read32(cpu, node + 52u);
        if (!guest_ram_range_valid(cpu, actor, 160u) || mem_read8(cpu, actor + 158u) != 2u ||
            !guest_ram_range_valid(cpu, obj, 16u))
            continue;
        const float dx = guest_read_f32(cpu, obj) - guest_read_f32(cpu, pobj);
        const float dy = guest_read_f32(cpu, obj + 4u) - guest_read_f32(cpu, pobj + 4u);
        if (dx * dx + dy * dy < best) {
            best = dx * dx + dy * dy;
            near = node;
        }
    }
    if (near == 0u)
        return;
    const u32 actor = mem_read32(cpu, near + (u32)(s32)g_sanity_actor_offset);
    const u32 now[3] = {near, actor, mem_read32(cpu, actor + 140u)};
    for (int b = 0; b < 3; b++) {
        if (!guest_ram_range_valid(cpu, now[b], kSize[b]))
            continue;
        if (near == who && now[b] == base[b])
            for (u32 o = 0; o < kSize[b]; o += 2u) {
                const u16 was = (u16)(copy[b][o] << 8 | copy[b][o + 1]);
                const u16 is = (u16)mem_read16(cpu, now[b] + o);
                if (was != is)
                    fprintf(stderr, "[diff] 0x%08X %s+%u: %d -> %d\n", near, b == 0 ? "char" : b == 1 ? "actor" : "block",
                            o, (s16)was, (s16)is);
            }
        for (u32 o = 0; o < kSize[b]; o++)
            copy[b][o] = mem_read8(cpu, now[b] + o);
        base[b] = now[b];
    }
    if (near != who)
        fprintf(stderr, "[diff] nearest creature 0x%08X (%.0f away)\n", near, sqrtf(best));
    who = near;
}

#define GAME_MODE_PLAY 2u
static bool g_insanity_found;
static int player_insanity_effect(CPUState* cpu, u32* state);

// ED_MODE_LOG=1 (testing): each change of the game's mode (PAL: the word at
// r13-26240; the main loop runs the mode table's function for it each frame).
static u32 game_effects_ready(CPUState* cpu, u32 count, u32 level);

static void log_game_mode(CPUState* cpu) {
    static int on = -1;
    static u32 was = 0xFFFFFFFFu;
    if (on < 0)
        on = getenv("ED_MODE_LOG") != NULL;
    if (!on || !sda_ready(cpu))
        return;
    static u32 queued_was = 0xFFFFFFFFu;
    const u32 mode = mem_read32(cpu, cpu->gpr[13] - ed_sda(26240u));
    const u32 queued = mem_read32(cpu, cpu->gpr[13] - ed_sda(24244u));
    if (mode != was || queued != queued_was)
        fprintf(stderr, "[mode] %u -> %u (requested %u, back to %u, after loading %u) at frame %llu\n", was, mode,
                mem_read32(cpu, cpu->gpr[13] - ed_sda(26188u)), mem_read32(cpu, cpu->gpr[13] - ed_sda(26244u)), queued,
                (unsigned long long)(cpu->timebase / 675000ull));
    was = mode;
    queued_was = queued;
    static int effect_was = -2;
    static u32 state_was;
    u32 state = 0;
    const int effect = mode == GAME_MODE_PLAY && g_insanity_found ? player_insanity_effect(cpu, &state) : effect_was;
    if (effect != effect_was || state != state_was)
        fprintf(stderr, "[mode] insanity effect %d (stage %u) at frame %llu\n", effect, state,
                (unsigned long long)(cpu->timebase / 675000ull));
    if (effect_was == -2 && mode == GAME_MODE_PLAY && g_insanity_found)
        fprintf(stderr, "[mode] the game's effects ready at sanity level 0/1/2/3: %u/%u/%u/%u\n",
                game_effects_ready(cpu, 44u, 0u), game_effects_ready(cpu, 44u, 1u), game_effects_ready(cpu, 44u, 2u),
                game_effects_ready(cpu, 44u, 3u));
    effect_was = effect;
    state_was = state;
}

// The insanity effects that take over the screen (the quote of a restart,
// and five more) are game modes, as play is: the main loop switches to the
// mode requested at r13-26188 (PAL; the game's own request is stw r3,
// -26188(r13) at 0x80018808), starting it with the mode table's first
// function (0x80238810: start, run per mode), and the effect returns to the
// mode it came from when it is done. Play is mode 2; the screen effects are
// 7, 8, 10, 11, 12 and 13, all started by 0x80112D98 (the language's
// UInsane.cmp). hle_play_insanity(mode) asks for one at the next pad read,
// from play only. ED_INSANITY_TEST=mode,after: the same, `after` pad reads in.
static volatile int g_insanity_request = -1;

static void request_insanity(CPUState* cpu) {
    static int test_mode = -2, test_after;
    if (test_mode == -2) {
        test_mode = -1;
        const char* t = getenv("ED_INSANITY_TEST");
        if (t != NULL && sscanf(t, "%d,%d", &test_mode, &test_after) < 2)
            test_mode = -1;
    }
    if (test_mode >= 0 && test_after-- <= 0) {
        g_insanity_request = test_mode;
        test_mode = -1;
    }
    const int mode = g_insanity_request;
    if (mode < 0 || !g_insanity_found || !sda_ready(cpu))
        return;
    g_insanity_request = -1;
    if (mem_read32(cpu, cpu->gpr[13] - ed_sda(26240u)) != GAME_MODE_PLAY) {
        fprintf(stderr, "[debug] insanity effect %d: not in play\n", mode);
        return;
    }
    mem_write32(cpu, cpu->gpr[13] - ed_sda(26188u), (u32)mode);
    fprintf(stderr, "[debug] insanity effect: mode %d\n", mode);
}

// The game's own insanity test mode, left in by its makers (PAL): a master
// word at r13-24632 that nothing sets, and a list of 44 words at 0x8024DFC8,
// one per effect. With the master on, sanity counts as gone (0x80069B94
// returns 6) and effects come readily (0x80069BF0, 0x8006ECEC); the random
// pick (0x800697C0) takes the first effect whose word is set (0x8006DB68),
// when the place has it. Effects by the game's names for them (each start
// function, table 0x80243D8C, copies its name in): 1 Bleeding Walls, 4 TV Shut
// Off, 5 Blood Pool Ceiling Drip, 6 Target Marker, 7 Attack Camera, 8 Horror
// Cam Shake, 9 Ammo Pickup, 10 Locked in Room, 11 Blood Bath, 12 Edwards Ghost
// Cine, 13 Timeline Visitation, 14 Bug Crawl, 15 To be Continued, 16 Enemy One
// Hit Kill, 17 Head of Shakespeare, 18 Helpless Battle, 19 Illusions of
// Grandeur, 20 Empty Inventory, 21 Phantom Creatures, 22 Walk On Ceiling, 23
// Zombie, 24 TV Mute, 25 TV Video, 26 Game Reset, 27 Save/Erase Game, 28 Blue
// Screen Of Death, 29 Controller Not found, 30 Alex Phone Call, 31 TV Volume,
// 32 Shrink Player, 33 Expand Player, 34 Max Shoot Self, 35 Sinking Feeling,
// 36 Spell Cast Bust, 38 Footstep Trail (0, 2, 3, 37, 39-43 none).
// ED_INSANITY_FORCE=N (testing): the test mode on, with N.
#define INSANITY_TEST_MODE 24632u
#define INSANITY_FORCE_LIST 0x8024DFC8u
#define INSANITY_EFFECTS 44u
static int g_insanity_force = -1;

static int g_insanity_once = -1;      // hle_play_game_insanity: until it starts
static unsigned g_insanity_once_reads;
static volatile bool g_insanity_recovered;  // hle_insanity_recovered: her line next
// The game's mode at the last pad read (2 play, 12 "This isn't happening!"),
// -1 before the game is up: insanity.cpp keeps a screen covered until 12.
static volatile int g_game_mode_now = -1;

static int player_insanity_effect(CPUState* cpu, u32* state);

static void force_insanity(CPUState* cpu) {
    if (!sda_ready(cpu))
        return;
    g_game_mode_now = (int)mem_read32(cpu, cpu->gpr[13] - ed_sda(26240u));
    // After one of ours: "This isn't happening!", as after the game's own
    // (play asks for mode 12 while r13-24140 is set: 0x80113DEC, 0x80113E04).
    // Play drops the request when it cannot have it at once (in a fight, above
    // half sanity...), so it is asked again at each pad read until mode 12
    // comes, for ten seconds.
    static unsigned line_reads;
    if (g_insanity_recovered) {
        g_insanity_recovered = false;
        line_reads = 600u;
    }
    if (line_reads != 0u) {
        if (g_game_mode_now == 12) {
            line_reads = 0u;
        } else if (--line_reads == 0u) {
            u32 level = 0;
            hle_guest_call(cpu, ed_at(0x80068EA8u), NULL, 0, 0.0, &level);
            fprintf(stderr, "[insanity] \"This isn't happening!\" not had in ten seconds (sanity level %u)\n", level);
        } else {
            mem_write32(cpu, cpu->gpr[13] - ed_sda(24140u), 1u);
        }
    }
    int effect = g_insanity_force;
    if (effect < 0 && g_insanity_once >= 0) {
        // On until the player has it (or ten seconds of pad reads), then off.
        u32 state = 0;
        if (player_insanity_effect(cpu, &state) == g_insanity_once || ++g_insanity_once_reads > 600u) {
            fprintf(stderr, "[debug] the game's insanity effect %d: %s\n", g_insanity_once,
                    g_insanity_once_reads > 600u ? "not here" : "started");
            g_insanity_once = -1;
            mem_write32(cpu, cpu->gpr[13] - ed_sda(INSANITY_TEST_MODE), 0u);
            for (u32 i = 0; i < INSANITY_EFFECTS; i++)
                mem_write32(cpu, ed_at(INSANITY_FORCE_LIST) + 4u * i, 0u);
            return;
        }
        effect = g_insanity_once;
    }
    if (effect < 0)
        return;
    mem_write32(cpu, cpu->gpr[13] - ed_sda(INSANITY_TEST_MODE), 1u);
    for (u32 i = 0; i < INSANITY_EFFECTS; i++)
        mem_write32(cpu, ed_at(INSANITY_FORCE_LIST) + 4u * i, i == (u32)effect ? 1u : 0u);
}

void hle_insanity_recovered(void) { g_insanity_recovered = true; }

int hle_game_mode(void) { return g_game_mode_now; }

// One of the game's effects now (the debug menu): its test mode with it
// forced, until the player has it.
void hle_play_game_insanity(int effect) {
    if (effect <= 0 || effect >= (int)INSANITY_EFFECTS || !g_insanity_found)
        return;
    g_insanity_once = effect;
    g_insanity_once_reads = 0;
}

#ifdef ED_AURORA
// The game rolls an insanity effect: 0x800697C0(count, level) returns the
// record picked, or 0 for none. Some rolls go to the recomp's own effects
// (insanity.cpp): the game is told none, and one of ours is armed. Only a
// roll the game would have had an effect for: one of its first `count`
// records ready (stage 3, +10), not spent (+24 bit 3) and of a tier (+4) the
// sanity level allows. Ours stand in for some of the game's, never add to
// them (once its effects are spent, most of its rolls come to nothing).
static u32 game_effects_ready(CPUState* cpu, u32 count, u32 level) {
    const u32 records = mem_read32(cpu, cpu->gpr[13] - ed_sda(25476u));
    u32 ready = 0;
    for (u32 i = 0; i < count && i < INSANITY_EFFECTS && guest_ram_range_valid(cpu, records + 36u * i, 36u); i++) {
        const u32 record = records + 36u * i;
        if (mem_read16(cpu, record + 10u) == 3u && (mem_read32(cpu, record + 24u) & 8u) == 0u &&
            mem_read8(cpu, record + 4u) <= level)
            ready++;
    }
    return ready;
}

static void hle_insanity_roll(CPUState* cpu) {
    g_hle_passthrough = true;
    if (g_insanity_force >= 0 || g_insanity_once >= 0 || !sda_ready(cpu))
        return;
    const u32 count = cpu->gpr[3] & 0xFFu, level = cpu->gpr[4] & 0xFFu;
    const u32 ready = game_effects_ready(cpu, count, level);
    if (getenv("ED_MODE_LOG") != NULL)
        fprintf(stderr, "[insanity] the game rolls at sanity level %u: %u of its %u effects ready\n", level, ready, count);
    if (ready == 0u || !insanity_take_roll((int)level))
        return;
    g_hle_passthrough = false;
    cpu->gpr[3] = 0u;
}
#endif

// The player's insanity effect (the record the Start press reads, 0x80006CDC):
// its number, and in *state its stage (3 ready, 4 running, 5 waiting), or -1.
static int player_insanity_effect(CPUState* cpu, u32* state) {
    u32 r = 0, character = 0, holder = 0;
    if (!hle_guest_call(cpu, ed_at(0x801F6310u), NULL, 0, 0.0, &r) || r == 0u)
        return -1;
    const u32 args[] = {r, 32u};
    if (!hle_guest_call(cpu, ed_at(0x801F8FD8u), args, 2, 0.0, &character) || character == 0u)
        return -1;
    if (!hle_guest_call(cpu, ed_at(0x8006A4A8u), &character, 1, 0.0, &holder) || !guest_ram_range_valid(cpu, holder + 4u, 4u))
        return -1;
    const u32 record = mem_read32(cpu, holder + 4u);
    if (!guest_ram_range_valid(cpu, record, 12u))
        return -1;
    *state = mem_read16(cpu, record + 10u);
    return (int)mem_read32(cpu, record);
}

// ED_INSANITY_SWAP=mode (testing): whichever insanity screen the game asks
// for, this one plays instead. Done where the main loop takes the request
// (0x80018728, each frame), so it is the game's own start of a screen.
static int g_insanity_swap = -1;

static bool insanity_screen(u32 mode) { return mode == 7u || mode == 8u || (mode >= 10u && mode <= 13u); }

static void hle_mode_switch(CPUState* cpu) {
    g_hle_passthrough = true;
    const u32 asked = mem_read32(cpu, cpu->gpr[13] - ed_sda(26188u));
    if (g_insanity_swap < 0 || asked == (u32)g_insanity_swap || !insanity_screen(asked) ||
        asked == mem_read32(cpu, cpu->gpr[13] - ed_sda(26240u)))
        return;
    mem_write32(cpu, cpu->gpr[13] - ed_sda(26188u), (u32)g_insanity_swap);
    fprintf(stderr, "[debug] insanity screen %u asked for: %d instead\n", asked, g_insanity_swap);
}

// ED_SOUND_LOG=1 (testing): every sound the game starts, with who asked: the
// game's 2D (id, volume), 3D and character-event sounds, its streams
// (0x801A4884: /audio/stream/NNNN, as level scripts' fn126 and placed room
// sounds play them), and MusyX under them (sndFXStartEx, synthFXStart and
// synthStartSound ids; AddEmitter, under every 3D sound, its fx id in r7),
// each with the frame and the return addresses up the stack.
static void log_sound(CPUState* cpu, const char* kind, u32 id) {
    u32 chain[4] = {cpu->lr, 0, 0, 0};
    u32 sp = cpu->gpr[1];
    for (int i = 1; i < 4 && guest_ram_range_valid(cpu, sp, 4u); i++) {
        sp = mem_read32(cpu, sp);
        if (!guest_ram_range_valid(cpu, sp + 4u, 4u))
            break;
        chain[i] = mem_read32(cpu, sp + 4u);
    }
    fprintf(stderr, "[sound] frame %llu %s %u (r3 0x%X r4 0x%X r5 0x%X r6 0x%X r7 0x%X) from 0x%08X < 0x%08X < 0x%08X < 0x%08X\n",
            (unsigned long long)(cpu->timebase / 675000ull), kind, id, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5],
            cpu->gpr[6], cpu->gpr[7], chain[0], chain[1], chain[2], chain[3]);
}
static void log_sound_2d(CPUState* cpu) { log_sound(cpu, "2d", cpu->gpr[3]); }
static void log_sound_3d(CPUState* cpu) { log_sound(cpu, "3d", cpu->gpr[3]); }
static void log_sound_event(CPUState* cpu) { log_sound(cpu, "event", cpu->gpr[4]); }
static void log_sound_fx(CPUState* cpu) { log_sound(cpu, "fx", cpu->gpr[3] & 0xFFFFu); }
static void log_sound_emitter(CPUState* cpu) { log_sound(cpu, "emitter", cpu->gpr[7] & 0xFFFFu); }
static void log_sound_synth_fx(CPUState* cpu) { log_sound(cpu, "synthfx", cpu->gpr[3] & 0xFFFFu); }
static void log_sound_synth(CPUState* cpu) { log_sound(cpu, "synth", cpu->gpr[3] & 0xFFFFu); }
static void log_sound_voice(CPUState* cpu) { log_sound(cpu, "voice", cpu->gpr[3] & 0xFFFFu); }

static void install_sound_log(CPUState* cpu) {
    if (getenv("ED_SOUND_LOG") == NULL || strcmp(ED_GAME_ID, "GEDP01") != 0)
        return;
    static const struct {
        u32 address;
        void (*notify)(CPUState*);
    } kSounds[] = {{0x8019DB90u, log_sound_2d},    {0x8019F104u, log_sound_3d},      {0x800ABC34u, log_sound_event},
                   {0x801AD078u, log_sound_fx},    {0x801BD348u, log_sound_emitter},
                   {0x801ABFB8u, log_sound_synth_fx}, {0x801AA6C0u, log_sound_synth}, {0x801A4884u, log_sound_voice}};
    for (size_t i = 0; i < sizeof kSounds / sizeof kSounds[0]; i++) {
        HleDispatchEntry* entry = hle_dispatch_entry(kSounds[i].address);
        if (entry != NULL && entry->intercept == NULL && entry->notify == NULL)
            entry->notify = kSounds[i].notify;
        else
            fprintf(stderr, "[sound] 0x%08X not watched\n", kSounds[i].address);
    }
}

// Sounds from the controller's speaker (pad_sound.c), at the game's stream
// start, 0x801A4884(stream, volume, ...): the door knock, stream 14, as the
// level scripts' fn126 (each door's, at the door) and fn114 (one, flat) start
// it, and the muttering, 595-599, and the voice on the phone, 479, as the
// character sounds start them (event 61; the script's ed64(0, 479, ...)). The
// knock is then not started (-1, a voice both scripts ignore); the others
// are, silent, as the character's voice keeps its handle for the game to
// time what follows by.
#define VOICE_START 0x801A4884u
#define VOICE_FROM_FN126 0x80165178u
#define VOICE_FROM_FN114 0x80164F34u
#define VOICE_FROM_CHARACTER 0x800ABEB8u

static void hle_voice_start(CPUState* cpu) {
    g_hle_passthrough = true;
    const u32 stream = cpu->gpr[3] & 0xFFFFu;
    const bool knock = stream == 14u && (cpu->lr == ed_at(VOICE_FROM_FN126) || cpu->lr == ed_at(VOICE_FROM_FN114));
    const bool mutter =
        ((stream >= 595u && stream <= 599u) || stream == 479u) && cpu->lr == ed_at(VOICE_FROM_CHARACTER);
    if ((!knock && !mutter) || !pad_sound_stream(stream, cpu->gpr[4] & 0xFFu))
        return;
    if (mutter) {
        cpu->gpr[4] = 0u;
        return;
    }
    g_hle_passthrough = false;
    cpu->gpr[3] = 0xFFFFFFFFu;
}

// Installed with the other hooks, before main reads the sounds from the disc
// (pad_sound_init comes after hle_install): where a controller's speaker can
// be reached at all, then, and each start asks pad_sound_stream.
static void install_pad_sound(CPUState* cpu) {
#if !defined(__PROSPERO__)
    if (!pad_sound_available())
        return;
#endif
    HleDispatchEntry* entry = ed_at(VOICE_START) != 0u ? hle_dispatch_entry(ed_at(VOICE_START)) : NULL;
    if (entry != NULL && entry->intercept == NULL && entry->notify == NULL &&
        ed_code_is(cpu, VOICE_START, 0x9421FFC0u) && ed_code_is(cpu, VOICE_FROM_FN126 - 4u, 0x4803F711u) &&
        ed_code_is(cpu, VOICE_FROM_CHARACTER - 4u, 0x480F89D1u))
        entry->intercept = hle_voice_start;
    else
        fprintf(stderr, "[pad sound] the game's stream start not found: these sounds stay on the TV\n");
}

// The player's cast, for the light bar (controls.cpp): 0x801C54C0 is given
// the spell's word as they begin one and 0 as it ends. Its alignment is the
// one bit set in the word's low four (1 Chattur'gha, 2 Ulyaoth, 4 Xel'lotath,
// 8 Mantorok), numbered 1-4 as the game's 0x801C7A98 numbers them.
#define CAST_SPELL 0x801C54C0u
#define SPELL_ALIGNMENT 0x801C7A98u

static void note_cast(CPUState* cpu) {
    const u32 bit = cpu->gpr[3] & 15u;
    controls_set_cast_alignment(bit == 1u ? 1 : bit == 2u ? 2 : bit == 4u ? 3 : bit == 8u ? 4 : 0);
}

static void install_cast_light(CPUState* cpu) {
    HleDispatchEntry* entry = ed_at(CAST_SPELL) != 0u ? hle_dispatch_entry(ed_at(CAST_SPELL)) : NULL;
    if (entry != NULL && entry->intercept == NULL && entry->notify == NULL &&
        ed_code_is(cpu, CAST_SPELL, 0x9421FFF0u) && ed_code_is(cpu, SPELL_ALIGNMENT, 0x5460073Eu))
        entry->notify = note_cast;
    else
        fprintf(stderr, "[controls] the game's spell cast not found: no light bar for spells\n");
}

static void find_insanity(CPUState* cpu) {
    install_pad_sound(cpu);
    install_cast_light(cpu);
    install_sound_log(cpu);
    const u32 table = ed_at(0x80238810u), screens = ed_at(0x80112D98u);
    if (!ed_code_is(cpu, 0x80018808u, 0x906D99B4u) || !ed_code_is(cpu, 0x8001880Cu, 0x4E800020u) || table == 0u ||
        screens == 0u || mem_read32(cpu, table + 7u * 8u) != screens || mem_read32(cpu, table + 13u * 8u) != screens) {
        fprintf(stderr, "[debug] the game's insanity screens not found\n");
        return;
    }
    g_insanity_found = true;
    const char* force = getenv("ED_INSANITY_FORCE");
    if (force != NULL && atoi(force) > 0 && atoi(force) < (int)INSANITY_EFFECTS &&
        ed_code_is(cpu, 0x8006DB70u, 0x3C608025u) && ed_code_is(cpu, 0x8006DB80u, 0x3883DFC8u) &&
        ed_code_is(cpu, 0x80069844u, 0x800D9FC8u)) {
        g_insanity_force = atoi(force);
        fprintf(stderr, "[debug] the game's insanity test mode, effect %d\n", g_insanity_force);
    }
#ifdef ED_AURORA
    HleDispatchEntry* roll = ed_at(0x800697C0u) != 0u ? hle_dispatch_entry(ed_at(0x800697C0u)) : NULL;
    if (roll != NULL && roll->intercept == NULL && roll->notify == NULL && ed_code_is(cpu, 0x800697C0u, 0x9421FFC0u) &&
        ed_code_is(cpu, 0x800697ECu, 0x80CD9C7Cu))
        roll->intercept = hle_insanity_roll;
    else
        fprintf(stderr, "[debug] the game's insanity roll not found: the recomp's effects stay off\n");
#endif
    const char* swap = getenv("ED_INSANITY_SWAP");
    HleDispatchEntry* entry = ed_at(0x80018728u) != 0u ? hle_dispatch_entry(ed_at(0x80018728u)) : NULL;
    if (swap != NULL && insanity_screen((u32)atoi(swap)) && entry != NULL && entry->intercept == NULL &&
        entry->notify == NULL && ed_code_is(cpu, 0x80018734u, 0x806D9980u) && ed_code_is(cpu, 0x80018738u, 0x808D99B4u)) {
        g_insanity_swap = atoi(swap);
        entry->intercept = hle_mode_switch;
        fprintf(stderr, "[debug] insanity screens: %d plays in place of each\n", g_insanity_swap);
    }
}

bool hle_insanity_available(void) { return g_insanity_found; }
void hle_play_insanity(int mode) { g_insanity_request = mode; }

// ED_SOUND_PLAY=id,id,... (testing): each sound alone through the game's 2D
// sound (0x8019DB90(id, volume 127)), three seconds apart from the tenth.
static void play_test_sounds(CPUState* cpu) {
    static const char* list;
    static unsigned long long start;
    static bool read;
    if (!read) {
        read = true;
        list = getenv("ED_SOUND_PLAY");
        start = cpu->timebase / 675000ull;
    }
    if (list == NULL || *list == '\0')
        return;
    const unsigned long long frame = cpu->timebase / 675000ull;
    static int played;
    if (frame < start + 600u + 180u * (unsigned)played)
        return;
    const u32 args[] = {(u32)strtoul(list, NULL, 10), 127u};
    u32 r = 0;
    const bool ok = hle_guest_call(cpu, 0x8019DB90u, args, 2, 0.0, &r);
    fprintf(stderr, "[sound] test %u at %.2f s%s\n", args[0], (double)(frame - start) / 60.0, ok ? "" : " (call failed)");
    played++;
    const char* next = strchr(list, ',');
    list = next != NULL ? next + 1 : "";
}

static void hold_stats(CPUState* cpu) {
    play_test_sounds(cpu);
    force_insanity(cpu);
    log_game_mode(cpu);
    request_insanity(cpu);
    diff_nearest(cpu);
    watch_health(cpu);
    hold_invincible(cpu);
    if (g_sanity_mode == 0 && !g_infinite_magick && !g_infinite_stamina)
        return;
    const u32 character = player_character(cpu);
    if (character == 0u)
        return;
    if (g_sanity_mode != 0)
        hold_stat(cpu, character, STAT_SANITY, g_sanity_offset, g_sanity_mode == 1 ? -1 : 0);
    if (g_infinite_magick)
        hold_stat(cpu, character, STAT_MAGICK, g_magick_offset, -1);
    if (g_infinite_stamina)
        hold_stat(cpu, character, STAT_STAMINA, g_stamina_offset, -1);
}

// ED_STAT_LOG=1 (testing): each call of the game's stat setter.
static void log_set_stat(CPUState* cpu) {
    fprintf(stderr, "[stat] 0x%08X stat %d = %d (from 0x%08X)\n", cpu->gpr[3], (int)cpu->gpr[4], (s16)cpu->gpr[5],
            cpu->lr);
}

// The setter (PAL, USA) and the game's search for a character, beside the
// health setter (find_health_setter): stwu ... lwz r3, 4(r3) (the first) ...
// lwz r0, 52(r3); cmplw r0, r31 ... lwz r3, 4(r3) (the next). In the setter,
// each stat's store follows the block's load (lwz r3, block(r31); sth r28,
// stat(r3)), and the clamp before them asks the game's maximum (bl most).
static void find_sanity(CPUState* cpu) {
    const u32 fn = ed_at(0x800354F8u);
    const u32 search = ed_at(0x801F6344u);
    const u32 actor_bl = mem_read32(cpu, fn + 0x30u);
    const u32 actor = fn + 0x30u + (u32)(((s32)(actor_bl << 6)) >> 6 & ~3);
    const u32 block = mem_read32(cpu, fn + 0x1FCu), store = mem_read32(cpu, fn + 0x200u);
    const u32 magick_block = mem_read32(cpu, fn + 0x210u), magick = mem_read32(cpu, fn + 0x214u);
    const u32 stamina_block = mem_read32(cpu, fn + 0x144u), stamina = mem_read32(cpu, fn + 0x148u);
    const u32 most_bl = mem_read32(cpu, fn + 0x16Cu);
    const u32 list_bl = mem_read32(cpu, search + 0x14u);
    const u32 list = search + 0x14u + (u32)(((s32)(list_bl << 6)) >> 6 & ~3);
    const u32 head = mem_read32(cpu, list + 0x0Cu);
    if (!g_health_found || mem_read32(cpu, fn) != 0x9421FFD0u || (actor_bl & 0xFC000003u) != 0x48000001u ||
        (mem_read32(cpu, actor) >> 16) != 0x8063u || mem_read32(cpu, actor + 4u) != 0x4E800020u ||
        (block >> 16) != 0x807Fu || (store >> 16) != 0xB383u || magick_block != block ||
        (magick >> 16) != 0xB383u || stamina_block != block || (stamina >> 16) != 0xB383u ||
        (most_bl & 0xFC000003u) != 0x48000001u || (list_bl & 0xFC000003u) != 0x48000001u ||
        mem_read32(cpu, search + 0x18u) != 0x80630004u || mem_read32(cpu, search + 0x20u) != 0x80030034u ||
        mem_read32(cpu, search + 0x24u) != 0x7C00F840u || mem_read32(cpu, search + 0x30u) != 0x80630004u ||
        (head >> 16) != 0x806Du || mem_read32(cpu, list + 0x10u) != 0x4E800020u) {
        fprintf(stderr, "[debug] the game's sanity not found: no Sanity, magick or stamina cheats\n");
        return;
    }
    g_sanity_actor_offset = (s16)(mem_read32(cpu, actor) & 0xFFFFu);
    g_sanity_block_offset = (s16)(block & 0xFFFFu);
    g_sanity_offset = (s16)(store & 0xFFFFu);
    g_magick_offset = (s16)(magick & 0xFFFFu);
    g_stamina_offset = (s16)(stamina & 0xFFFFu);
    g_max_stat_fn = fn + 0x16Cu + (u32)(((s32)(most_bl << 6)) >> 6 & ~3);
    g_character_list_offset = (s16)(head & 0xFFFFu);
    g_sanity_found = true;
    if (getenv("ED_STAT_LOG") != NULL) {
        HleDispatchEntry* entry = hle_dispatch_entry(fn);
        if (entry != NULL && entry->notify == NULL)
            entry->notify = log_set_stat;
    }
}

void hle_set_sanity_mode(int mode) {
    if (mode != g_sanity_mode)
        fprintf(stderr, "[debug] sanity %s\n", mode == 1 ? "always full" : mode == 2 ? "always empty" : "the game's");
    g_sanity_mode = g_sanity_found && mode >= 0 && mode <= 2 ? mode : 0;
}

int hle_sanity_mode(void) { return g_sanity_mode; }
bool hle_stats_available(void) { return g_sanity_found; }

void hle_set_infinite_magick(bool on) {
    if (on != g_infinite_magick)
        fprintf(stderr, "[debug] infinite magick %s\n", on ? "on" : "off");
    g_infinite_magick = on && g_sanity_found;
}

bool hle_infinite_magick(void) { return g_infinite_magick; }

void hle_set_infinite_stamina(bool on) {
    if (on != g_infinite_stamina)
        fprintf(stderr, "[debug] infinite stamina %s\n", on ? "on" : "off");
    g_infinite_stamina = on && g_sanity_found;
}

bool hle_infinite_stamina(void) { return g_infinite_stamina; }

// The debug menu's Unlimited ammo: every count of a thing the player carries
// (rounds, and anything else counted) is set by one function, fn(item,
// count), as a halfword in the item's data (+68), or a byte (+74) for the
// kind whose first word is 16 (bl kind; lwz r3, 4(r31); sth r31, 68(r3) ...
// stb r31, 74(r3)). A lower count becomes the count it has; a higher one (a
// pickup) still goes in.
static bool g_unlimited_ammo;
static bool g_count_found;
static u32 g_count_fn;
static unsigned g_count_kept;

static void hle_set_count(CPUState* cpu) {
    static int log = -1;
    if (log < 0)
        log = getenv("ED_STAT_LOG") != NULL;
    g_hle_passthrough = true;
    if (log)
        fprintf(stderr, "[stat] item 0x%08X count = %u (from 0x%08X)\n", cpu->gpr[3], cpu->gpr[4], cpu->lr);
    if (!g_unlimited_ammo)
        return;
    const u32 data = mem_read32(cpu, cpu->gpr[3] + 4u);
    if (!guest_ram_range_valid(cpu, cpu->gpr[3], 8u) || !guest_ram_range_valid(cpu, data, 76u))
        return;
    const bool byte = mem_read32(cpu, data) == 16u;
    const u32 has = byte ? mem_read8(cpu, data + 74u) : mem_read16(cpu, data + 68u);
    const u32 wanted = byte ? (cpu->gpr[4] & 0xFFu) : (cpu->gpr[4] & 0xFFFFu);
    if (wanted >= has)
        return;
    cpu->gpr[4] = has;
    if (g_count_kept++ % 50u == 0u)
        fprintf(stderr, "[debug] unlimited ammo: count stays at %u (the game set %u; %u so far)\n", has, wanted,
                g_count_kept);
}

static void find_count_setter(CPUState* cpu) {
    // Its helpers' layout round it is the same on the USA disc (offsets from fn).
    const u32 fn = ed_at(0x80150990u), data = ed_at(0x80150814u);
    HleDispatchEntry* entry = fn != 0u ? hle_dispatch_entry(fn) : NULL;
    if (fn == 0u || data == 0u || mem_read32(cpu, fn) != 0x9421FFF0u ||
        mem_read32(cpu, fn + 0x1Cu) != 0x4BFFFE75u || mem_read32(cpu, fn + 0x30u) != 0xB3E30044u ||
        mem_read32(cpu, fn + 0x3Cu) != 0x9BE3004Au || mem_read32(cpu, data + 0x18u) != 0x4BFFFFE9u ||
        mem_read32(cpu, data) != 0x80630004u || mem_read32(cpu, data + 4u) != 0x80630000u ||
        entry == NULL || entry->intercept != NULL || entry->notify != NULL) {
        fprintf(stderr, "[debug] the game's item counts not found: no Unlimited ammo\n");
        return;
    }
    entry->intercept = hle_set_count;
    g_count_fn = fn;
    g_count_found = true;
}

void hle_set_unlimited_ammo(bool on) {
    if (on != g_unlimited_ammo)
        fprintf(stderr, "[debug] unlimited ammo %s\n", on ? "on" : "off");
    g_unlimited_ammo = on && g_count_found;
}

bool hle_unlimited_ammo(void) { return g_unlimited_ammo; }
bool hle_unlimited_ammo_available(void) { return g_count_found; }

// The game's own debug displays, left in the European disc (The Cutting Room
// Floor lists them): 32-bit words beside the widescreen word, each read every
// frame, 1 = shown, all 0 at boot. One at a time: several together have
// crashed the game. These drew in the foyer or the temples; the list's others
// (collision, portals, sky, spawn points, force fields...) drew nothing there,
// and its performance graph reads 0 for every time here. The stamina meter, a
// word of the same block, has a row of its own. Found by the one read of the
// meter's word (lwz r0, meter(r13), before its draw).
typedef struct {
    const char* name;
    u32 address;
} DebugView;
static const DebugView kDebugViews[] = {
    {"Safe frame", 0x8061F394u},        {"Regions", 0x8061F36Cu},         {"Geometry", 0x8061F3B4u},
    {"Lighting", 0x8061F370u},          {"AI objects", 0x8061F37Cu},      {"Character vectors", 0x8061F3DCu},
    {"Character radius", 0x8061F3D0u},  {"Object radius", 0x8061F3D4u},   {"Sound sources", 0x8061F358u},
    {"Textures", 0x8061F35Cu},          {"Vertices", 0x8061F364u},
};
#define DEBUG_VIEW_COUNT ((int)(sizeof kDebugViews / sizeof kDebugViews[0]))
#define STAMINA_METER 0x8061F3D8u
static bool g_debug_flags_found;
static int g_debug_view, g_debug_view_shown;  // 0 none, else 1 + the view
static bool g_stamina_meter, g_stamina_meter_shown;

// Each pad read: the chosen ones on (a state load clears them), and the one
// just left off.
static void apply_debug_views(CPUState* cpu) {
    if (!g_debug_flags_found || !sda_ready(cpu))
        return;
    if (g_debug_view != g_debug_view_shown && g_debug_view_shown != 0)
        mem_write32(cpu, ed_at(kDebugViews[g_debug_view_shown - 1].address), 0u);
    if (g_debug_view != 0 && mem_read32(cpu, ed_at(kDebugViews[g_debug_view - 1].address)) != 1u)
        mem_write32(cpu, ed_at(kDebugViews[g_debug_view - 1].address), 1u);
    g_debug_view_shown = g_debug_view;
    if (g_stamina_meter || g_stamina_meter_shown)
        if (mem_read32(cpu, ed_at(STAMINA_METER)) != (g_stamina_meter ? 1u : 0u))
            mem_write32(cpu, ed_at(STAMINA_METER), g_stamina_meter ? 1u : 0u);
    g_stamina_meter_shown = g_stamina_meter;
}

// The meter's draw (PAL): lwz r0, -24648(r13) (0x8061F3D8 with r13 at
// 0x80625420); cmpwi r0, 0; beq; bl draw.
static void find_debug_views(CPUState* cpu) {
    if (!ed_code_is(cpu, 0x80028314u, 0x800D9FB8u) || !ed_code_is(cpu, 0x80028318u, 0x2C000000u) ||
        ed_at(0x80028320u) == 0u || (mem_read32(cpu, ed_at(0x80028320u)) & 0xFC000003u) != 0x48000001u ||
        ed_at(STAMINA_METER) - ED_GUEST_R13 != (u32)(s32)(s16)(mem_read32(cpu, ed_at(0x80028314u)) & 0xFFFFu)) {
        fprintf(stderr, "[debug] the game's debug displays not found: no Stamina meter or Debug view\n");
        return;
    }
    g_debug_flags_found = true;
}

bool hle_debug_views_available(void) { return g_debug_flags_found; }
int hle_debug_view_count(void) { return DEBUG_VIEW_COUNT; }
const char* hle_debug_view_name(int view) {
    return view >= 1 && view <= DEBUG_VIEW_COUNT ? kDebugViews[view - 1].name : "Off";
}
void hle_set_debug_view(int view) {
    g_debug_view = g_debug_flags_found && view >= 1 && view <= DEBUG_VIEW_COUNT ? view : 0;
    fprintf(stderr, "[debug] debug view: %s\n", hle_debug_view_name(g_debug_view));
}
int hle_debug_view(void) { return g_debug_view; }
void hle_set_stamina_meter(bool on) {
    if (on != g_stamina_meter)
        fprintf(stderr, "[debug] stamina meter %s\n", on ? "on" : "off");
    g_stamina_meter = on && g_debug_flags_found;
}
bool hle_stamina_meter(void) { return g_stamina_meter; }

// The debug menu's Spawn enemy: one more of a creature already in the area,
// beside the player, made as the area loader makes them (0x80041868): a
// spawn record (init 0x80040E94: position, facing, type at +16, its model in
// the area's model list at +20, flags at +40), create (0x8003121C), then the
// room, register and add. The type, model and flags are copied from a
// creature of that type here, so its model is one the area has loaded (the
// game's own spawn helper, 0x8006D9B4, takes a model too and deletes the
// creature when it has none). The menu asks; the game's thread spawns at its
// next pad read. ED_SPAWN_TEST=type,after: the same, `after` pad reads in.
#define SPAWN_INIT 0x80040E94u
#define SPAWN_CREATE 0x8003121Cu
#define SPAWN_SET_ROOM 0x801F64C8u
#define SPAWN_REGISTER 0x801F5D18u
#define SPAWN_ADD 0x801DCB58u
#define SPAWN_DISTANCE 150.0f  // about 1.5 m
static volatile int g_spawn_request = -1;
static bool g_spawn_found;
static s16 g_spawn_room_offset;  // the player's room, at r13 + this

// The first living creature (class 2) of a type in the area, or 0.
static u32 creature_of_type(CPUState* cpu, int type) {
    if (!sda_ready(cpu))
        return 0u;
    u32 node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (!guest_ram_range_valid(cpu, node, 56u))
            return 0u;
        const u32 actor = mem_read32(cpu, node + (u32)(s32)g_sanity_actor_offset);
        const u32 stats = mem_read32(cpu, node + (u32)(s32)g_health_stats_offset);
        if (guest_ram_range_valid(cpu, actor, 160u) && guest_ram_range_valid(cpu, stats, 64u) &&
            mem_read8(cpu, actor + 158u) == 2u && (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset) > 0 &&
            (type < 0 || mem_read16(cpu, actor + 152u) == (u32)type))
            return node;
    }
    return 0u;
}

// Beside the player: ahead (the turn at player +44, as camera.c reads it),
// else the first of seven other directions whose way from the player is
// clear in the game's collision, else where the player stands.
static void spawn_place(CPUState* cpu, u32 player, float out[3]) {
    float at[3];
    for (int i = 0; i < 3; i++)
        out[i] = at[i] = guest_read_f32(cpu, player + (u32)i * 4u);
    const float qz = guest_read_f32(cpu, player + 52u), qw = guest_read_f32(cpu, player + 56u);
    const float facing = isfinite(qz) && isfinite(qw) ? 2.0f * atan2f(qz, qw) - 1.5707963f : 0.0f;
    static const float kTurns[8] = {0.0f, 0.785f, -0.785f, 1.571f, -1.571f, 2.356f, -2.356f, 3.142f};
    for (int i = 0; i < 8; i++) {
        const float a = facing + kTurns[i];
        const float from[3] = {at[0], at[1], at[2] + 60.0f};
        const float to[3] = {at[0] + cosf(a) * SPAWN_DISTANCE, at[1] + sinf(a) * SPAWN_DISTANCE, at[2] + 60.0f};
        float hit[3];
        if (!camera_collide(cpu, from, to, 30.0f, hit)) {
            out[0] = to[0];
            out[1] = to[1];
            return;
        }
    }
}

static void spawn_requested(CPUState* cpu) {
    static int test_type = -2, test_after;
    if (test_type == -2) {
        test_type = -1;
        const char* t = getenv("ED_SPAWN_TEST");
        if (t != NULL && sscanf(t, "%d,%d", &test_type, &test_after) < 2)
            test_type = -1;
    }
    if (test_type >= 0 && test_after-- <= 0) {
        g_spawn_request = test_type;
        test_type = -1;
    }
    const int type = g_spawn_request;
    if (type < 0 || !g_spawn_found)
        return;
    g_spawn_request = -1;
    const u32 like = creature_of_type(cpu, type);
    const u32 player = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_camera_player_offset);
    if (like == 0u || !guest_ram_range_valid(cpu, player, 64u)) {
        int types[16], counts[16];
        const int n = hle_area_creatures(types, counts, 16);
        fprintf(stderr, "[debug] spawn: no type %d here to copy (here:", type);
        for (int i = 0; i < n; i++)
            fprintf(stderr, " %d x%d", types[i], counts[i]);
        fprintf(stderr, ")\n");
        return;
    }
    // The record below the stack, above the frames the calls make.
    const u32 rec = (cpu->gpr[1] - 0x200u) & ~15u;
    u32 made = 0, ignore = 0;
    float at[3];
    spawn_place(cpu, player, at);
    if (!hle_guest_call(cpu, ed_at(SPAWN_INIT), &rec, 1, 0.0, &ignore))
        return;
    for (u32 i = 0; i < 3u; i++)
        guest_write_f32(cpu, rec + i * 4u, at[i]);
    mem_write32(cpu, rec + 16u, (u32)type);
    mem_write32(cpu, rec + 20u,
                (u32)(s32)(s16)mem_read16(cpu, mem_read32(cpu, like + (u32)(s32)g_sanity_actor_offset) + 154u));
    mem_write32(cpu, rec + 40u, mem_read32(cpu, like + 8u));
    if (!hle_guest_call(cpu, ed_at(SPAWN_CREATE), &rec, 1, 0.0, &made) || made == 0u) {
        fprintf(stderr, "[debug] spawn: the game made no type %d\n", type);
        return;
    }
    const u32 room_args[] = {made, mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_spawn_room_offset)};
    const u32 add_args[] = {1u, made};
    hle_guest_call(cpu, ed_at(SPAWN_SET_ROOM), room_args, 2, 0.0, &ignore);
    hle_guest_call(cpu, ed_at(SPAWN_REGISTER), &made, 1, 0.0, &ignore);
    hle_guest_call(cpu, ed_at(SPAWN_ADD), add_args, 2, 0.0, &ignore);
    fprintf(stderr, "[debug] spawned type %d (model %d, like 0x%08X) at %.0f %.0f %.0f: 0x%08X\n", type,
            (s32)mem_read32(cpu, rec + 20u), like, at[0], at[1], at[2], made);
}

// The calls, as the area loader makes them (PAL; the USA's are not known):
// the record's init stores -1 at +16 and the room from r13 at +44 (li r3,
// -1; li r4, 0; stw r3, 16(r31) ... lwz r3, room(r13); stw r3, 44(r31)).
static void find_spawn(CPUState* cpu) {
    // The init's layout is the same on the USA disc (offsets from it).
    const u32 init = ed_at(SPAWN_INIT);
    const u32 room = init != 0u ? mem_read32(cpu, init + 0x44u) : 0u;
    if (!g_sanity_found || init == 0u || mem_read32(cpu, init) != 0x9421FFF0u ||
        mem_read32(cpu, init + 0x28u) != 0x907F0010u || (room >> 16) != 0x806Du ||
        mem_read32(cpu, init + 0x48u) != 0x907F002Cu || !ed_code_is(cpu, SPAWN_CREATE, 0x9421FFE0u) ||
        !ed_code_is(cpu, SPAWN_SET_ROOM, 0x9421FFF0u) || !ed_code_is(cpu, SPAWN_REGISTER, 0x9421FFF0u) ||
        !ed_code_is(cpu, SPAWN_ADD, 0x9421FFF0u) || !ed_code_is(cpu, 0x80041868u, 0x4BFEF9B5u) ||
        !ed_code_is(cpu, 0x800418CCu, 0x481B444Du)) {
        fprintf(stderr, "[debug] the game's spawn not found: no Spawn enemy\n");
        return;
    }
    g_spawn_room_offset = (s16)(room & 0xFFFFu);
    g_spawn_found = true;
}

bool hle_spawn_available(void) { return g_spawn_found; }

// The player's room, 0 where it is not known.
static u32 player_room(CPUState* cpu) {
    return g_spawn_found && sda_ready(cpu) ? mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_spawn_room_offset) : 0u;
}
void hle_spawn(int type) { g_spawn_request = type; }

// The creature types alive in the area now (not the player), with how many
// of each: for the menu, while the game is paused.
int hle_area_creatures(int* types, int* counts, int max) {
    CPUState* cpu = &dolrecomp_cpu;
    int n = 0;
    if (!g_spawn_found || !sda_ready(cpu))
        return 0;
    u32 node = mem_read32(cpu, cpu->gpr[13] + (u32)(s32)g_character_list_offset);
    for (int i = 0; i < 1024 && guest_ram_range_valid(cpu, node, 8u); i++) {
        node = mem_read32(cpu, node + 4u);
        if (!guest_ram_range_valid(cpu, node, 56u))
            break;
        const u32 actor = mem_read32(cpu, node + (u32)(s32)g_sanity_actor_offset);
        const u32 stats = mem_read32(cpu, node + (u32)(s32)g_health_stats_offset);
        if (!guest_ram_range_valid(cpu, actor, 160u) || !guest_ram_range_valid(cpu, stats, 64u) ||
            mem_read8(cpu, actor + 158u) != 2u || (s16)mem_read16(cpu, stats + (u32)(s32)g_health_offset) <= 0)
            continue;
        const int type = (int)mem_read16(cpu, actor + 152u);
        int k = 0;
        while (k < n && types[k] != type)
            k++;
        if (k == n) {
            if (n == max)
                continue;
            types[n] = type;
            counts[n++] = 0;
        }
        counts[k]++;
    }
    return n;
}
#endif

// PAL: 60 Hz from the start, without the game's 50/60 Hz question. Booting in
// 50 Hz, the game asks at the quote screen when the console's TV takes 60 Hz
// (OSGetEuRgb60Mode, mislabelled OSGetProgressiveMode in the symbol map; the
// SRAM mmio.c serves always says so) and no answer is kept (a flag the game
// carries across its own resets). At that check (the call returning to
// 0x8001C038) this answers 60 as the game does: it keeps the answer and runs
// the game's switch to the 60 Hz render mode in the getter's place. The
// switch waits for the VI, so it runs in the game's thread (a tail call), not
// a host call.
#define PAL_EURGB60_GET 0x8020325Cu
#define PAL_SWITCH_TO_60HZ 0x801E3D6Cu
#define PAL_REFRESH_CHECK 0x8001C034u
static s16 g_refresh_chosen_offset;  // the kept answer, at r13 + this

// At boot, the game's graphics set-up (0x801E41F4, called from its start-up
// with the render mode) gets the 60 Hz mode and the values the start-up
// gives it when the game comes back from its own reset in 60 Hz (0x800185DC:
// the mode, two words and a float from the small data), and the answer is
// kept: the game starts in 60 Hz, with no switch (a flash) at the quote screen.
#define PAL_GRAPHICS_INIT 0x801E41F4u
#define PAL_MODE_50HZ 0x80301248u
#define PAL_MODE_60HZ 0x80301140u
static s16 g_refresh_word_offsets[3];  // -> 0, -> 0x10000, -> the float (r13)
static s16 g_refresh_float_source;     // the float, at r2 + this

static void hle_graphics_init(CPUState* cpu) {
    g_hle_passthrough = true;
    if ((cpu->lr != 0x800186C0u && cpu->lr != 0x800186D8u) || cpu->gpr[3] != PAL_MODE_50HZ)
        return;
    const u32 r13 = cpu->gpr[13];
    cpu->gpr[3] = PAL_MODE_60HZ;
    mem_write32(cpu, r13 + (u32)(s32)g_refresh_word_offsets[0], 0u);
    mem_write32(cpu, r13 + (u32)(s32)g_refresh_word_offsets[1], 0x10000u);
    mem_write32(cpu, r13 + (u32)(s32)g_refresh_word_offsets[2],
                mem_read32(cpu, cpu->gpr[2] + (u32)(s32)g_refresh_float_source));
    mem_write32(cpu, r13 + (u32)(s32)g_refresh_chosen_offset, 1u);
    fprintf(stderr, "[hle] starting in 60 Hz\n");
}

static void hle_eurgb60_get(CPUState* cpu) {
    const u32 chosen = cpu->gpr[13] + (u32)(s32)g_refresh_chosen_offset;
    if (cpu->lr != PAL_REFRESH_CHECK + 4u || mem_read32(cpu, chosen) != 0u) {
        g_hle_passthrough = true;
        return;
    }
    mem_write32(cpu, chosen, 1u);
    fprintf(stderr, "[hle] 60 Hz chosen (the 50/60 Hz question skipped)\n");
    cpu->pc = PAL_SWITCH_TO_60HZ;
    g_hle_tail_call = true;
}

static void find_refresh_prompt(CPUState* cpu) {
    if (strcmp(ED_GAME_ID, "GEDP01") != 0)
        return;
    // bl OSGetEuRgb60Mode at the check, the getter's lbz r0, 17(r31) (the
    // SRAM byte), and the check's lwz r0, chosen(r13) three calls later.
    const u32 call = 0x48000001u | ((PAL_EURGB60_GET - PAL_REFRESH_CHECK) & 0x03FFFFFCu);
    const u32 load = mem_read32(cpu, 0x8001C074u);
    HleDispatchEntry* entry = hle_dispatch_entry(PAL_EURGB60_GET);
    if (mem_read32(cpu, PAL_REFRESH_CHECK) != call || mem_read32(cpu, PAL_EURGB60_GET + 0x44u) != 0x881F0011u ||
        (load >> 16) != 0x800Du || mem_read32(cpu, PAL_SWITCH_TO_60HZ) != 0x9421FFD0u || entry == NULL ||
        entry->intercept != NULL) {
        fprintf(stderr, "[hle] the 50/60 Hz question not found: the game asks it\n");
        return;
    }
    g_refresh_chosen_offset = (s16)(load & 0xFFFFu);
    entry->intercept = hle_eurgb60_get;
    // The return from a reset in 60 Hz: lfs f0, float(r2) ... addi r0, r3,
    // mode ... stw r5, a(r13); stw r4, b(r13); stfs f0, c(r13).
    const u32 lfs = mem_read32(cpu, 0x800185DCu);
    const u32 a = mem_read32(cpu, 0x800185F0u), b = mem_read32(cpu, 0x800185F8u),
              c = mem_read32(cpu, 0x800185FCu);
    HleDispatchEntry* init = hle_dispatch_entry(PAL_GRAPHICS_INIT);
    if ((lfs >> 16) != 0xC002u || mem_read32(cpu, 0x800185ECu) != 0x38031140u ||
        (a >> 16) != 0x90ADu || (b >> 16) != 0x908Du || (c >> 16) != 0xD00Du ||
        mem_read32(cpu, 0x800186BCu) != (0x48000001u | ((PAL_GRAPHICS_INIT - 0x800186BCu) & 0x03FFFFFCu)) ||
        mem_read32(cpu, 0x80018440u) != 0x38A51248u || init == NULL || init->intercept != NULL) {
        fprintf(stderr, "[hle] the game's start-up in 60 Hz not found: it switches at the quote screen\n");
        return;
    }
    g_refresh_float_source = (s16)(lfs & 0xFFFFu);
    g_refresh_word_offsets[0] = (s16)(a & 0xFFFFu);
    g_refresh_word_offsets[1] = (s16)(b & 0xFFFFu);
    g_refresh_word_offsets[2] = (s16)(c & 0xFFFFu);
    init->intercept = hle_graphics_init;
}

static bool callback_pending(u32 address, s32 result) {
    if (g_callback_active && g_irq_callback.pending.address == address &&
        g_irq_callback.pending.result == result)
        return true;
    for (u32 i = 0; i < g_callback_count; i++) {
        const HlePendingCallback* c =
            &g_callback_queue[(g_callback_read + i) % HLE_CALLBACK_QUEUE_CAPACITY];
        if (c->address == address && c->result == result)
            return true;
    }
    return false;
}

// The disc stream slots of DVD_CALLBACK_VISITS: three of 132 bytes, each with
// its DVDFileInfo at +20, "read in flight" at +116 and "close once the read is
// in" at +120; the read's callback finds its slot by the file info. States
// saved before reads waited for their callbacks hold slots marked in flight
// with no read anywhere. Clear the mark: the slot reads again, or closes.
static void unstick_disc_streams(CPUState* cpu) {
    const u32 callback = ed_at(0x801A294Cu);
    const u32 slots = ed_at(0x805DB410u);
    // The callback's start, ending in lis/addi of the slot table.
    const u32 head[] = {0x9421FFF0u, 0x7C0802A6u, 0x90010014u, 0x93E1000Cu, 0x38A00000u,
                        0x3C600000u | ((slots + 0x8000u) >> 16),
                        0x38630000u | (slots & 0xFFFFu)};
    if (!code_matches(cpu, callback, head, 7))
        return;
    for (u32 i = 0; i < 3u; i++) {
        const u32 slot = slots + i * 132u;
        if (mem_read8(cpu, slot) == 0u || mem_read32(cpu, slot + 116u) == 0u ||
            callback_pending(callback, (s32)(slot + 20u)))
            continue;
        mem_write32(cpu, slot + 116u, 0u);
        fprintf(stderr, "[hle] disc stream %u: cleared a stuck read (state from an older build)\n",
                i);
    }
}

void hle_state_loaded(CPUState* cpu) {
    g_reboot_requested = false;
    for (u32 i = 0; i < g_callback_count; i++)
        delay_callback(cpu, (g_callback_read + i) % HLE_CALLBACK_QUEUE_CAPACITY);
    unstick_disc_streams(cpu);
    g_movie_file = 0u;  // a movie in the state says so with its next read
#ifdef ED_AURORA
    g_book.loaded = -1;  // the state's ARAM holds a book of either shape
    g_book.active = false;
#endif
}

void hle_install(CPUState* cpu) {
    g_hle_log = getenv("ED_HLE_LOG") != NULL;
    g_dvd_log = g_hle_log || getenv("ED_DVD_LOG") != NULL;
    g_skip_intro = getenv("ED_SKIP_INTRO") != NULL;
    g_skip_intro_done = false;
    g_skip_intro_armed = false;
    g_skip_intro_memcard_text = 0;
    g_trace_fn_count = 0;
    if (getenv("ED_TRACE_FN") != NULL) {
        char names[512];
        snprintf(names, sizeof names, "%s", getenv("ED_TRACE_FN"));
        for (char* n = strtok(names, ","); n != NULL && g_trace_fn_count < 16u;
             n = strtok(NULL, ","))
            if (sdk_symbol_address(n) != 0u)
                g_trace_fn[g_trace_fn_count++] = sdk_symbol_address(n);
            else if (n[0] == '0' && n[1] == 'x')  // raw guest address
                g_trace_fn[g_trace_fn_count++] = (u32)strtoul(n, NULL, 16);
    }
    g_call_prof_fn = getenv("ED_CALL_PROFILE") != NULL
                         ? sdk_symbol_address(getenv("ED_CALL_PROFILE")) : 0u;
    g_call_prof_vi = sdk_symbol_address("VIFlush");
    g_audio_log = getenv("ED_AUDIO_LOG") != NULL;
    g_graphics_log = getenv("ED_GFX_LOG") != NULL;
    g_movie_log = getenv("ED_MOVIE_LOG") != NULL;
    g_movie_cadence_log = getenv("ED_MOVIE_CADENCE_LOG") != NULL;
    g_card_log = getenv("ED_CARD_LOG") != NULL;
    g_auto_input = getenv("ED_AUTO_INPUT") != NULL;
    g_mash_to_gameplay = getenv("ED_MASH_TO_GAMEPLAY") != NULL;
    g_mash_side_assigned = false;
    g_mash_prematch = false;
    g_mash_route_complete = false;
    memset(&g_ball_physics_probe, 0, sizeof g_ball_physics_probe);
    memset(&g_ball_sor_probe, 0, sizeof g_ball_sor_probe);
    memset(g_physics_body_probes, 0, sizeof g_physics_body_probes);
    g_physics_body_probe_count = 0;
    g_physics_sor_failure_reported = false;
    g_physics_set_failure_reported = false;
    g_auto_skip_card_prompt = getenv("ED_AUTO_SKIP_CARD_PROMPT") != NULL;
    g_state_log = getenv("ED_STATE_LOG") != NULL;
    if (g_mash_to_gameplay) {
        fprintf(stderr,
                "[input] mashing A + Left + Start (8 frames held, 8 released)\n");
    }
#ifdef ED_AURORA
    {
        const char* mav = getenv("ED_MAX_ARRAY_VERTS");
        if (mav) {
            unsigned long v = strtoul(mav, NULL, 0);
            if (v >= 16u && v <= 65536u)
                g_max_array_verts = (u32)v;
        }
    }
#endif
    g_auto_input_last_pulse = ~(u64)0;
    g_auto_skip_card_last_pulse = ~(u64)0;
    g_auto_input_once_sent = ~(u64)0;
    g_auto_input_once_frame = 0;
    g_callback_read = 0;
    g_callback_count = 0;
    g_callback_active = false;
    memset(&g_callback_context, 0, sizeof g_callback_context);
#ifdef ED_AURORA
    memset(&g_display_list_call, 0, sizeof g_display_list_call);
    memset(&g_gx_begin, 0, sizeof g_gx_begin);
#endif
    initialize_hle_dispatch();
    const char* once_frame = getenv("ED_AUTO_INPUT_ONCE");
    if (once_frame != NULL && once_frame[0] != '\0')
        g_auto_input_once_frame = strtoull(once_frame, NULL, 0);
    parse_input_script(getenv("ED_INPUT_SCRIPT"));
#ifdef ED_AURORA
    memset(g_textures, 0, sizeof g_textures);
    memset(g_tluts, 0, sizeof g_tluts);
    memset(g_array_address, 0, sizeof g_array_address);
    memset(g_array_stride, 0, sizeof g_array_stride);
    g_gx_begin_count = 0;
    g_gx_array_count = 0;
    g_frame_array_bytes = 0;
    g_frame_array_calls = 0;
    g_frame_array_bytes_peak = 0;
    g_array_budget_warned = false;
    g_vi_wait_count = 0;
    g_movie_texture_load_count = 0;
    g_movie_cadence_present_count = 0;
    g_movie_cadence_texframe_changes = 0;
    g_movie_cadence_start_time = 0.0;
    g_movie_cadence_last_texframe = -1;
    g_movie_cadence_started = false;
#endif
    cpu->host_call = hle_dispatch;
    install_msl_memory_hle(cpu);
    install_xfb_reader_sync(cpu);
#ifdef ED_AURORA
    find_finish_queue(cpu);
    find_widescreen_option(cpu);
#endif
#ifdef ED_AURORA
    find_game_menu(cpu);
    find_letterbox(cpu);
    find_camera(cpu);
    find_health_setter(cpu);
    find_sanity(cpu);
    find_spawn(cpu);
    find_count_setter(cpu);
    find_debug_views(cpu);
    find_insanity(cpu);
#endif
    find_refresh_prompt(cpu);
    publish_codegen_options();
}

// ---------------------------------------------------------------------------
// Quick state (host/quickstate.c)
// ---------------------------------------------------------------------------
// The host halves of guest operations in flight: queued and running completion
// callbacks (with the context a running one returns to), the DVD current
// directory, skip-intro progress, and whether each card is mounted. The cards'
// contents are not part of a state: loading one never rewrites saves.
typedef struct {
    HlePendingCallback callback_queue[HLE_CALLBACK_QUEUE_CAPACITY];
    u32 callback_read;
    u32 callback_count;
    bool callback_active;
    HleSavedContext callback_context;
    u32 irq_stage;
    u32 irq_context;
    HlePendingCallback irq_pending;
    char dvd_cwd[sizeof g_dvd_cwd];
    bool skip_intro_done;
    bool skip_intro_armed;
    bool card_mounted;
    bool card_b_mounted;  // in what was padding, so older states read it as false
} HleQuickState;

size_t hle_state_size(void) {
    return sizeof(HleQuickState);
}

void hle_state_save(void* out) {
    HleQuickState s;
    memset(&s, 0, sizeof s);
    memcpy(s.callback_queue, g_callback_queue, sizeof s.callback_queue);
    s.callback_read = g_callback_read;
    s.callback_count = g_callback_count;
    s.callback_active = g_callback_active;
    memcpy(&s.callback_context, &g_callback_context, sizeof s.callback_context);
    s.irq_stage = g_irq_callback.stage;
    s.irq_context = g_irq_callback.context;
    s.irq_pending = g_irq_callback.pending;
    snprintf(s.dvd_cwd, sizeof s.dvd_cwd, "%s", g_dvd_cwd);
    s.skip_intro_done = g_skip_intro_done;
    s.skip_intro_armed = g_skip_intro_armed;
    s.card_mounted = dol_card_mounted(g_memory_card);
    s.card_b_mounted = dol_card_mounted(g_memory_card_b);
    memcpy(out, &s, sizeof s);
}

static void match_card_mount(DolMemoryCard* card, bool mounted) {
    if (card == NULL || dol_card_mounted(card) == mounted)
        return;
    if (mounted)
        dol_card_mount(card);
    else
        dol_card_unmount(card);
}

void hle_state_load(const void* in) {
    HleQuickState s;
    memcpy(&s, in, sizeof s);
    memcpy(g_callback_queue, s.callback_queue, sizeof g_callback_queue);
    g_callback_read = s.callback_read % HLE_CALLBACK_QUEUE_CAPACITY;
    g_callback_count = s.callback_count <= HLE_CALLBACK_QUEUE_CAPACITY
                           ? s.callback_count
                           : 0u;
    memset(g_callback_wait, 0, sizeof g_callback_wait);
    // Stage 4 is inside __OSReschedule: over (see g_irq_callback), though
    // older builds saved it as still running.
    g_callback_active = s.callback_active && s.irq_stage < 4u;
    memcpy(&g_callback_context, &s.callback_context, sizeof g_callback_context);
    g_irq_callback.stage = s.irq_stage;
    g_irq_callback.context = s.irq_context;
    g_irq_callback.pending = s.irq_pending;
    s.dvd_cwd[sizeof s.dvd_cwd - 1u] = '\0';
    snprintf(g_dvd_cwd, sizeof g_dvd_cwd, "%s",
             s.dvd_cwd[0] == '/' ? s.dvd_cwd : "/");
    g_skip_intro_done = s.skip_intro_done;
    g_skip_intro_armed = s.skip_intro_armed;
    // The guest's CARD library remembers mounting; match the host cards to it.
    match_card_mount(g_memory_card, s.card_mounted);
    match_card_mount(g_memory_card_b, s.card_b_mounted);
}

// The multi-stage GX shortcuts (ED_GX_HLE=1) exist only in the windowed build,
// so their stage state is a section of its own. NULL: the state has none.
#ifdef ED_AURORA
typedef struct {
    HleDisplayListCall display_list_call;
    HleGxBegin gx_begin;
} HleGxQuickState;

size_t hle_gx_state_size(void) {
    return sizeof(HleGxQuickState);
}

void hle_gx_state_save(void* out) {
    HleGxQuickState s;
    memset(&s, 0, sizeof s);
    memcpy(&s.display_list_call, &g_display_list_call, sizeof s.display_list_call);
    memcpy(&s.gx_begin, &g_gx_begin, sizeof s.gx_begin);
    memcpy(out, &s, sizeof s);
}

void hle_gx_state_load(const void* in) {
    HleGxQuickState s;
    if (in != NULL)
        memcpy(&s, in, sizeof s);
    else
        memset(&s, 0, sizeof s);
    g_display_list_call = s.display_list_call;
    g_gx_begin = s.gx_begin;
}
#else
size_t hle_gx_state_size(void) {
    return 0;
}

void hle_gx_state_save(void* out) {
    (void)out;
}

void hle_gx_state_load(const void* in) {
    (void)in;
}
#endif

#ifdef ED_AURORA
// Quick item swap: a button puts the weapon or torch held before back in the
// hand (sword <> torch), through the game's own functions, without the menu.
// With nothing remembered, the next weapon or light in the inventory. PAL only.
//
// The game's equip function is a toggle: called with the held item it takes it
// off, so never with one that is attached. It acts at once and does not wait;
// what the menu runs after it (the animations that go with the item) can wait
// for ARAM or the VI, so that runs in the game's thread, as a tail call.
#define SWAP_EQUIP 0x800C9FD4u     // (owner id, item id, 0, slots, 0)
#define SWAP_ANIMS 0x8007A788u     // (player): held-item animations
#define SWAP_FADE 0x801E7C98u     // (): a fade or a tint is on the screen
#define SWAP_EFFECT 0x8006DB04u    // (mask): sanity effect flags, as the menu asks
#define SWAP_TABLE 0x80588DF0u     // who has what attached: 20 entries
#define SWAP_ENTRY_SIZE 0x198u
#define SWAP_PLAYER_ID 0x53F8u     // below r13
#define SWAP_PLAYER 0x53F4u
#define SWAP_OBJECTS 0x53DCu       // -> +4 the first object

typedef struct {
    u32 id, kind;
} SwapItem;

static struct {
    int found;                // 0 not looked for, 1 yes, -1 no
    u32 player, character;    // whose history this is
    SwapItem held, before;    // held last, and the one held before it
    u32 wait;                 // pad reads until the next swap may start
} g_swap;

static u32 swap_sda(CPUState* cpu, u32 below) { return mem_read32(cpu, cpu->gpr[13] - below); }

// The object with an id, or 0.
static u32 swap_object(CPUState* cpu, u32 id) {
    const u32 list = swap_sda(cpu, SWAP_OBJECTS);
    if (id == 0u || !guest_ram_range_valid(cpu, list, 8u))
        return 0u;
    u32 object = mem_read32(cpu, list + 4u);
    for (int i = 0; i < 2048 && guest_ram_range_valid(cpu, object, 0x38u); i++) {
        if (mem_read32(cpu, object + 0x10u) == id)
            return object;
        object = mem_read32(cpu, object + 4u);
    }
    return 0u;
}

// The player's row of the attachment table, or 0.
static u32 swap_entry(CPUState* cpu, u32 owner) {
    for (u32 i = 0; i < 20u; i++) {
        const u32 entry = SWAP_TABLE + i * SWAP_ENTRY_SIZE;
        if (mem_read32(cpu, entry) == owner)
            return mem_read32(cpu, entry + 0x184u) <= 32u ? entry : 0u;
    }
    return 0u;
}

// The item in the main hand (slot bit 2), or 0.
static u32 swap_held(CPUState* cpu, u32 entry) {
    const u32 count = mem_read32(cpu, entry + 0x184u);
    for (u32 i = 0; i < count; i++)
        if ((mem_read32(cpu, entry + 8u + i * 12u) & 2u) != 0u)
            return mem_read32(cpu, entry + 4u + i * 12u);
    return 0u;
}

static bool swap_attached(CPUState* cpu, u32 entry, u32 id) {
    const u32 count = mem_read32(cpu, entry + 0x184u);
    for (u32 i = 0; i < count; i++)
        if (mem_read32(cpu, entry + 4u + i * 12u) == id)
            return true;
    return false;
}

// What an item is: its kind (0 when unreadable), the slots it goes in and its
// flags (bit 0 weapon, bit 1 ammunition, bit 4 light: 1 melee, 7 and 0xB guns). Slots 0: not for the main hand.
static u32 swap_item(CPUState* cpu, u32 id, u32 entry, u32* slots, u32* class_) {
    *slots = *class_ = 0u;
    const u32 object = swap_object(cpu, id);
    const u32 item = object != 0u ? mem_read32(cpu, object + 0x2Cu) : 0u;
    if (!guest_ram_range_valid(cpu, item, 0x1Cu))
        return 0u;
    const u32 kind = mem_read32(cpu, item + 0xCu);
    const u32 def = mem_read32(cpu, item);
    if (!guest_ram_range_valid(cpu, def, 0x20u))
        return kind;
    const u32 masks = mem_read32(cpu, def);
    if (!guest_ram_range_valid(cpu, masks, 0x20u))
        return kind;
    const u32 mask = mem_read32(cpu, masks);
    *class_ = mem_read32(cpu, def + 0x10u);
    // +0x14: the second of a pair, which comes with the first.
    if ((mask & 2u) != 0u && (mask & ~mem_read32(cpu, entry + 0x188u)) == 0u && mem_read32(cpu, item + 0x14u) == 0u)
        *slots = mask;
    return kind;
}

// The item to take: the one remembered while it is still carried, else the
// next weapon or light after the held one, round the inventory.
static u32 swap_pick(CPUState* cpu, u32 player, u32 entry, u32 held, SwapItem want, u32* slots) {
    const u32 inventory = mem_read32(cpu, player + 0x30u);
    if (!guest_ram_range_valid(cpu, inventory, 12u))
        return 0u;
    u32 first = 0u, first_slots = 0u, next = 0u, next_slots = 0u, light = 0u, light_slots = 0u;
    u32 held_slots, held_class = 0u;
    if (held != 0u)
        swap_item(cpu, held, entry, &held_slots, &held_class);
    bool past = false;
    u32 node = mem_read32(cpu, inventory + 4u);
    for (int i = 0; i < 64 && guest_ram_range_valid(cpu, node, 12u); i++, node = mem_read32(cpu, node + 4u)) {
        const u32 id = mem_read32(cpu, node + 8u);
        if (id == held && held != 0u) {
            past = true;
            continue;
        }
        u32 mask, class_;
        const u32 kind = swap_item(cpu, id, entry, &mask, &class_);
        if (mask == 0u || swap_attached(cpu, entry, id))
            continue;
        if (id == want.id && kind == want.kind) {
            *slots = mask;
            return id;
        }
        if ((class_ & 0x11u) == 0u)
            continue;  // neither a weapon nor a light
        if ((class_ & 0x10u) != 0u && light == 0u)
            light = id, light_slots = mask;
        if (first == 0u)
            first = id, first_slots = mask;
        if (past && next == 0u)
            next = id, next_slots = mask;
    }
    if ((held_class & 1u) != 0u && light != 0u) {  // sword <> torch before sword <> gun
        *slots = light_slots;
        return light;
    }
    *slots = next != 0u ? next_slots : first_slots;
    return next != 0u ? next : first;
}

// The player stands or walks, free to act: what the game asks before it opens
// the inventory (0x80006CDC), with the player's own answer (message 0x87) read
// from the state it depends on.
static bool swap_free(CPUState* cpu, u32 player) {
    if (game_menu_open(cpu) || cutscene_playing(cpu))
        return false;
    if (mem_read32(cpu, 0x8061EDD0u) != 0x800083C8u || mem_read32(cpu, 0x8061F8F0u) != 0u ||
        mem_read32(cpu, 0x8058AFFCu) != 0u)
        return false;  // not the play loop, or an area change
    if (swap_sda(cpu, 0x6680u) != 2u ||  // play
        swap_sda(cpu, 0x6678u) != 0u || swap_sda(cpu, 0x6460u) != 0u ||  // a scene
        swap_sda(cpu, 0x5730u) != 0u || swap_sda(cpu, 0x5740u) != 0u ||  // a spell
        swap_sda(cpu, 0x5BA0u) != 0u || swap_sda(cpu, 0x5AECu) == 0x60u)  // the menu's scene; a room without it
        return false;
    // The pad drives the player: one of two control contexts is active.
    const u32 a = swap_sda(cpu, 0x5A14u), b = swap_sda(cpu, 0x5A10u);
    if (!(guest_ram_range_valid(cpu, a, 0x14u) && mem_read32(cpu, a + 0x10u) == 0u) &&
        !(guest_ram_range_valid(cpu, b, 0x14u) && mem_read32(cpu, b + 0x10u) == 0u))
        return false;
    // State 1 is standing and walking; attacks, reloads, hits and death are others.
    if (mem_read32(cpu, player + 0x14u) != 1u || mem_read32(cpu, player + 0x18u) != 1u ||
        mem_read8(cpu, player + 0x20u) != 0u)
        return false;
    u32 fade = 1u;
    if (!hle_guest_call_within(cpu, SWAP_FADE, NULL, 0, 0.0, &fade, 4000u) || fade != 0u)
        return false;
    const u32 mask = 0x1001u;  // no menu (1), no equipping (0x1000)
    u32 effect = 1u;
    return hle_guest_call_within(cpu, SWAP_EFFECT, &mask, 1, 0.0, &effect, 4000u) && effect == 0u;
}

// Every pad read, on the game's thread, as the LAST thing hle_PADRead does
// (after hle_set_u32: the tail call puts the player in r3; every caller of
// PADRead ignores its result). `pressed`: the button went down in this read.
static void quick_swap(CPUState* cpu, bool pressed) {
    if (g_swap.found < 0 || ed_column() != 0 || !sda_ready(cpu))
        return;
    if (g_swap.found == 0) {
        g_swap.found = ed_code_is(cpu, SWAP_EQUIP, 0x9421FFD0u) && ed_code_is(cpu, SWAP_ANIMS, 0x9421FFE0u) &&
                               ed_code_is(cpu, SWAP_EFFECT, 0x9421FFF0u) && ed_code_is(cpu, SWAP_FADE, 0x800DAAE8u)
                           ? 1
                           : -1;
        if (g_swap.found < 0) {
            fprintf(stderr, "[swap] the equip code was not found: no quick swap\n");
            return;
        }
    }
    if (g_swap.wait != 0u)
        g_swap.wait--;
    const u32 owner = swap_sda(cpu, SWAP_PLAYER_ID), player = swap_sda(cpu, SWAP_PLAYER);
    if (owner == 0u || !guest_ram_range_valid(cpu, player, 0x38u) || mem_read32(cpu, player + 0x10u) != owner)
        return;
    const u32 model = mem_read32(cpu, player + 0x34u);
    const u32 entry = swap_entry(cpu, owner);
    if (entry == 0u || !guest_ram_range_valid(cpu, model, 0x250u))
        return;
    // Another character (a chapter, a loaded game): forget. A remembered item
    // must also still be carried, and of the same kind, when it is used.
    const u32 character = mem_read32(cpu, model + 0x244u);
    if (player != g_swap.player || character != g_swap.character) {
        const SwapItem none = {0u, 0u};
        g_swap.player = player;
        g_swap.character = character;
        g_swap.held = g_swap.before = none;
    }
    const u32 held = swap_held(cpu, entry);
    u32 slots, class_;
    if (held != 0u && held != g_swap.held.id) {  // also one equipped in the menu
        g_swap.before = g_swap.held;
        g_swap.held.id = held;
        g_swap.held.kind = swap_item(cpu, held, entry, &slots, &class_);
    }
    if (!pressed || g_swap.wait != 0u)
        return;
    const bool free_ = swap_free(cpu, player);
    g_hle_passthrough = g_hle_tail_call = false;  // a hook inside a host call may have set either
    if (!free_)
        return;
    const u32 id = swap_pick(cpu, player, entry, held, held != 0u ? g_swap.before : g_swap.held, &slots);
    if (id == 0u)
        return;  // nothing else to hold
    const u32 args[5] = {owner, id, 0u, slots, 0u};
    u32 result = 0u;
    const bool done = hle_guest_call_within(cpu, SWAP_EQUIP, args, 5, 0.0, &result, 200000u);
    g_hle_passthrough = g_hle_tail_call = false;
    const u32 now = swap_held(cpu, entry);
    fprintf(stderr, "[swap] item 0x%X -> 0x%X%s\n", held, id, done && now == id ? "" : ": not taken");
    if (!done || now == 0u)
        return;
    g_swap.wait = 15u;  // each swap reads about half a megabyte; let the flame settle too
    cpu->gpr[3] = player;
    cpu->pc = SWAP_ANIMS;  // returns to PADRead's caller
    g_hle_tail_call = true;
}
#endif
