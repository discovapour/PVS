#include "sam_pvs.h"
#include "audio_delay.h"
#include "pvs_memory.h"
#include "sam_engine.h"
#include "audio_pwm.h"
#include "zero_cross.h"
#include "pvs_config.h"
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static sam_voice_t voice = {72, 96, 128, 128, 22050, 8};
static sam_phonemes_t phonemes;
static char phonetic_text[SAM_PHONEME_CAPACITY];
static bool busy, cancelled, stream_open, in_tail;
#define CACHE_SEGMENTS 96u
typedef struct { size_t offset, count; uint8_t speed, pitch, mouth, throat; } cache_segment_t;
static cache_segment_t segments[CACHE_SEGMENTS];
static char cache_text[PVS_MAX_PHRASE];
static bool cache_phonetic, capturing, capture_overflow;
static size_t cache_used, segment_count, segment_cursor, capture_start;
static uint8_t *cache_pcm;
static size_t cache_capacity;
static unsigned cache_hits, cache_misses;

/* Compact a streaming envelope in place. A phrase can exceed the PCM cache.
 * Keep the finished preview separate so preset announcements never replace it. */
static uint8_t peaks[256], waveform[128];
static uint32_t position, bucket_size, first, limit, preview_length;
static bool measuring, collecting, preview_matches, repeating;
static sam_voice_t preview_voice;
static bool zero_cross, probing;
static zc_edge_t edges[2];
static struct {
    bool valid;
    uint16_t start, end;
    uint32_t cuts[2];
} snap;

void sam_pvs_set_zero_cross(bool enabled) { zero_cross = enabled; }

/* A long phrase need not fit in RAM. Retain only the two neighbourhoods
 * during a silent pass, including any punctuation silence. */
static void probe_edges(const uint8_t *pcm, uint32_t count) {
    for (unsigned i = 0; i < 2; ++i) {
        zc_edge_t *edge = &edges[i];
        uint32_t lo = position > edge->lo ? position : edge->lo;
        uint32_t hi = position + count < edge->hi ? position + count : edge->hi;
        if (lo >= hi) continue;
        uint8_t *dest = edge->pcm + (lo - edge->lo);
        if (pcm) memcpy(dest, pcm + (lo - position), hi - lo);
        else memset(dest, 128, hi - lo);
    }
}

/* Record changes of loop bounds, not individual passes. At 8 kHz the
 * 4096-sample DMA queue can span eleven 50 ms knob updates. */
typedef struct { uint64_t offset; uint32_t start, length; } play_window_t;
static play_window_t windows[16];
static unsigned window_count;
static uint64_t written;

const uint8_t *sam_pvs_waveform(void) { return preview_length ? waveform : NULL; }

static bool matches_preview_voice(void) {
    return voice.speed == preview_voice.speed && voice.pitch == preview_voice.pitch &&
           voice.mouth == preview_voice.mouth && voice.throat == preview_voice.throat &&
           voice.sample_rate == preview_voice.sample_rate;
}

static void record_peaks(const uint8_t *pcm, size_t count) {
    uint32_t at = position;
    while (count) {
        if (at == sizeof peaks * bucket_size) {
            for (unsigned i = 0; i < sizeof peaks / 2; ++i) {
                uint8_t a = peaks[2*i], b = peaks[2*i+1];
                peaks[i] = a > b ? a : b;
            }
            memset(peaks + sizeof peaks / 2, 0, sizeof peaks / 2);
            bucket_size *= 2;
        }
        unsigned bin = at / bucket_size;
        size_t n = bucket_size - (at % bucket_size);
        if (n > count) n = count;
        if (pcm) {
            for (size_t i = 0; i < n; ++i) {
                int v = (int)*pcm++ - 128;
                if (v < 0) v = -v;
                if (v > peaks[bin]) peaks[bin] = (uint8_t)v;
            }
        }
        at += n;
        count -= n;
    }
}

static void publish_preview(void) {
    preview_length = position;
    if (!position) return;
    for (unsigned x = 0; x < sizeof waveform; ++x) {
        uint32_t lo = (uint64_t)x * position / sizeof waveform / bucket_size;
        uint32_t hi = (((uint64_t)(x+1) * position - 1) / sizeof waveform) / bucket_size;
        waveform[x] = peaks[lo];
        for (uint32_t b = lo + 1; b <= hi; ++b)
            if (peaks[b] > waveform[x]) waveform[x] = peaks[b];
    }
}

static void (*service_callback)(void *), (*word_callback)(void *);
static void *service_context, *word_context;

unsigned sam_pvs_cache_hits(void) { return cache_hits; }

