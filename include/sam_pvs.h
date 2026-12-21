#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { uint8_t speed,pitch,mouth,throat; uint32_t sample_rate; uint8_t bit_depth; } sam_voice_t;
void sam_pvs_init(void);
void sam_pvs_set_voice(const sam_voice_t *voice);
void sam_pvs_set_live_rate(uint32_t sample_rate);
void sam_pvs_set_delay(uint16_t time_ms, uint8_t feedback_pct);
void sam_pvs_set_delay_fx(uint8_t mix_pct, uint8_t bit_depth);
void sam_pvs_clear_delay(void);
void sam_pvs_set_service_callback(void (*callback)(void *), void *context);
void sam_pvs_set_word_callback(void (*callback)(void *), void *context);
bool sam_pvs_say(const char *text);
bool sam_pvs_say_phonetic(const char *phonemes);
/* Phrase bounds are hundredths of a percent, with an exclusive end. */
#define SAM_TRIM_FULL 10000u
void sam_pvs_set_zero_cross(bool enabled);
/* Convert manual percentages to the audible display positions, if available. */
void sam_pvs_trim_display(uint16_t *start, uint16_t *end);
bool sam_pvs_play(const char *text, bool phonetic, uint16_t start, uint16_t end);
/* Called at the end of each pass. Return false to finish and drain audio. */
typedef bool (*sam_repeat_fn)(uint16_t *start, uint16_t *end);
bool sam_pvs_loop(const char *text, bool phonetic, uint16_t start, uint16_t end,
                  sam_repeat_fn next_pass);
/* Audible position on the full waveform, in hundredths of a percent. */
uint16_t sam_pvs_play_position(void);
/* 128 peak amplitudes from the last complete dry phrase, or NULL. */
const uint8_t *sam_pvs_waveform(void);
bool sam_pvs_is_busy(void);
bool sam_pvs_in_tail(void);
void sam_pvs_stop(void);
void sam_pvs_print_status(void);

/* Completed cached segments reused since boot (diagnostics/tests). */
unsigned sam_pvs_cache_hits(void);
