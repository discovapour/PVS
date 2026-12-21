#include "oled.h"
#include "keypad.h"
#include "pvs_memory.h"
#include "build_info.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pvs.h"
#include "pvs_config.h"
#include "matrix.h"
#include "pots.h"
#include "storage.h"
#include "sam_pvs.h"
#include "audio_delay.h"
#include "ws2812.h"

typedef enum {
    POT_SPEED, POT_PITCH, POT_MOUTH, POT_THROAT, POT_RATE, POT_BITS,
    POT_CHROMATIC, POT_BANK_PAN, POT_BANK_SCROLL,
    POT_DELAY_TIME, POT_DELAY_FEEDBACK, POT_DELAY_MIX, POT_DELAY_BITS,
    POT_UNASSIGNED
} pot_context_t;
typedef struct {
    pot_context_t context;
    uint16_t reference;
    bool active;
} pickup_t;

/* User-selected modes are mutually exclusive; A cycles Voice
 * (Speed/Pitch <-> Mouth/Throat), B cycles Sample -> Delay -> Delay FX -> Sample,
 * and C/D toggle Chromatic and Bank. Modifier chords retain their separate semantics. */
static bool sample_mode, delay_mode, delay_fx_mode, pitch_mode, voice_mode, bank_mode;
static bool modifier_down[4], modifier_used[4];
static phrase_bank_t phrases;
static unsigned bank = 1, last_preset;
static unsigned bank_scroll_row, bank_scroll_col;
static uint32_t phrase_revision;
static sam_voice_t voice = {
    PVS_DEFAULT_SPEED, PVS_DEFAULT_PITCH, PVS_DEFAULT_MOUTH,
    PVS_DEFAULT_THROAT, PVS_DEFAULT_RATE, 8
};
static uint16_t delay_ms;
static uint8_t delay_feedback = AUDIO_DELAY_DEFAULT_FEEDBACK;
static uint8_t delay_mix = AUDIO_DELAY_DEFAULT_MIX;
static uint8_t delay_bits = AUDIO_DELAY_DEFAULT_BITS;
static sam_voice_t presets[12];
static uint16_t preset_valid;
static phrase_lock_t locks[12];
static pickup_t pickup[2] = {{POT_UNASSIGNED, 0, false}, {POT_UNASSIGNED, 0, false}};
static phrase_t last_phrase;
static phrase_lock_t last_lock, active_lock;
static bool have_last_phrase, phrase_active;
static int last_button = -1;
typedef struct { uint16_t start, end; } trim_t;
static trim_t trims[12][12];
static unsigned last_bank;
static bool trim_mode, edit_end, zero_cross = true;
enum trim_action { TRIM_IDLE, TRIM_ONCE, TRIM_LOOP, TRIM_MARK };
static enum trim_action trim_request;
static bool marking, mark_in_set;
static uint16_t mark_in;
static bool loop_active;
static uint32_t trim_revision;
static int reset_key = -1;
static uint32_t reset_ms;
static uint16_t fine_origin, fine_base;
enum sample_page { PAGE_TRIM, PAGE_SAMPLE, PAGE_DELAY, PAGE_FX, PAGE_COUNT };
static const char *const page_names[] = {"TRIM", "SAMPLE", "DELAY", "DELAY FX"};
enum { DOUBLE_MS = 300, HOLD_MS = 200, PAGE_STEP = 8192 };
static struct {
    bool armed, pending, open;
    uint32_t last_tap, pressed;
    int anchor, page;
} selector;

static trim_t *current_trim(void) {
    return have_last_phrase ? &trims[last_bank - 1][last_button] : NULL;
}
#define PITCH_RATIO_ONE (1u << 20)
static uint32_t active_ratio_q20 = PITCH_RATIO_ONE;
static int lock_button = -1, preset_button = -1;
static uint8_t lock_group;
static uint32_t lock_started, preset_started;
static bool lock_cleared, preset_stored;
static bool initialized;
static int playing_button = -1;
static int requested_button = -1;
static bool requested_midi;
static int midi_button = -1;
static bool button_edit;
#define DEFERRED_EVENTS 64u
static matrix_state_t deferred[DEFERRED_EVENTS];
static unsigned deferred_read, deferred_count;

static bool boot_request, boot_ready, boot_prepared;
static uint32_t boot_screen_started;
void pvs_request_bootsel(void) {
    if (!boot_request)
        printf("BOOTSEL requested; eject the PVS editing disk first if mounted.\n");
    boot_request = true;
    sam_pvs_clear_delay();
    if (sam_pvs_is_busy()) sam_pvs_stop();
}
bool pvs_bootsel_ready(void) { return boot_ready; }

static bool edit_chord(matrix_state_t state) {
    const uint16_t boot_chord = (1u << 13) | (1u << 14);
    if ((state.down & boot_chord) == boot_chord && (state.pressed & boot_chord)) {
        modifier_used[1] = modifier_used[2] = true;
        pvs_request_bootsel();
        return true;
    }
    const uint16_t chord = (1u << 12) | (1u << 15);
    if ((state.down & chord) != chord || !(state.pressed & chord)) return false;
    button_edit = true;
    modifier_used[0] = modifier_used[3] = true;
    sam_pvs_clear_delay();
    if (sam_pvs_is_busy()) sam_pvs_stop();
    printf("A+D: USB edit requested\n");
    return true;
}