void sam_pvs_init(void) { audio_pwm_init(voice.sample_rate); }
void sam_pvs_print_status(void) {
    size_t capacity;
    (void)pvs_sample_buffer(&capacity);
    printf("Board:%s CPU:%luMHz SAM upstream C renderer\n", PICO_BOARD,
           (unsigned long)(clock_get_hz(clk_sys) / 1000000u));
    audio_pwm_print_status();
    printf("Sample cache: %lu/%luB, %lu segments, hits%u renders%u\n",
           (unsigned long)cache_used, (unsigned long)capacity,
           (unsigned long)segment_count, cache_hits, cache_misses);
}
void sam_pvs_set_voice(const sam_voice_t *selected) {
    if (!selected) return;
    voice = *selected;
    if (!voice.speed) voice.speed = 1;
    if (voice.bit_depth < 1) voice.bit_depth = 1;
    if (voice.bit_depth > 8) voice.bit_depth = 8;
    sam_pvs_set_live_rate(voice.sample_rate);
}
void sam_pvs_set_live_rate(uint32_t rate) {
    if (rate < PVS_MIN_RATE) rate = PVS_MIN_RATE;
    if (rate > PVS_MAX_RATE) rate = PVS_MAX_RATE;
    voice.sample_rate = rate;
    audio_pwm_set_rate(rate);
}
void sam_pvs_set_delay(uint16_t time_ms, uint8_t feedback_pct) {
    audio_delay_set(time_ms, feedback_pct);
}
void sam_pvs_set_delay_fx(uint8_t mix_pct, uint8_t bit_depth) {
    audio_delay_set_fx(mix_pct, bit_depth);
}
void sam_pvs_clear_delay(void) {
    audio_delay_clear();
}
void sam_pvs_set_service_callback(void (*callback)(void *), void *context) {
    service_callback = callback;
    service_context = context;
    audio_pwm_set_service_callback(callback, context);
}
void sam_pvs_set_word_callback(void (*callback)(void *), void *context) {
    word_callback = callback;
    word_context = context;
}
bool sam_pvs_is_busy(void) { return busy; }
bool sam_pvs_in_tail(void) { return in_tail; }
void sam_pvs_stop(void) { cancelled = true; audio_pwm_stop(); }

static void service(void) {
    if (service_callback) service_callback(service_context);
    tight_loop_contents();
}
static bool write_pcm(const uint8_t *pcm, size_t count) {
    if (repeating) written += count;
    return audio_pwm_write(pcm, count);
}
/* Clip only at the output. The word cache always contains the original PCM. */
static bool emit_pcm(const uint8_t *samples, size_t count) {
    if (probing) probe_edges(samples, count);
    if (collecting) record_peaks(samples, count);
    uint32_t at = position;
    position += count;
    if (measuring || position <= first || at >= limit) {
        service();
        return !cancelled;
    }
    size_t skip = at < first ? first - at : 0;
    if (position > limit) count = limit - at;
    return !cancelled && write_pcm(samples + skip, count - skip);
}
static bool pcm_sink(const uint8_t *samples, size_t count, void *unused) {
    (void)unused;
    if (capturing && !capture_overflow) {
        if (count <= cache_capacity - cache_used) {
            memcpy(cache_pcm + cache_used, samples, count);
            cache_used += count;
        } else capture_overflow = true;
    }
    return emit_pcm(samples, count);
}
static void begin_word_audio(void) {
    if (measuring) return;
    if (!stream_open) {
        audio_pwm_begin(voice.bit_depth);
        stream_open = true;
    } else {
        audio_pwm_set_bits(voice.bit_depth);
    }
}
static bool finish_word_audio(bool okay) {
    if (measuring) return okay && !cancelled;
    if (!okay || cancelled) {
        audio_pwm_stop();
        stream_open = false;
        return false;
    }
    if (!repeating && !audio_delay_active()) {
        okay = audio_pwm_end();
        stream_open = false;
    }
    return okay && !cancelled;
}
static bool stream_silence(size_t sample_count) {
    uint8_t silence[128];
    memset(silence, 128, sizeof silence);
    while (sample_count && !cancelled) {
        size_t chunk = sample_count > sizeof silence ? sizeof silence : sample_count;
        if (!write_pcm(silence, chunk)) return false;
        sample_count -= chunk;
    }
    return !cancelled;
}
static bool drain_delay_tail(void) {
    uint64_t written = 0;
    in_tail = true;
    while (!cancelled && audio_delay_has_tail()) {
        if (!stream_silence(128u)) break;
        if (audio_delay_is_self_oscillating()) {
            written = 0;
        } else {
            uint64_t max_samples = ((uint64_t)AUDIO_DELAY_MAX_TAIL_MS * voice.sample_rate) / 1000u;
            written += 128u;
            if (written >= max_samples) break;
        }
    }
    in_tail = false;
    return !cancelled;
}
static bool render_word(const char *text, bool phonetic) {
    size_t index = segment_cursor++;
    cache_segment_t key = {0, 0, voice.speed, voice.pitch, voice.mouth, voice.throat};
    if (index < segment_count) {
        cache_segment_t *entry = &segments[index];
        if (entry->speed == key.speed && entry->pitch == key.pitch &&
            entry->mouth == key.mouth && entry->throat == key.throat) {
            ++cache_hits;
            if (!collecting && position + entry->count <= first) {
                position += entry->count;
                service();
                return !cancelled;
            }
            begin_word_audio();
            bool okay = true;
            size_t n = !collecting && first > position ? first - position : 0;
            position += n;
            while (n < entry->count && okay && !cancelled && position < limit) {
                size_t count = entry->count - n;
                if (count > 128) count = 128;
                okay = emit_pcm(cache_pcm + entry->offset + n, count);
                n += count;
            }
            return finish_word_audio(okay);
        }
        cache_used = entry->offset;
        segment_count = index;
    }
    ++cache_misses;
    if (!phonetic) {
        if (!sam_recite(text, phonetic_text, sizeof phonetic_text)) return false;
        text = phonetic_text;
    }
    if (phonetic) {
        if (!sam_parse(text, &phonemes)) {
            /* Supplied banks include legacy HWAAN and ...NEHTIHCS... spellings.
             * Python warns and skips their unrecognized letters. Retain that
             * compatibility, while rejecting control bytes and invalid signs. */
            for (const unsigned char *c = (const unsigned char *)text; *c; ++c)
                if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                      (*c >= '1' && *c <= '8') || strchr("/.,?-", *c))) return false;
            if (!sam_parse_recited(text, &phonemes) || !phonemes.count) return false;
            printf("SAM: skipped unrecognized legacy phoneme letters in %s\n", text);
        }
    } else if (!sam_parse_recited(text, &phonemes)) return false;
    capture_start = cache_used;
    capturing = cache_pcm && index == segment_count && index < CACHE_SEGMENTS;
    capture_overflow = false;
    begin_word_audio();
    bool okay = sam_render(&phonemes, voice.speed, voice.pitch, voice.mouth,
                           voice.throat, pcm_sink, NULL);
    okay = finish_word_audio(okay);
    if (capturing) {
        if (okay && !cancelled && !capture_overflow) {
            key.offset = capture_start;
            key.count = cache_used - capture_start;
            segments[segment_count++] = key;
        } else cache_used = capture_start;
    }
    capturing = false;
    return okay && !cancelled;
}
static unsigned punctuation_pause(char c) {
    switch (c) {
        case '.': case ',': return 150;
        case '!': case '?': return 400;
        case ';': case ':': return 250;
        default: return 0;
    }
}
static bool pause_ms(unsigned milliseconds) {
    uint32_t count = (uint64_t)milliseconds * voice.sample_rate / 1000u;
    if (probing) probe_edges(NULL, count);
    if (collecting) record_peaks(NULL, count);
    uint32_t at = position;
    position += count;
    if (measuring || position <= first || at >= limit) return !cancelled;
    uint32_t begin = at < first ? first : at;
    uint32_t end = position > limit ? limit : position;
    if (repeating || (stream_open && audio_delay_active())) {
        if (!stream_open) begin_word_audio();
        return stream_silence(end - begin);
    }
    if (end - begin != count) milliseconds = (end - begin) * 1000u / voice.sample_rate;
    absolute_time_t until = make_timeout_time_ms(milliseconds);
    while (!cancelled && !time_reached(until)) service();
    return !cancelled;
}