/* Q20 fixed-point semitone ratios matching 2^(-n/12) without soft-float math. */
static const uint32_t pitch_ratios_q20[12] = {
    1048576u, 989724u, 934175u, 881743u, 832256u, 785545u,
    741455u, 699841u, 660562u, 623487u, 588493u, 555464u
};
static const char *const pitch_names[12] = {
    "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
static const char *const context_names[] = {
    "speed", "pitch", "mouth", "throat", "sample rate", "bit depth",
    "chromatic pitch", "bank pan", "bank scroll",
    "delay time", "delay feedback", "delay mix", "delay bits", "unassigned"
};

static int map_raw(uint16_t raw, int minimum, int maximum) {
    /* Compute before division so descending ranges match Python int(float),
     * which truncates the whole positive mapped value, not its negative delta. */
    return (int)(((int64_t)minimum * 65535 + (int64_t)raw * (maximum - minimum)) / 65535);
}

static uint32_t rate_from_raw(uint16_t raw) {
    raw = (uint16_t)(65535u - raw);
    uint32_t rate;
    if (raw <= 32767u)
        rate = PVS_MIN_RATE + (uint32_t)raw * (PVS_DEFAULT_RATE - PVS_MIN_RATE) / 32767u;
    else
        rate = PVS_DEFAULT_RATE + (uint32_t)(raw - 32768u) * (PVS_MAX_RATE - PVS_DEFAULT_RATE) / 32767u;
    return rate / 50u * 50u;
}

static uint8_t bits_from_raw(uint16_t raw) {
    static const uint16_t boundaries[] = {13107, 26214, 36044, 45875, 52428, 57671, 61603};
    for (unsigned i = 0; i < 7; ++i)
        if (raw < boundaries[i]) return (uint8_t)(i + 1u);
    return 8;
}

static uint16_t delay_ms_from_raw(uint16_t raw) {
    raw = (uint16_t)(65535u - raw);
    if (raw < 655u) return 0u;
    const uint32_t span = 65535u - 655u;
    uint32_t ms = ((uint32_t)(raw - 655u) * AUDIO_DELAY_MAX_MS + span / 2u) / span;
    ms = (ms + 2u) / 5u * 5u;
    return ms > AUDIO_DELAY_MAX_MS ? AUDIO_DELAY_MAX_MS : (uint16_t)ms;
}

static uint8_t delay_fb_from_raw(uint16_t raw) {
    return (uint8_t)map_raw((uint16_t)(65535u - raw), 0, AUDIO_DELAY_MAX_FEEDBACK);
}

static uint8_t delay_mix_from_raw(uint16_t raw) {
    return (uint8_t)map_raw((uint16_t)(65535u - raw), 0, 100);
}

static uint8_t delay_bits_from_raw(uint16_t raw) {
    return bits_from_raw((uint16_t)(65535u - raw));
}

#define DISPLAY_NOTICE_US 3000000u
static char notice_top[24], notice_middle[24];
static uint32_t notice_started, notice_duration, notice_id;
static bool notice_active;
typedef struct {
    bool valid;
    uint8_t kind; /* 0=params, 1=usb_edit, 2=notice, 3=bank, 4=selector, 5=trim */
    const char *mode;
    uint32_t param1;
    uint32_t param2;
    uint32_t revision;
} display_cache_t;
static display_cache_t display_cache;
static void display_notice(const char *top, const char *middle) {
    snprintf(notice_top,sizeof notice_top,"%s",top);
    snprintf(notice_middle,sizeof notice_middle,"%s",middle);
    notice_started = time_us_32();
    notice_duration = !strcmp(middle,"LOADED") ? DISPLAY_NOTICE_US / 2u : DISPLAY_NOTICE_US;
    notice_active = true;
    ++notice_id;
    oled_notice(notice_top,notice_middle);
    if (!oled_splash_active()) {
        display_cache = (display_cache_t){.valid = true, .kind = 2, .revision = notice_id};
    } else {
        display_cache.valid = false;
    }
}

static unsigned bank_max_pan(void) {
    unsigned max_pan = 0u;
    for (unsigned i = 0; i < phrases.count && i < 12u; ++i) {
        unsigned len = 0u;
        while (len < PVS_MAX_PHRASE && phrases.item[i].text[len]) ++len;
        if (len > OLED_BANK_VISIBLE_COLS) {
            unsigned pan = len - OLED_BANK_VISIBLE_COLS;
            if (pan > max_pan) max_pan = pan;
        }
    }
    return max_pan;
}

static void update_pots(bool announce);
static void update_contexts(bool force);
static void update_leds(void);

static void display_task_run(bool force) {
    static uint32_t last_update;
    uint32_t now = time_us_32();
    if (force || (uint32_t)(now - last_update) >= 50000u) {
        last_update = now;
        if ((!sam_pvs_is_busy() || sam_pvs_in_tail() || trim_mode) && !storage_edit_active()) update_pots(false);
        if (oled_splash_active()) {
            display_cache.valid = false;
        } else if (storage_edit_active()) {
            notice_active = false;
            if (!display_cache.valid || display_cache.kind != 1) {
                oled_message("USB EDIT","SAVE FILES","EJECT FILES");
                display_cache = (display_cache_t){.valid = true, .kind = 1};
            }
        } else if (selector.open) {
            if (!display_cache.valid || display_cache.kind != 4 ||
                display_cache.param1 != (unsigned)selector.page) {
                oled_message("SELECT", page_names[selector.page], "RELEASE B");
                display_cache = (display_cache_t){.valid=true, .kind=4, .param1=selector.page};
            }
        } else if (notice_active && (uint32_t)(now-notice_started) < notice_duration) {
            if (!display_cache.valid || display_cache.kind != 2 || display_cache.revision != notice_id) {
                oled_notice(notice_top,notice_middle);
                display_cache = (display_cache_t){.valid = true, .kind = 2, .revision = notice_id};
            }
        } else if (trim_mode) {
            trim_t *t = current_trim();
            trim_t shown = t ? *t : (trim_t){0, SAM_TRIM_FULL};
            if (marking) shown = (trim_t){mark_in, SAM_TRIM_FULL};
            else if (t) sam_pvs_trim_display(&shown.start, &shown.end);
            uint32_t bounds = ((uint32_t)shown.start << 16) | shown.end;
            unsigned cursor = 0; /* Zero hides the cursor, 1..128 are display columns. */
            if (phrase_active && t && !sam_pvs_in_tail() && sam_pvs_waveform()) {
                uint16_t pos = sam_pvs_play_position();
                if (!marking) {
                    if (pos < shown.start) pos = shown.start;
                    if (pos > shown.end) pos = shown.end;
                }
                cursor = 1u + pos*127u / SAM_TRIM_FULL;
            }
            if (!display_cache.valid || display_cache.kind != 5 || display_cache.revision != trim_revision ||
                display_cache.param1 != cursor || display_cache.param2 != bounds) {
                oled_trim(t ? last_bank : bank, t ? keypad_label((unsigned)last_button) : '-',
                          marking ? mark_in_set : edit_end, shown.start, shown.end, sam_pvs_waveform(),
                          phrase_active, loop_active, marking, (int)cursor-1, zero_cross);
                display_cache = (display_cache_t){.valid=true, .kind=5, .revision=trim_revision,
                                                 .param1=cursor, .param2=bounds};
            }
        } else if (bank_mode) {
            notice_active = false;
            uint32_t rev = phrase_revision ^ (bank << 24u) ^ (phrases.count << 16u);
            if (!display_cache.valid || display_cache.kind != 3 ||
                display_cache.param1 != bank_scroll_row ||
                display_cache.param2 != bank_scroll_col ||
                display_cache.revision != rev) {
                const char *lines[12] = {0};
                for (unsigned i = 0; i < phrases.count && i < 12u; ++i)
                    lines[i] = phrases.item[i].text;
                oled_bank_list(bank, lines, phrases.count, bank_scroll_row, bank_scroll_col);
                display_cache = (display_cache_t){
                    .valid = true, .kind = 3,
                    .param1 = bank_scroll_row, .param2 = bank_scroll_col, .revision = rev
                };
            }
        } else {
            notice_active = false;
            /* Display the controls the pots currently edit, rather than a
             * phrase lock's temporary override. */
            const char *mode = delay_fx_mode ? "DELAY FX" : delay_mode ? "DELAY" :
                sample_mode ? "SAMPLE" : pitch_mode ? "CHROMATIC" : "VOICE";
            uint32_t page = voice_mode ? 1u : 0u;
            if (have_last_phrase) page |= (trim_revision << 1);
            uint32_t p1 = delay_fx_mode ? delay_mix : delay_mode ? delay_ms :
                sample_mode ? voice.sample_rate : voice_mode ? voice.mouth : voice.speed;
            uint32_t p2 = delay_fx_mode ? delay_bits : delay_mode ? delay_feedback :
                sample_mode ? voice.bit_depth : voice_mode ? voice.throat : voice.pitch;
            if (!display_cache.valid || display_cache.kind != 0 ||
                display_cache.mode != mode || display_cache.param1 != p1 ||
                display_cache.param2 != p2 || display_cache.revision != page) {
                char first[24], second[24];
                if (delay_fx_mode) {
                    snprintf(first,sizeof first,"MIX %03u%%",(unsigned)delay_mix);
                    snprintf(second,sizeof second,"DLY %u BIT",(unsigned)delay_bits);
                } else if (delay_mode) {
                    snprintf(first,sizeof first,"%04u MS",(unsigned)delay_ms);
                    snprintf(second,sizeof second,"FDBK %03u%%",(unsigned)delay_feedback);
                } else if (sample_mode) {
                    snprintf(first,sizeof first,"%05lu HZ",(unsigned long)voice.sample_rate);
                    snprintf(second,sizeof second,"%u BIT",voice.bit_depth);
                } else if (voice_mode) {
                    snprintf(first,sizeof first,"MOUTH %03u",voice.mouth);
                    snprintf(second,sizeof second,"THROAT %03u",voice.throat);
                } else {
                    snprintf(first,sizeof first,"SPEED %03u",voice.speed);
                    snprintf(second,sizeof second,"PITCH %03u",voice.pitch);
                }
                /* Leave room on both sides for the key and transport. */
                oled_show(pitch_mode && have_last_phrase ? "CHROMA" : mode,first,second);
                if (have_last_phrase)
                    oled_home_transport(keypad_label((unsigned)last_button), phrase_active, loop_active);
                display_cache = (display_cache_t){
                    .valid = true, .kind = 0, .mode = mode, .param1 = p1, .param2 = p2, .revision = page
                };
            }
        }
    }
    oled_task();
}

static void display_task(void) { display_task_run(false); }

static void print_voice(void) {
    printf("Speed:%u Pitch:%u Mouth:%u Throat:%u Rate:%luHz Bits:%u\n",
           voice.speed, voice.pitch, voice.mouth, voice.throat,
           (unsigned long)voice.sample_rate, voice.bit_depth);
}

static void update_leds(void) {
    ws2812_clear();
    for (unsigned i = 0; i < 2; ++i) {
        if (trim_mode) ws2812_set(i, 0, 200, 100);
        else if (sample_mode) ws2812_set(i, 0, 0, 255);
        else if (delay_mode) ws2812_set(i, 180, 0, 255);
        else if (delay_fx_mode) ws2812_set(i, 0, 220, 255);
        if (bank_mode) ws2812_set(i + 2, 0, 255, 0);
        if (pitch_mode) ws2812_set(i + 4, 255, 0, 0);
        if (voice_mode) ws2812_set(i + 6, 255, 255, 255);
    }
    ws2812_show();
}

static void update_contexts(bool force) {
    pot_context_t contexts[2] = {
        bank_mode ? POT_BANK_PAN : delay_fx_mode ? POT_DELAY_MIX : delay_mode ? POT_DELAY_TIME : sample_mode ? POT_RATE : voice_mode ? POT_MOUTH : POT_SPEED,
        bank_mode ? POT_BANK_SCROLL : delay_fx_mode ? POT_DELAY_BITS : delay_mode ? POT_DELAY_FEEDBACK : pitch_mode ? POT_CHROMATIC : sample_mode ? POT_BITS : voice_mode ? POT_THROAT : POT_PITCH
    };
    if (trim_mode || selector.pending) contexts[0] = contexts[1] = POT_UNASSIGNED;
    uint16_t raw[2];
    pots_read(&raw[0], &raw[1]);
    if (trim_mode && force) {
        trim_t *t = current_trim();
        fine_origin = raw[1];
        fine_base = t ? (edit_end ? t->end : t->start) : 0;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (force || contexts[i] != pickup[i].context) {
            pickup[i] = (pickup_t){contexts[i], raw[i], false};
            printf("Pot%u -> %s (waiting for movement)\n", i + 1, context_names[contexts[i]]);
        }
    }
}

static bool pot_moved(unsigned pot, uint16_t raw) {
    if (!pickup[pot].active && abs((int)raw - (int)pickup[pot].reference) >= PVS_PICKUP_THRESHOLD) {
        pickup[pot].active = true;
        printf("Pot%u active\n", pot + 1);
    }
    return pickup[pot].active;
}

static bool context_locked(pot_context_t context, uint8_t flags) {
    switch (context) {
        case POT_SPEED: case POT_PITCH: case POT_CHROMATIC: return (flags & LOCK_PITCH) != 0;
        case POT_MOUTH: case POT_THROAT: return (flags & LOCK_VOICE) != 0;
        case POT_RATE: case POT_BITS: return (flags & LOCK_SAMPLE) != 0;
        default: return false;
    }
}

static void effective_voice(void) {
    sam_voice_t effective = voice;
    if (phrase_active) {
        if (active_lock.flags & LOCK_PITCH) {
            effective.speed = active_lock.voice.speed;
            effective.pitch = active_lock.voice.pitch;
        }
        if (active_lock.flags & LOCK_VOICE) {
            effective.mouth = active_lock.voice.mouth;
            effective.throat = active_lock.voice.throat;
        }
        if (active_lock.flags & LOCK_SAMPLE) {
            effective.sample_rate = active_lock.voice.sample_rate;
            effective.bit_depth = active_lock.voice.bit_depth;
        }
    }
    unsigned pitch = active_ratio_q20 == PITCH_RATIO_ONE ? effective.pitch :
        (unsigned)(((uint32_t)effective.pitch * active_ratio_q20 + (PITCH_RATIO_ONE >> 1u)) >> 20u);
    if (pitch < 1u) pitch = 1u;
    if (pitch > 255u) pitch = 255u;
    effective.pitch = (uint8_t)pitch;
    sam_pvs_set_voice(&effective);
}

static void update_trim(const uint16_t raw[2]) {
    trim_t *t = current_trim();
    if (!t || marking) return;
    uint16_t *point = edit_end ? &t->end : &t->start;
    int low = edit_end ? t->start + 1 : 0;
    int high = edit_end ? (int)SAM_TRIM_FULL : t->end - 1;
    int next = *point;
    /* Ignore ADC jitter after coarse pickup so it cannot undo fine edits. */
    if (pot_moved(0, raw[0]) && (abs((int)raw[0] - pickup[0].reference) >= 128 ||
        ((raw[0] == 0 || raw[0] == 65535) && raw[0] != pickup[0].reference))) {
        next = map_raw(raw[0], SAM_TRIM_FULL, 0);
        pickup[0].reference = raw[0];
        pickup[1] = (pickup_t){POT_UNASSIGNED, raw[1], false};
        fine_origin = raw[1];
        fine_base = (uint16_t)(next < low ? low : next > high ? high : next);
    } else if (pot_moved(1, raw[1])) {
        /* Two percentage points over the full travel, relative to pickup. */
        next = fine_base + ((int)fine_origin - raw[1]) * 200 / 65535;
    }
    next = next < low ? low : next > high ? high : next;
    if (*point != next) { *point = (uint16_t)next; ++trim_revision; }
}

static void update_pots(bool announce) {
    uint16_t raw[2];
    if (selector.pending || trim_mode) {
        if (!selector.pending) {
            pots_read(&raw[0], &raw[1]);
            update_trim(raw);
        }
        if (announce || !sam_pvs_is_busy()) effective_voice();
        return;
    }
    sam_voice_t old = voice;
    uint16_t old_delay_ms = delay_ms;
    uint8_t old_delay_fb = delay_feedback;
    uint8_t old_delay_mix = delay_mix;
    uint8_t old_delay_bits = delay_bits;
    uint8_t flags = phrase_active ? active_lock.flags : 0;
    pots_read(&raw[0], &raw[1]);
    for (unsigned i = 0; i < 2; ++i) {
        pot_context_t context = pickup[i].context;
        if (context_locked(context, flags) || !pot_moved(i, raw[i])) continue;
        switch (context) {
            case POT_SPEED: voice.speed = (uint8_t)map_raw(raw[i], 255, 1); break;
            case POT_PITCH: case POT_CHROMATIC: voice.pitch = (uint8_t)map_raw(raw[i], 10, 255); break;
            case POT_MOUTH: voice.mouth = (uint8_t)map_raw(raw[i], 255, 1); break;
            case POT_THROAT: voice.throat = (uint8_t)map_raw(raw[i], 255, 1); break;
            case POT_RATE: voice.sample_rate = rate_from_raw(raw[i]); break;
            case POT_BITS: voice.bit_depth = bits_from_raw(raw[i]); break;
            case POT_DELAY_TIME: delay_ms = delay_ms_from_raw(raw[i]); break;
            case POT_DELAY_FEEDBACK: delay_feedback = delay_fb_from_raw(raw[i]); break;
            case POT_DELAY_MIX: delay_mix = delay_mix_from_raw(raw[i]); break;
            case POT_DELAY_BITS: delay_bits = delay_bits_from_raw(raw[i]); break;
            case POT_BANK_PAN: {
                unsigned max_pan = bank_max_pan();
                bank_scroll_col = max_pan ? (unsigned)(((uint32_t)raw[i] * (max_pan + 1u)) >> 16u) : 0u;
                if (bank_scroll_col > max_pan) bank_scroll_col = max_pan;
                break;
            }
            case POT_BANK_SCROLL: {
                const unsigned max_row = 12u - OLED_BANK_VISIBLE_ROWS;
                bank_scroll_row = (unsigned)(((uint32_t)raw[i] * (max_row + 1u)) >> 16u);
                if (bank_scroll_row > max_row) bank_scroll_row = max_row;
                break;
            }
            default: break;
        }
    }
    effective_voice();
    if (old_delay_ms != delay_ms || old_delay_fb != delay_feedback)
        sam_pvs_set_delay(delay_ms, delay_feedback);
    if (old_delay_mix != delay_mix || old_delay_bits != delay_bits)
        sam_pvs_set_delay_fx(delay_mix, delay_bits);
    if (announce && (old.speed != voice.speed || old.pitch != voice.pitch || old.mouth != voice.mouth ||
        old.throat != voice.throat || old.sample_rate != voice.sample_rate || old.bit_depth != voice.bit_depth))
        print_voice();
    if (announce && (old_delay_ms != delay_ms || old_delay_fb != delay_feedback ||
        old_delay_mix != delay_mix || old_delay_bits != delay_bits))
        printf("Delay:%ums Fdbk:%u%% Mix:%u%% Bits:%u LPF\n",
               (unsigned)delay_ms, (unsigned)delay_feedback,
               (unsigned)delay_mix, (unsigned)delay_bits);
}

static void before_word(void *unused) {
    (void)unused;
    update_pots(true);
}

static uint8_t control_bit(pot_context_t context) {
    if (context == POT_CHROMATIC) context = POT_PITCH;
    return context <= POT_BITS ? (uint8_t)(1u << context) : 0;
}

void pvs_controls_read(pvs_controls_t *state) {
    *state = (pvs_controls_t){.voice = voice,
        .busy = sam_pvs_is_busy(),
        .editable = initialized && !storage_edit_active() && !boot_request && !button_edit,
        .mode = storage_edit_active() ? 5 : boot_request ? 6 : bank_mode ? 4 :
                trim_mode ? 9 : delay_fx_mode ? 8 : delay_mode ? 7 : pitch_mode ? 3 :
                sample_mode ? 2 : voice_mode ? 1 : 0};
    uint16_t raw[2];
    pots_read(&raw[0], &raw[1]);
    for (unsigned i = 0; i < 2; ++i)
        if (pickup[i].active || abs((int)raw[i] - (int)pickup[i].reference) >= PVS_PICKUP_THRESHOLD)
            state->hardware_mask |= control_bit(pickup[i].context);
    if (phrase_active) {
        if (active_lock.flags & LOCK_PITCH) state->lock_mask |= 3;
        if (active_lock.flags & LOCK_VOICE) state->lock_mask |= 12;
        if (active_lock.flags & LOCK_SAMPLE) state->lock_mask |= 48;
    }
}

static const char *controls_set(const char *parameter, uint32_t value, bool midi) {
    static const char *const names[] = {"speed", "pitch", "mouth", "throat", "rate", "bits"};
    unsigned index;
    for (index = 0; index < 6; ++index) if (!strcmp(parameter, names[index])) break;
    if (index == 6) return "parameter";
    uint32_t minimum = index == 4 ? PVS_MIN_RATE : index == 0 || index == 5 ? 1u : 0u;
    uint32_t maximum = index == 4 ? PVS_MAX_RATE : index == 5 ? 8u : 255u;
    if (value < minimum || value > maximum) return "range";
    pvs_controls_t state;
    pvs_controls_read(&state);
    if (!state.editable) return "unavailable";
    if (!midi && (state.lock_mask & (1u << index))) return "locked";
    if (!midi && (state.hardware_mask & (1u << index))) return "hardware";
    switch (index) {
        case 0: voice.speed = (uint8_t)value; break;
        case 1: voice.pitch = (uint8_t)value; break;
        case 2: voice.mouth = (uint8_t)value; break;
        case 3: voice.throat = (uint8_t)value; break;
        case 4: voice.sample_rate = value; break;
        case 5: voice.bit_depth = (uint8_t)value; break;
    }
    /* A waiting assigned knob stays at its current position until moved. */
    uint16_t raw[2];
    pots_read(&raw[0], &raw[1]);
    for (unsigned i = 0; i < 2; ++i)
        if (control_bit(pickup[i].context) == (1u << index))
            pickup[i] = (pickup_t){pickup[i].context, raw[i], false};
    /* Rate can change during a word; SAM timbre/depth take effect at the
     * next existing word boundary. Avoid altering an in-flight render. */
    if (!sam_pvs_is_busy()) effective_voice();
    return "ok";
}

const char *pvs_controls_set(const char *parameter, uint32_t value) {
    return controls_set(parameter, value, false);
}

void pvs_midi_cc(uint8_t controller, uint8_t value) {
    if (value > 127) return;
    if (controller >= 26 && controller <= 29) {
        if (!initialized || storage_edit_active() || boot_request || button_edit) return;
        uint16_t raw[2];
        pots_read(&raw[0], &raw[1]);
        if (controller == 26) {
            delay_ms = (uint16_t)(((uint32_t)value * AUDIO_DELAY_MAX_MS + 63u) / 127u);
            if (pickup[0].context == POT_DELAY_TIME) pickup[0] = (pickup_t){POT_DELAY_TIME, raw[0], false};
            sam_pvs_set_delay(delay_ms, delay_feedback);
        } else if (controller == 27) {
            delay_feedback = (uint8_t)(((uint32_t)value * AUDIO_DELAY_MAX_FEEDBACK + 63u) / 127u);
            if (pickup[1].context == POT_DELAY_FEEDBACK) pickup[1] = (pickup_t){POT_DELAY_FEEDBACK, raw[1], false};
            sam_pvs_set_delay(delay_ms, delay_feedback);
        } else if (controller == 28) {
            delay_mix = (uint8_t)(((uint32_t)value * 100u + 63u) / 127u);
            if (pickup[0].context == POT_DELAY_MIX) pickup[0] = (pickup_t){POT_DELAY_MIX, raw[0], false};
            sam_pvs_set_delay_fx(delay_mix, delay_bits);
        } else {
            delay_bits = (uint8_t)(1u + ((uint32_t)value * 7u + 63u) / 127u);
            if (pickup[1].context == POT_DELAY_BITS) pickup[1] = (pickup_t){POT_DELAY_BITS, raw[1], false};
            sam_pvs_set_delay_fx(delay_mix, delay_bits);
        }
        return;
    }
    if (controller < 20 || controller > 25) return;
    static const char *const names[] = {"speed", "pitch", "mouth", "throat", "rate", "bits"};
    unsigned index = controller - 20;
    uint32_t minimum = index == 4 ? PVS_MIN_RATE : index == 0 || index == 5 ? 1u : 0u;
    uint32_t maximum = index == 4 ? PVS_MAX_RATE : index == 5 ? 8u : 255u;
    uint32_t mapped = minimum + ((uint32_t)value * (maximum - minimum) + 63u) / 127u;
    (void)controls_set(names[index], mapped, true);
}

void pvs_midi_note(uint8_t note, uint8_t velocity) {
    if (!velocity || velocity > 127 || note < 36 || note > 47) return;
    (void)pvs_trigger_key(note - 36);
}

const char *pvs_trigger_key(unsigned button) {
    if (!initialized || boot_request || button_edit || storage_edit_active()) return "unavailable";
    if (button >= 12 || button >= phrases.count) return "range";
    if (sam_pvs_is_busy() && playing_button >= 0) {
        requested_button = (int)button;
        requested_midi = true;
    } else midi_button = (int)button;
    if (sam_pvs_is_busy()) sam_pvs_stop();
    return "ok";
}

void pvs_bank_read(pvs_bank_state_t *state) {
    *state = (pvs_bank_state_t){phrase_revision, bank, phrase_active ? last_button : -1};
}

bool pvs_phrase_chunk(unsigned key, unsigned chunk, pvs_phrase_chunk_t *out) {
    if (key >= 12 || chunk >= 8) return false;
    *out = (pvs_phrase_chunk_t){.revision = phrase_revision, .bank = (uint8_t)bank, .kind = 'E'};
    if (key >= phrases.count) return chunk == 0;
    const phrase_t *phrase = &phrases.item[key];
    while (out->length < sizeof phrase->text && phrase->text[out->length]) ++out->length;
    if (out->length == sizeof phrase->text) return false;
    unsigned offset = chunk * sizeof out->text;
    out->kind = phrase->kind == PHRASE_PHONETIC ? 'P' : 'S';
    out->locks = locks[key].flags;
    if (offset >= out->length && chunk) return true;
    unsigned count = out->length - offset;
    if (count > sizeof out->text) count = sizeof out->text;
    out->count = (uint8_t)count;
    memcpy(out->text, phrase->text + offset, count);
    return true;
}

static void stop_trim(void) {
    trim_request = TRIM_IDLE;
    if (loop_active || marking) {
        sam_pvs_stop();
        sam_pvs_clear_delay();
    }
}

static void select_page(enum sample_page page) {
    stop_trim();
    voice_mode = pitch_mode = bank_mode = false;
    sample_mode = page == PAGE_SAMPLE;
    delay_mode = page == PAGE_DELAY;
    delay_fx_mode = page == PAGE_FX;
    trim_mode = page == PAGE_TRIM;
    edit_end = false;
    reset_key = -1;
    notice_active = false;
    ++trim_revision;
    printf("%s MODE ON\n", page_names[page]);
}

static void request_transport(enum trim_action action) {
    trim_request = have_last_phrase ? action : TRIM_IDLE;
    reset_key = -1;
    notice_active = false;
    if (sam_pvs_is_busy()) sam_pvs_stop();
    if (loop_active || marking) sam_pvs_clear_delay();
}

/* Handle the second edge of A+B or Trim A+C in either order, including a single scan.
 * Consume both mode taps before the selector or lock handlers see them. */
static void sample_keys(matrix_state_t *event) {
    const uint16_t b = 1u << 13;
    const uint16_t loop_keys = (1u << 12) | b;
    const uint16_t snap_keys = (1u << 12) | (1u << 14);
    uint16_t chord = event->down & 0xf000u;
    if ((chord == loop_keys || (trim_mode && chord == snap_keys)) && (event->pressed & chord) &&
        lock_button < 0 && preset_button < 0) {
        bool selecting = selector.pending;
        selector.armed = selector.pending = selector.open = false;
        if (selecting) update_contexts(true);
        unsigned other = chord == loop_keys ? 1 : 2;
        modifier_down[0] = modifier_down[other] = false;
        modifier_used[0] = modifier_used[other] = true;
        event->pressed &= (uint16_t)~chord;
        if (chord == snap_keys) {
            zero_cross = !zero_cross;
            sam_pvs_set_zero_cross(zero_cross);
            reset_key = -1;
            notice_active = false;
            ++trim_revision;
        } else if (!bank_mode) request_transport(loop_active ? TRIM_IDLE : TRIM_LOOP);
        return;
    }
    if (event->pressed & ~b) {
        selector.armed = false;
        if (selector.pending) {
            selector.pending = selector.open = false;
            update_contexts(true);
        }
    }
    if (event->pressed == b && selector.armed && !(event->down & 0xf000u & ~b) &&
        (uint32_t)(event->time_ms - selector.last_tap) <= DOUBLE_MS) {
        selector.pending = true;
        selector.armed = false;
        selector.pressed = event->time_ms;
        selector.page = PAGE_TRIM;
        update_contexts(true);
        selector.anchor = pickup[0].reference;
    }
    if (selector.pending) {
        uint16_t red, blue;
        pots_read(&red, &blue);
        if ((uint32_t)(event->time_ms - selector.pressed) >= HOLD_MS ||
            abs(selector.anchor - red) >= PAGE_STEP) selector.open = true;
        while (abs(selector.anchor - red) >= PAGE_STEP) {
            int step = selector.anchor > red ? 1 : -1;
            selector.page = (selector.page + step + PAGE_COUNT) % PAGE_COUNT;
            selector.anchor -= step * PAGE_STEP;
        }
        if (event->released & b) {
            if (selector.open) {
                select_page(selector.page);
                event->released &= (uint16_t)~b;
                modifier_down[1] = false;
                update_leds();
            }
            selector.pending = selector.open = false;
            update_contexts(true);
        }
    }
    if (!trim_mode || (event->down & 0xf000u) || modifier_down[0] || modifier_down[1] ||
        modifier_down[2] || modifier_down[3] || lock_button >= 0 || preset_button >= 0) return;
    const uint16_t once = 1u << 10;
    if (event->pressed & once) {
        event->pressed &= (uint16_t)~once;
        request_transport(TRIM_ONCE);
        return;
    }
    const uint16_t endpoints = (1u << 9) | (1u << 11);
    if (!(event->pressed & endpoints)) return;
    edit_end = (event->pressed & (1u << 11)) != 0;
    event->pressed &= (uint16_t)~endpoints;
    trim_t *t = current_trim();
    if (t && (event->down & endpoints) == endpoints) {
        /* Audition the full phrase. A second chord cancels the audition. */
        request_transport(marking ? TRIM_IDLE : TRIM_MARK);
        return;
    }
    if (marking && t) {
        uint16_t pos = sam_pvs_play_position();
        if (!edit_end && pos < SAM_TRIM_FULL) {
            mark_in = pos;
            mark_in_set = true;
        } else if (edit_end && pos > mark_in) {
            *t = (trim_t){mark_in, pos};
            sam_pvs_stop();
        }
        ++trim_revision;
        return;
    }
    if (t && reset_key == (int)edit_end && (uint32_t)(event->time_ms - reset_ms) <= DOUBLE_MS) {
        if (edit_end) t->end = SAM_TRIM_FULL;
        else t->start = 0;
        reset_key = -1;
    } else {
        reset_key = (int)edit_end;
        reset_ms = event->time_ms;
    }
    notice_active = false;
    ++trim_revision;
    update_contexts(true);
}

static void apply_mode_tap(unsigned i, uint32_t now) {
    if (trim_mode || loop_active) stop_trim();
    selector.armed = i == 1;
    selector.last_tap = now;
    if (i == 1) {
        select_page(sample_mode ? PAGE_DELAY : delay_mode ? PAGE_FX : PAGE_SAMPLE);
        return;
    }
    bool *modes[] = {&voice_mode, &sample_mode, &pitch_mode, &bank_mode};
    const char *names[] = {"VOICE", "SAMPLE", "PITCH", "BANK"};
    if (i == 0) {
        bool on_voice_speed_pitch = !trim_mode && !sample_mode && !delay_mode && !delay_fx_mode &&
                                    !bank_mode && !pitch_mode && !voice_mode;
        sample_mode = delay_mode = delay_fx_mode = bank_mode = pitch_mode = voice_mode = false;
        trim_mode = false;
        voice_mode = on_voice_speed_pitch;
        printf("VOICE MODE %s\n", voice_mode ? "ON" : "OFF");
        return;
    }
    trim_mode = false;
    bool enable = !*modes[i];
    sample_mode = delay_mode = delay_fx_mode = bank_mode = pitch_mode = voice_mode = false;
    *modes[i] = enable;
    if (bank_mode) {
        bank_scroll_row = 0;
        bank_scroll_col = 0;
        notice_active = false;
    }
    printf("%s MODE %s\n", names[i], enable ? "ON" : "OFF");
}

static void speech_service(void *unused) {
    (void)unused;
    /* Phrase-key and edit requests interrupt playback. Bare mode taps switch
     * immediately in RAM so mode changes stay responsive during delay tails.
     * Chords requiring flash I/O are deferred until audio stops. */
    bool changed_mode = false;
    matrix_task();
    if (deferred_count < DEFERRED_EVENTS) {
        matrix_state_t event = matrix_scan();
        if (!edit_chord(event)) {
            sample_keys(&event);
            bool clear_locks_chord = modifier_down[3] && (event.pressed & (1u << 13));
            for (unsigned i = 0; i < 4; ++i) {
                uint16_t bit = (uint16_t)(1u << (12u + i));
                if (!(event.pressed & bit)) continue;
                if (clear_locks_chord && i == 1) {
                    modifier_used[1] = modifier_used[3] = true;
                    sam_pvs_stop();
                    continue;
                }
                modifier_down[i] = true;
                modifier_used[i] = false;
                event.pressed &= (uint16_t)~bit;
            }
            bool any_mod_down = modifier_down[0] || modifier_down[1] ||
                modifier_down[2] || modifier_down[3];
            if (event.pressed & 0x0fffu) {
                if (any_mod_down || (event.down & 0xf000u)) {
                    if (modifier_down[3]) modifier_used[3] = true;
                    else if (modifier_down[1]) modifier_used[1] = true;
                    else if (modifier_down[2]) modifier_used[2] = true;
                    else if (modifier_down[0]) modifier_used[0] = true;
                    if (loop_active || marking || sam_pvs_in_tail()) sam_pvs_stop();
                } else if (bank_mode) {
                    sam_pvs_stop();
                } else if (playing_button >= 0) {
                    for (unsigned button = 0; button < 12; ++button) {
                        if (!(event.pressed & (1u << button))) continue;
                        if (!pitch_mode && button >= phrases.count) continue;
                        requested_button = (int)button;
                        requested_midi = false;
                        event.pressed &= (uint16_t)~(1u << button);
                        sam_pvs_stop();
                        break;
                    }
                }
            }
            for (unsigned i = 0; i < 4; ++i) {
                uint16_t bit = (uint16_t)(1u << (12u + i));
                if (!(event.released & bit)) continue;
                if (!modifier_used[i]) {
                    apply_mode_tap(i, event.time_ms);
                    changed_mode = true;
                    modifier_down[i] = false;
                    event.released &= (uint16_t)~bit;
                } else if (!deferred_count && !event.pressed && !(event.released & 0x0fffu)) {
                    modifier_down[i] = false;
                    event.released &= (uint16_t)~bit;
                }
            }
            /* A continuous loop cannot wait for the normal phrase end to
             * drain unmodified pad releases. Retain releases used by chords. */
            if ((loop_active || marking) && !any_mod_down && lock_button < 0 && preset_button < 0)
                event.released &= 0xf000u;
            if (event.pressed || event.released) {
                deferred[(deferred_read + deferred_count) % DEFERRED_EVENTS] = event;
                ++deferred_count;
            }
        }
    }
    if (changed_mode) {
        update_contexts(true);
        update_leds();
    }
    ws2812_task();
    storage_console_service();
    if ((loop_active || marking) && storage_edit_requested()) {
        button_edit = true;
        stop_trim();
    }
    uint32_t target = voice.sample_rate;
    if (phrase_active && (active_lock.flags & LOCK_SAMPLE)) {
        target = active_lock.voice.sample_rate;
    } else if (sample_mode && !selector.pending) {
        uint16_t raw1, raw2;
        pots_read(&raw1, &raw2);
        if (pot_moved(0, raw1)) {
            voice.sample_rate = rate_from_raw(raw1);
            target = voice.sample_rate;
        }
    }
    sam_pvs_set_live_rate(target);
    if (delay_mode && !selector.pending) {
        uint16_t raw1, raw2;
        pots_read(&raw1, &raw2);
        bool changed = false;
        if (pot_moved(0, raw1)) {
            uint16_t next_ms = delay_ms_from_raw(raw1);
            if (next_ms != delay_ms) { delay_ms = next_ms; changed = true; }
        }
        if (pot_moved(1, raw2)) {
            uint8_t next_fb = delay_fb_from_raw(raw2);
            if (next_fb != delay_feedback) { delay_feedback = next_fb; changed = true; }
        }
        if (changed) sam_pvs_set_delay(delay_ms, delay_feedback);
    } else if (delay_fx_mode && !selector.pending) {
        uint16_t raw1, raw2;
        pots_read(&raw1, &raw2);
        bool changed = false;
        if (pot_moved(0, raw1)) {
            uint8_t next_mix = delay_mix_from_raw(raw1);
            if (next_mix != delay_mix) { delay_mix = next_mix; changed = true; }
        }
        if (pot_moved(1, raw2)) {
            uint8_t next_bits = delay_bits_from_raw(raw2);
            if (next_bits != delay_bits) { delay_bits = next_bits; changed = true; }
        }
        if (changed) sam_pvs_set_delay_fx(delay_mix, delay_bits);
    }
    display_task_run(changed_mode);
}

static void reset_lock_combo(void) {
    lock_button = -1;
    lock_group = 0;
    lock_cleared = false;
}

static void save_startup(void) {
    if (!storage_save_startup(bank, last_preset)) printf("Unable to save startup state\n");
}

static bool load_bank(unsigned selected, bool save) {
    if (!storage_load_bank(selected, &phrases)) {
        printf("Phrase bank %u load failed\n", selected);
        return false;
    }
    bank = selected;
    bank_scroll_row = 0;
    bank_scroll_col = 0;
    memset(locks, 0, sizeof locks);
    if (!storage_load_locks(bank, locks)) printf("Bank %u lock file unavailable\n", bank);
    ++phrase_revision;
    if (save) save_startup();
    printf("Phrase bank %u loaded (%u phrases)\n", bank, phrases.count);
    if (bank_mode) {
        notice_active = false;
        update_contexts(true);
    } else {
        char title[24];
        snprintf(title,sizeof title,"BANK %u",bank);
        display_notice(title,"LOADED");
    }
    return true;
}

static bool recall_preset(unsigned slot, bool announce, bool save) {
    if (slot < 1 || slot > 12 || !(preset_valid & (1u << (slot - 1u)))) {
        if (announce) printf("PRESET %c IS EMPTY\n", keypad_label(slot - 1));
        return false;
    }
    voice = presets[slot - 1u];
    sam_pvs_set_voice(&voice);
    last_preset = slot;
    if (save) save_startup();
    if (announce) {
        update_contexts(true);
        printf("PRESET %c LOADED\n", keypad_label(slot - 1));
        display_notice("PRESET","LOADED");
        print_voice();
        sam_pvs_say("Preset loaded");
    }
    return true;
}

static void store_preset(unsigned slot) {
    presets[slot - 1u] = voice;
    preset_valid |= (uint16_t)(1u << (slot - 1u));
    if (!storage_save_presets(presets, preset_valid)) {
        printf("Unable to save preset %c\n", keypad_label(slot - 1));
        return;
    }
    printf("PRESET %c STORED\n", keypad_label(slot - 1));
    display_notice("PRESET","STORED");
    print_voice();
    sam_pvs_say("Preset stored");
}

static const char *group_name(uint8_t group) {
    return group == LOCK_PITCH ? "PITCH" : group == LOCK_VOICE ? "VOICE" : "SAMPLE";
}

static void store_lock(void) {
    before_word(NULL);
    phrase_lock_t *lock = &locks[lock_button];
    if (!lock->flags) lock->voice = voice;
    if (lock_group == LOCK_PITCH) {
        lock->voice.speed = voice.speed;
        lock->voice.pitch = voice.pitch;
    } else if (lock_group == LOCK_VOICE) {
        lock->voice.mouth = voice.mouth;
        lock->voice.throat = voice.throat;
    } else {
        lock->voice.sample_rate = voice.sample_rate;
        lock->voice.bit_depth = voice.bit_depth;
    }
    lock->flags |= lock_group;
    ++phrase_revision;
    if (!storage_save_locks(bank, locks)) printf("Unable to save phrase locks\n");
    else display_notice("PARAMETER","LOCKED");
    printf("%s LOCK STORED: bank%u key %c flags%u\n", group_name(lock_group), bank, keypad_label((unsigned)lock_button), lock->flags);
}

static void clear_lock(void) {
    locks[lock_button].flags &= (uint8_t)~lock_group;
    ++phrase_revision;
    if (!storage_save_locks(bank, locks)) printf("Unable to save phrase locks\n");
    printf("%s LOCK CLEARED: bank%u key %c\n", group_name(lock_group), bank, keypad_label((unsigned)lock_button));
    lock_cleared = true;
}

static bool next_slice(uint16_t *start, uint16_t *end) {
    if (!loop_active || button_edit || boot_request) return false;
    *start = current_trim()->start;
    *end = current_trim()->end;
    return true;
}

static void speak_phrase(unsigned button, bool from_midi, enum trim_action action) {
    /* Restart only after the renderer unwinds; never recurse into SAM. */
    for (;;) {
        requested_button = -1;
        if (action != TRIM_IDLE) {
            /* Replay the remembered phrase even if the bank has since changed. */
            if (!have_last_phrase || bank_mode) return;
            button = (unsigned)last_button;
            active_ratio_q20 = PITCH_RATIO_ONE;
        } else if (pitch_mode && !from_midi) {
            if (!have_last_phrase) {
                printf("No previous phrase\n");
                return;
            }
            active_ratio_q20 = pitch_ratios_q20[button];
            printf("Pitch mode %s: previous phrase %c\n", pitch_names[button], keypad_label((unsigned)last_button));
        } else {
            before_word(NULL);
            if (button >= phrases.count) {
                printf("No phrase assigned to key %c\n", keypad_label(button));
                return;
            }
            last_phrase = phrases.item[button];
            last_lock = locks[button];
            bool changed_target = !have_last_phrase || last_bank != bank || last_button != (int)button;
            last_button = (int)button;
            last_bank = bank;
            have_last_phrase = true;
            reset_key = -1;
            if (trim_mode && changed_target) update_contexts(true);
            active_ratio_q20 = PITCH_RATIO_ONE;
        }
        active_lock = last_lock;
        phrase_active = true;
        printf("%c: %s (locks:%u)\n", keypad_label((unsigned)last_button), last_phrase.text, active_lock.flags);
        bool ok;
        playing_button = (int)button;
        effective_voice();
        trim_t bounds = *current_trim();
        loop_active = action == TRIM_LOOP;
        marking = action == TRIM_MARK;
        mark_in_set = false;
        mark_in = 0;
        ++trim_revision;
        bool phonetic = last_phrase.kind == PHRASE_PHONETIC;
        if (marking)
            ok = sam_pvs_loop(last_phrase.text, phonetic, 0, SAM_TRIM_FULL, next_slice);
        else if (loop_active)
            ok = sam_pvs_loop(last_phrase.text, phonetic, bounds.start, bounds.end, next_slice);
        else
            ok = sam_pvs_play(last_phrase.text, phonetic, bounds.start, bounds.end);
        loop_active = false;
        if (marking) {
            marking = false;
            if (trim_mode) update_contexts(true);
        }
        ++trim_revision;
        playing_button = -1;
        phrase_active = false;
        active_ratio_q20 = PITCH_RATIO_ONE;
        sam_pvs_set_voice(&voice);
        if (requested_button >= 0 && !button_edit && !boot_request) {
            trim_request = action = TRIM_IDLE;
            button = (unsigned)requested_button;
            from_midi = requested_midi;
            continue;
        }
        if (trim_request != TRIM_IDLE && !bank_mode && !button_edit && !boot_request) {
            action = trim_request;
            trim_request = TRIM_IDLE;
            continue;
        }
        if (!ok) printf("Speech rejected or interrupted\n");
        break;
    }
}

void pvs_reload_storage(void) {
    if (sam_pvs_is_busy() || storage_edit_active()) return;
    preset_valid = 0;
    memset(presets, 0, sizeof presets);
    storage_load_presets(presets, &preset_valid);
    unsigned selected = 1, preset = 0;
    storage_load_startup(&selected, &preset);
    if (!load_bank(selected, false) && !load_bank(1, false)) {
        memset(&phrases, 0, sizeof phrases);
        memset(locks, 0, sizeof locks);
        bank = 1;
        ++phrase_revision;
        printf("No readable phrase bank\n");
    }
    last_preset = 0;
    if (preset) recall_preset(preset, false, false);
    update_contexts(true);
    sam_pvs_set_voice(&voice);
}

void pvs_print_status(void) {
    if (!initialized) return;
    pvs_build_print_status();
    oled_print_status();
    printf("PVS native SAM: bank%u startup preset%c phrases%u storage:%s\n",
           bank, last_preset ? keypad_label(last_preset - 1) : '-', phrases.count,
           storage_edit_active() ? "USB EDIT" : storage_is_ready() ? "mounted" : "factory fallback");
    printf("Keypad: A=Voice(Speed/Pitch<->Mouth/Throat) B=Sample/Delay/DelayFX C=Chromatic D=Bank/preset; A+D=USB edit; B+C=BOOTSEL\n");
    print_voice();
    trim_t *t = current_trim();
    if (t) {
        trim_t shown = *t;
        sam_pvs_trim_display(&shown.start, &shown.end);
        printf("Trim bank%u key%c: %u..%u / 10000 %s ZC:%s\n", last_bank,
               keypad_label((unsigned)last_button), shown.start, shown.end,
               loop_active ? "LOOP" : marking ? "MARK" : phrase_active ? "ONE SHOT" : "STOP",
               zero_cross ? "on" : "off");
    }
    printf("Delay:%ums Fdbk:%u%% Mix:%u%% Bits:%u LPF\n",
           (unsigned)delay_ms, (unsigned)delay_feedback,
           (unsigned)delay_mix, (unsigned)delay_bits);
    printf("Modes sample:%u delay:%u delayfx:%u bank:%u pitch:%u voice:%u; word modulation ON\n",
           sample_mode, delay_mode, delay_fx_mode, bank_mode, pitch_mode, voice_mode);
    printf("Pot1:%s %s Pot2:%s %s\n", context_names[pickup[0].context], pickup[0].active ? "active" : "waiting",
           context_names[pickup[1].context], pickup[1].active ? "active" : "waiting");
    matrix_print_status();
    pots_print_status();
    sam_pvs_print_status();
    pvs_memory_print_status();
    printf("USB MIDI: channel 1; CC20-25 speed/pitch/mouth/throat/rate/bits; CC26-29 delay time/fb/mix/bits; notes36-47 phrase keys\n");
    printf("WS2812 GP22: PIO1 SM1, eight LEDs; USB serial: ? for commands\n");
}

void pvs_init(void) {
    for (unsigned i = 0; i < 12; ++i)
        for (unsigned j = 0; j < 12; ++j) trims[i][j] = (trim_t){0, SAM_TRIM_FULL};
    sam_pvs_init();
    sam_pvs_set_zero_cross(zero_cross);
    matrix_init();
    pots_init();
    ws2812_init();
    oled_init();
    storage_init();
    storage_set_status_callback(pvs_print_status);
    sam_pvs_set_service_callback(speech_service, NULL);
    sam_pvs_set_word_callback(before_word, NULL);
    pvs_memory_init();
    display_cache.valid = false;
    sam_pvs_set_delay(delay_ms, delay_feedback);
    sam_pvs_set_delay_fx(delay_mix, delay_bits);
    initialized = true;
    pvs_reload_storage();
    update_leds();
    pvs_print_status();
    printf("A voice (speed/pitch <-> mouth/throat); B sample->delay->delayfx; C chromatic; D bank browser / hold+phrase key presets\n"
           "Tap B then hold B: pot1 selects Trim/Sample/Delay/Delay FX. A+B loop. Trim: * start, # end, 0 once, *+# mark, A+C zero cross.\n"
           "Hold B/C/A + phrase: release stores sample/pitch/voice lock; hold2s clears\n"
           "Hold D + phrase: release loads preset; hold2s stores. Hold D + B clears bank locks.\n"
           "A+D: USB edit; B+C or serial bootsel: firmware update. Repress playing phrase to restart.\n");
}

void pvs_task(void) {
    if (boot_prepared) oled_task();
    else display_task();
    storage_console_service();
    ws2812_task();
    if (boot_request) {
        if (!sam_pvs_is_busy() && !storage_edit_active() && !boot_ready) {
            if (!boot_prepared && storage_prepare_bootsel()) {
                boot_prepared = true;
                boot_screen_started = time_us_32();
                oled_flash_screen(pvs_build_number());
            } else if (!boot_prepared) {
                boot_request = false;
                printf("BOOTSEL cancelled: storage could not be synchronized.\n");
            }
            if (boot_prepared && (uint32_t)(time_us_32()-boot_screen_started) >= 1500000u)
                boot_ready = true;
        }
        return;
    }
    if (!sam_pvs_is_busy() && storage_format_requested()) {
        if (!storage_format_factory()) printf("Storage factory format failed or refused\n");
    }
    bool serial_edit = !sam_pvs_is_busy() && storage_edit_requested();
    if (!sam_pvs_is_busy() && (button_edit || serial_edit)) {
        button_edit = false;
        if (storage_begin_edit()) {
            stop_trim();
            deferred_count = deferred_read = 0;
            reset_lock_combo();
            preset_button = -1;
            preset_stored = false;
            bank_mode = false;
            selector.armed = selector.pending = selector.open = trim_mode = false;
            delay_mode = false;
            delay_fx_mode = false;
            sam_pvs_clear_delay();
            memset(modifier_down, 0, sizeof modifier_down);
            memset(modifier_used, 0, sizeof modifier_used);
            modifier_used[0] = modifier_used[3] = true;
            update_leds();
        }
    }
    if (storage_edit_active()) {
        midi_button = -1;
        /* Drain events during editing so edits cannot enqueue speech. */
        (void)edit_chord(matrix_scan());
        return;
    }
    if (storage_reload_pending()) pvs_reload_storage();
    if (midi_button >= 0) {
        unsigned button = (unsigned)midi_button;
        midi_button = -1;
        speak_phrase(button, true, TRIM_IDLE);
    }
    matrix_state_t state;
    if (deferred_count) {
        state = deferred[deferred_read];
        deferred_read = (deferred_read + 1) % DEFERRED_EVENTS;
        --deferred_count;
    } else state = matrix_scan();
    if (edit_chord(state)) return;
    sample_keys(&state);
    uint32_t now = state.time_ms;
    for (unsigned i = 0; i < 4; ++i) {
        if (state.pressed & (1u << (12u + i))) {
            modifier_down[i] = true;
            modifier_used[i] = false;
        }
    }
    if (modifier_down[3] && (state.pressed & (1u << 13))) {
        modifier_used[1] = modifier_used[3] = true;
        reset_lock_combo();
        preset_button = -1;
        preset_stored = false;
        memset(locks, 0, sizeof locks);
        ++phrase_revision;
        if (!storage_save_locks(bank, locks)) printf("Unable to save cleared locks\n");
        printf("ALL PARAMETER LOCKS CLEARED: bank%u\n", bank);
    }
    if (modifier_down[3] && preset_button < 0) {
        for (unsigned button = 0; button < 12; ++button) {
            if (state.pressed & (1u << button)) {
                modifier_used[3] = true;
                preset_button = (int)button;
                preset_started = now;
                preset_stored = false;
                printf("PRESET key %c: release loads; hold2s stores\n", keypad_label(button));
                break;
            }
        }
    }
    if (preset_button >= 0) {
        uint16_t bit = (uint16_t)(1u << preset_button);
        uint32_t elapsed = now - preset_started;
        /* Release duration also handles a hold fully captured during speech. */
        if (!preset_stored && elapsed >= PVS_PRESET_HOLD_MS && ((state.down | state.released) & bit)) {
            store_preset((unsigned)preset_button + 1u);
            preset_stored = true;
        }
        if (state.released & bit) {
            if (!preset_stored) recall_preset((unsigned)preset_button + 1u, true, true);
            preset_button = -1;
            preset_stored = false;
        }
    }
    if (!modifier_down[3] && lock_button < 0 && preset_button < 0) {
        for (unsigned button = 0; button < 12; ++button) {
            if (!(state.pressed & (1u << button))) continue;
            int modifier = modifier_down[1] ? 1 : modifier_down[2] ? 2 : modifier_down[0] ? 0 : -1;
            if (modifier < 0) break;
            modifier_used[modifier] = true;
            lock_group = modifier == 1 ? LOCK_SAMPLE : modifier == 2 ? LOCK_PITCH : LOCK_VOICE;
            lock_button = (int)button;
            lock_started = now;
            lock_cleared = false;
            printf("%s LOCK key %c: release stores; hold2s clears\n", group_name(lock_group), keypad_label(button));
            break;
        }
    }
    if (lock_button >= 0) {
        uint16_t bit = (uint16_t)(1u << lock_button);
        uint32_t elapsed = now - lock_started;
        /* Release duration also handles a hold fully captured during speech. */
        if (!lock_cleared && elapsed >= PVS_LOCK_HOLD_MS && ((state.down | state.released) & bit)) clear_lock();
        if (state.released & bit) {
            if (!lock_cleared) store_lock();
            reset_lock_combo();
        }
    }
    /* A bare mode-button release selects one mode: A cycles Voice
     * (Speed/Pitch <-> Mouth/Throat), B cycles Sample -> Delay -> Delay FX -> Sample,
     * and C/D toggle Chromatic and Bank. Used preset/lock/edit chords never select a mode. */
    bool changed_mode = false;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(state.released & (1u << (12u + i))) || modifier_used[i]) continue;
        apply_mode_tap(i, now);
        changed_mode = true;
    }
    if (changed_mode) {
        update_contexts(true);
        update_leds();
    }
    /* Clear released modifier latches even in bank mode so a modifier cannot stick. */
    for (unsigned i = 0; i < 4; ++i)
        if (state.released & (1u << (12u + i))) modifier_down[i] = false;
    bool modifier = lock_button >= 0 || preset_button >= 0;
    for (unsigned i = 0; i < 4; ++i) modifier |= modifier_down[i];
    if (bank_mode) {
        if (!modifier) {
            for (unsigned button = 0; button < 12; ++button) {
                if (state.pressed & (1u << button)) {
                    load_bank(button + 1u, true);
                    break;
                }
            }
        }
        return;
    }
    if (!modifier) {
        if (trim_request != TRIM_IDLE) {
            enum trim_action action = trim_request;
            trim_request = TRIM_IDLE;
            speak_phrase((unsigned)last_button, false, action);
            return;
        }
        for (unsigned button = 0; button < 12; ++button)
            if (state.pressed & (1u << button)) speak_phrase(button, false, TRIM_IDLE);
    }
}