static bool render_pass(const char *text, size_t total, bool phonetic) {
    segment_cursor = 0;
    position = 0;
    bool okay = true;
    size_t at = 0;
    char word[PVS_MAX_PHRASE];
    while (at < total && okay && !cancelled && position < limit) {
        while (at < total && isspace((unsigned char)text[at])) ++at;
        size_t start = at;
        while (at < total && !isspace((unsigned char)text[at])) ++at;
        size_t length = at - start;
        if (!length) break;
        memcpy(word, text + start, length);
        word[length] = '\0';
        if (!measuring && word_callback) word_callback(word_context);
        if (collecting && !matches_preview_voice()) preview_matches = false;
        if (cancelled) break;
        if (phonetic) {
            /* /H and /X are actual two-character SAM phonemes. Strip an
             * optional leading slash only when it is a prefix convention. */
            char *part = word;
            if (part[0] == '/' && toupper((unsigned char)part[1]) != 'H' &&
                toupper((unsigned char)part[1]) != 'X') ++part;
            okay = render_word(part, true);
        } else {
            /* Match SAM._split_token: punctuation separates subwords and adds
             * its pause without introducing another word-modulation update. */
            size_t begin = 0;
            for (size_t i = 0; i <= length && okay && !cancelled && position < limit; ++i) {
                unsigned pause = punctuation_pause(word[i]);
                if (i != length && !pause) continue;
                word[i] = '\0';
                if (i > begin) {
                    okay = render_word(word + begin, false);
                    if (okay && pause) okay = pause_ms(pause);
                }
                begin = i + 1;
            }
        }
        service();
    }
    return okay && !cancelled;
}

static bool finish_stream(bool okay) {
    if (stream_open) {
        if (okay && !cancelled && audio_delay_active()) okay = drain_delay_tail();
        if (okay && !cancelled) okay = audio_pwm_end();
        else audio_pwm_stop();
        stream_open = false;
    }
    return okay && !cancelled;
}

static bool resolve_snap(uint16_t start, uint16_t end, bool allow_probe) {
    if (!zero_cross || (!start && end == SAM_TRIM_FULL) || !preview_length ||
        !preview_matches || measuring || collecting) return false;
    if (snap.valid && snap.start == start && snap.end == end) return true;
    bool cached = cache_used == preview_length;
    if (!cached && !allow_probe) return false;
    uint32_t left = (uint64_t)preview_length * start / SAM_TRIM_FULL;
    uint32_t right = ((uint64_t)preview_length * end + SAM_TRIM_FULL - 1u) / SAM_TRIM_FULL;
    /* Keep each search on its own side of the midpoint for very short cuts. */
    unsigned radius = (right - left - 1u) / 2;
    if (radius > ZC_RADIUS) radius = ZC_RADIUS;
    zc_prepare(&edges[0], left, preview_length, radius);
    zc_prepare(&edges[1], right, preview_length, radius);
    if (cached) {
        for (unsigned i = 0; i < 2; ++i)
            memcpy(edges[i].pcm, cache_pcm + edges[i].lo, edges[i].hi - edges[i].lo);
    } else {
        uint32_t old_first = first, old_limit = limit, old_position = position;
        first = edges[0].hi ? edges[0].lo : edges[1].lo;
        limit = edges[1].hi ? edges[1].hi : edges[0].hi;
        probing = measuring = true;
        bool complete = render_pass(cache_text, strlen(cache_text), cache_phonetic) && position >= limit;
        probing = measuring = false;
        first = old_first;
        limit = old_limit;
        position = old_position;
        if (!complete || !zero_cross) return false;
    }
    zc_resolve(edges, snap.cuts);
    snap.start = start;
    snap.end = end;
    snap.valid = true;
    return true;
}

void sam_pvs_trim_display(uint16_t *start, uint16_t *end) {
    if (!resolve_snap(*start, *end, false)) return;
    uint16_t left = ((uint64_t)snap.cuts[0] * SAM_TRIM_FULL + preview_length/2) / preview_length;
    uint16_t right = ((uint64_t)snap.cuts[1] * SAM_TRIM_FULL + preview_length/2) / preview_length;
    if (left < right) { *start = left; *end = right; }
}

static void set_window(uint16_t start, uint16_t end, size_t buffered) {
    uint32_t previous_first = first, previous_limit = limit;
    if (resolve_snap(start, end, true)) {
        first = snap.cuts[0];
        limit = snap.cuts[1];
    } else {
        first = (uint64_t)preview_length * start / SAM_TRIM_FULL;
        limit = ((uint64_t)preview_length * end + SAM_TRIM_FULL - 1u) / SAM_TRIM_FULL;
    }
    if (limit <= first || (first == previous_first && limit == previous_limit)) return;
    if (window_count == sizeof windows / sizeof windows[0]) {
        --window_count;
        memmove(windows, windows+1, window_count * sizeof windows[0]);
    }
    windows[window_count++] = (play_window_t){written + buffered, first, limit - first};
}

uint16_t sam_pvs_play_position(void) {
    if (!busy || measuring || !preview_length || !stream_open || cancelled) return 0;
    if (in_tail) return SAM_TRIM_FULL;
    size_t pending = audio_pwm_pending();
    uint32_t audible;
    if (repeating && window_count) {
        uint64_t played = written > pending ? written - pending : 0;
        unsigned i = window_count - 1;
        while (i && windows[i].offset > played) --i;
        const play_window_t *w = &windows[i];
        uint64_t elapsed = played > w->offset ? played - w->offset : 0;
        audible = w->start + elapsed % w->length;
    } else {
        uint32_t at = position < limit ? position : limit;
        audible = at > pending ? at - pending : 0;
        if (audible < first) audible = first;
    }
    if (audible >= preview_length) return SAM_TRIM_FULL;
    return (uint16_t)((uint64_t)audible * SAM_TRIM_FULL / preview_length);
}

/* Reuse complete dry PCM as a ring. Batch short loops so even a one-sample
 * window services the hardware once per audio block, not once per sample. */
static bool cached_loop(sam_repeat_fn next_pass, uint16_t start, uint16_t end) {
    uint8_t block[128];
    size_t used = 0;
    begin_word_audio();
    while (!cancelled) {
        uint32_t at = first;
        while (at < limit && !cancelled) {
            size_t count = limit - at;
            if (count > sizeof block - used) count = sizeof block - used;
            memcpy(block + used, cache_pcm + at, count);
            at += count;
            position = at;
            used += count;
            if (used == sizeof block) {
                if (!write_pcm(block, used)) return false;
                used = 0;
            }
        }
        if (cancelled || !next_pass(&start, &end)) break;
        if (start >= end || end > SAM_TRIM_FULL) return false;
        set_window(start, end, used);
    }
    return !cancelled && (!used || write_pcm(block, used));
}

static bool speak(const char *text, bool phonetic, bool phrase, uint16_t start, uint16_t end,
                  sam_repeat_fn next_pass) {
    if (!text || busy || start >= end || end > SAM_TRIM_FULL) return false;
    size_t total = 0;
    while (total < PVS_MAX_PHRASE && text[total]) ++total;
    if (total == PVS_MAX_PHRASE) return false;
    cache_pcm = pvs_sample_buffer(&cache_capacity);
    if (strcmp(cache_text, text) || cache_phonetic != phonetic) {
        memcpy(cache_text, text, total + 1);
        cache_phonetic = phonetic;
        cache_used = segment_count = 0;
        preview_matches = false;
    }
    busy = true;
    cancelled = false;
    written = window_count = 0;
    stream_open = false;
    bool trimmed = start || end != SAM_TRIM_FULL || next_pass;
    bool reuse = preview_matches && preview_length && matches_preview_voice();
    first = 0;
    limit = UINT32_MAX;
    bool okay = true;
    /* A new voice or a cache miss needs a length before applying percentage
     * bounds. Measure silently with the existing cache and service callbacks. */
    if (phrase && (!trimmed || !reuse)) {
        snap.valid = false;
        /* Keep the previous envelope visible while retriggering the same sound. */
        if (!reuse) preview_length = 0;
        preview_voice = voice;
        preview_matches = true;
        bucket_size = 128;
        memset(peaks, 0, sizeof peaks);
        collecting = true;
        measuring = trimmed;
        okay = render_pass(text, total, phonetic);
        measuring = collecting = false;
        if (okay) publish_preview();
    }
    if (okay && trimmed) set_window(start, end, 0);
    if (okay && next_pass) {
        repeating = true;
        /* Punctuation pauses and uncached words need the streaming path. */
        if (!preview_length) okay = false;
        else if (cache_used == preview_length && preview_matches)
            okay = cached_loop(next_pass, start, end);
        else {
            do {
                okay = render_pass(text, total, phonetic);
                if (!okay || !position || !next_pass(&start, &end)) break;
                if (start >= end || end > SAM_TRIM_FULL) { okay = false; break; }
                set_window(start, end, 0);
            } while (!cancelled);
        }
        repeating = false;
    } else if (okay && (!phrase || trimmed)) okay = render_pass(text, total, phonetic);
    okay = finish_stream(okay);
    if (!okay && !cancelled) printf("SAM rejected malformed or oversized input\n");
    audio_pwm_stop();
    busy = false;
    return okay && !cancelled;
}

bool sam_pvs_say(const char *text) { return speak(text, false, false, 0, SAM_TRIM_FULL, NULL); }
bool sam_pvs_say_phonetic(const char *phonetic) { return speak(phonetic, true, false, 0, SAM_TRIM_FULL, NULL); }
bool sam_pvs_play(const char *text, bool phonetic, uint16_t start, uint16_t end) {
    return speak(text, phonetic, true, start, end, NULL);
}
bool sam_pvs_loop(const char *text, bool phonetic, uint16_t start, uint16_t end,
                  sam_repeat_fn next_pass) {
    return next_pass && speak(text, phonetic, true, start, end, next_pass);
}
