#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sam_pvs.h"
#include "audio_delay.h"
#include "sam_engine.h"
#include "audio_pwm.h"
#include "storage.h"

static uint8_t sample_reserve[131072];
static size_t reserve_capacity = sizeof sample_reserve;
static uint32_t pcm_hash;
static uint8_t recorded[262144];
static bool record_audio;
uint8_t *pvs_sample_buffer(size_t *capacity) {
    *capacity = reserve_capacity;
    return sample_reserve;
}
uint64_t test_time_us;
static unsigned words, begins, samples, services;
static unsigned cancel_at;
static bool playing;
static void (*audio_service)(void *);
static void *audio_context;
static uint32_t live_rate;
static uint8_t last_bits;
static sam_voice_t test_voice = {72, 96, 128, 128, 22050, 3};

void audio_pwm_init(uint32_t rate) { live_rate = rate; }
void audio_pwm_set_rate(uint32_t rate) { live_rate = rate; }
void audio_pwm_set_service_callback(void (*callback)(void *), void *context) {
    audio_service = callback; audio_context = context;
}
void audio_pwm_begin(uint8_t bits) { playing = true; ++begins; last_bits = bits; }
void audio_pwm_set_bits(uint8_t bits) { last_bits = bits; }
bool audio_pwm_write(const uint8_t *pcm, size_t count) {
    assert(playing && pcm && count <= 128);
    if (record_audio) {
        assert(samples + count <= sizeof recorded);
        memcpy(recorded + samples, pcm, count);
    }
    for (size_t i = 0; i < count; ++i) {
        uint8_t s = audio_delay_active() ? audio_delay_process_sample(pcm[i]) : pcm[i];
        pcm_hash = pcm_hash * 16777619u ^ s;
    }
    samples += (unsigned)count;
    if (audio_service) audio_service(audio_context);
    return playing;
}
bool audio_pwm_end(void) { bool okay = playing; playing = false; return okay; }
void audio_pwm_stop(void) { playing = false; }
static size_t fake_pending;
static unsigned mark_length, mark_checks;
static unsigned loop_length, loop_checks;
static bool change_window;
size_t audio_pwm_pending(void) { return fake_pending; }
void audio_pwm_print_status(void) {}

static void before_word(void *context) {
    (void)context;
    assert(sam_pvs_is_busy());
    ++words;
    sam_pvs_set_voice(&test_voice);
}
static void service(void *context) {
    (void)context;
    ++services;
    if (playing && loop_length) {
        unsigned heard = samples > fake_pending ? samples - fake_pending : 0;
        unsigned start = loop_length / 4;
        unsigned span = (loop_length+1)/2 - start;
        if (change_window && heard >= span) {
            heard -= span;
            start = loop_length / 2;
            span = (loop_length*3+3)/4 - start;
        } else if (!change_window) {
            span = (loop_length*2510+9999)/10000 - start;
        }
        unsigned expected = (start + heard%span) * 10000u / loop_length;
        assert(sam_pvs_play_position() == expected);
        ++loop_checks;
    }
    if (playing && mark_length && samples >= 256) {
        assert(sam_pvs_play_position() == (samples - fake_pending) * 10000u / mark_length);
        ++mark_checks;
    }
    if (cancel_at && samples >= cancel_at) sam_pvs_stop();
}
static void reset(void) {
    words = begins = samples = services = cancel_at = 0;
    test_time_us = 0;
    pcm_hash = 2166136261u;
}
static bool count_pcm(const uint8_t *pcm, size_t count, void *context) {
    size_t *n = context;
    assert(pcm && count <= 128);
    *n += count;
    return *n < 1000000;
}
static uint32_t random_state = 1234567;
static uint32_t random_next(void) {
    random_state = random_state * 1664525u + 1013904223u;
    return random_state;
}

static void test_trim(const char *text, bool phonetic) {
    reset();
    record_audio = true;
    assert(sam_pvs_play(text, phonetic, 0, 10000));
    record_audio = false;
    unsigned length = samples;
    unsigned start = length * 2345u / 10000u, end = (length * 6789u + 9999u) / 10000u;
    uint32_t expected = 2166136261u;
    for (unsigned i = start; i < end; ++i) expected = expected * 16777619u ^ recorded[i];
    uint8_t preview[128];
    assert(sam_pvs_waveform());
    memcpy(preview, sam_pvs_waveform(), sizeof preview);
    bool nonzero = false;
    for (unsigned x = 0; x < sizeof preview; ++x) nonzero |= preview[x] > 0;
    assert(nonzero);
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) {
            assert(sam_pvs_say("Preset loaded"));
            assert(!memcmp(preview, sam_pvs_waveform(), sizeof preview));
        }
        reset();
        assert(sam_pvs_play(text, phonetic, 2345, 6789));
        assert(samples == end - start && pcm_hash == expected);
        assert(!memcmp(preview, sam_pvs_waveform(), sizeof preview));
    }
    reset();
    assert(!sam_pvs_play(text, phonetic, 5000, 5000));
    assert(!sam_pvs_play(text, phonetic, 5000, 10001));
    assert(!samples && !playing);
    cancel_at = 128;
    assert(!sam_pvs_play(text, phonetic, 5000, 9000));
    assert(!sam_pvs_is_busy() && !playing);
}

static unsigned passes;
static bool repeat_three(uint16_t *start, uint16_t *end) {
    ++passes;
    if (passes == 1) { *start = 5000; *end = 7500; }
    return passes < 3;
}
static bool repeat_forever(uint16_t *start, uint16_t *end) {
    (void)start; (void)end;
    return true;
}
static void test_loop(const char *text, bool phonetic) {
    reset();
    record_audio = true;
    assert(sam_pvs_play(text,phonetic,0,10000));
    record_audio = false;
    unsigned length = samples, first = length / 4, middle = length / 2;
    unsigned end1 = (length+1)/2, end2 = (length*3+3)/4;
    uint32_t expected = 2166136261u;
    for (unsigned pass=0; pass<3; ++pass)
        for (unsigned i=pass ? middle : first; i<(pass ? end2 : end1); ++i)
            expected = expected*16777619u ^ recorded[i];
    reset(); passes=0;
    loop_length=length; change_window=true; fake_pending=384; loop_checks=0;
    assert(sam_pvs_loop(text,phonetic,2500,5000,repeat_three));
    assert(passes==3 && samples==end1-first+2*(end2-middle) && pcm_hash==expected);
    assert(begins==1 && !playing && !sam_pvs_is_busy());
    assert(loop_checks);
    /* Multiple turns can fit inside a single DMA block. */
    reset(); cancel_at=2048; loop_checks=0; change_window=false;
    assert(!sam_pvs_loop(text,phonetic,2500,2510,repeat_forever));
    assert(loop_checks);
    loop_length=0; fake_pending=0;
    reset(); cancel_at=1024;
    fake_pending=163; mark_length=length; mark_checks=0;
    assert(!sam_pvs_loop(text,phonetic,0,10000,repeat_forever));
    assert(mark_checks && !sam_pvs_play_position());
    fake_pending=mark_length=0;
    reset(); cancel_at=384;
    assert(!sam_pvs_loop(text,phonetic,4999,5000,repeat_forever));
    assert(samples>=384 && samples<512 && !playing && !sam_pvs_is_busy());
    reset();
    assert(sam_pvs_play(text,phonetic,2500,5000));
    assert(samples==end1-first);
}

static unsigned snap_pass;
static bool disable_after_first(uint16_t *start, uint16_t *end) {
    assert(*start==2500 && *end==7500);
    sam_pvs_set_zero_cross(false);
    return ++snap_pass < 2;
}

static void test_snap(void) {
    reset();
    assert(sam_pvs_play("THE CUT",false,0,10000));
    unsigned length=samples, left=length/4, right=(length*3+3)/4;
    assert(length>1024 && length<sizeof sample_reserve);
    /* Use a known dry waveform. Both nearest crossings go in opposite
     * directions. The least movement for a matching pair is +3 and +12. */
    memset(sample_reserve,90,length);
    memset(sample_reserve+left+3,160,right+1-(left+3));
    memset(sample_reserve+right+12,170,length-right-12);
    sam_pvs_set_zero_cross(true);
    uint16_t start=2500, end=7500;
    sam_pvs_trim_display(&start,&end);
    assert(start==((left+3)*10000u+length/2)/length);
    assert(end==((right+12)*10000u+length/2)/length);
    reset(); record_audio=true;
    assert(sam_pvs_loop("THE CUT",false,2500,7500,disable_after_first));
    record_audio=false;
    assert(snap_pass==2 && samples==2*(right-left)+9);
    assert(!memcmp(recorded,sample_reserve+left+3,right-left+9));
    assert(!memcmp(recorded+right-left+9,sample_reserve+left,right-left));
    sam_pvs_set_zero_cross(true);
    reset(); assert(sam_pvs_play("THE CUT",false,0,7500));
    assert(samples==right+1); /* Only the end is free, so nearest wins. */
    reset(); assert(sam_pvs_play("THE CUT",false,2500,10000));
    assert(samples==length-left-3);
    reset(); assert(sam_pvs_play("THE CUT",false,4000,6000));
    assert(samples==(length*6+9)/10-length*4/10); /* No nearby crossing. */
    reset(); assert(sam_pvs_play("THE CUT",false,2500,2501));
    assert(samples>0 && samples<=length/10000+2);
    sam_pvs_set_zero_cross(false);
}

static void test_stream_snap(void) {
    /* Pick actual crossing offsets independently from a full reference. */
    reset(); record_audio=true;
    assert(sam_pvs_play("HELLO FRIEND",false,0,10000));
    record_audio=false;
    unsigned length=samples, left=length/4, right=(length*3+3)/4;
    unsigned best=129, a=0, b=0;
    for (int dir=1; dir>=-1; dir-=2) {
        for (int i=-64;i<=64;++i) for (int j=-64;j<=64;++j) {
            unsigned x=left+i, y=right+j, cost=(unsigned)(abs(i)+abs(j));
            if ((recorded[x-1]-128)*dir>0 || (recorded[x]-128)*dir<0 ||
                (recorded[y-1]-128)*dir>0 || (recorded[y]-128)*dir<0) continue;
            if (cost<best) { best=cost; a=x; b=y; }
        }
    }
    assert(best>0 && best<=128 && a<b);
    uint32_t expected=2166136261u;
    for (unsigned i=a;i<b;++i) expected=expected*16777619u ^ recorded[i];
    sam_pvs_set_zero_cross(true);
    reset(); assert(sam_pvs_play("HELLO FRIEND",false,2500,7500));
    assert(samples==b-a && pcm_hash==expected);
    sam_pvs_set_zero_cross(false);
}

int main(void) {
    sam_pvs_init();
    sam_pvs_set_word_callback(before_word, NULL);
    sam_pvs_set_service_callback(service, NULL);
    test_snap();
    test_trim("HELLO THERE MY FRIEND", false);
    test_loop("HELLO THERE MY FRIEND", false);
    reserve_capacity = 128;
    test_stream_snap();
    test_trim("/HEH4LOW WER4LD", true); /* The cache cannot hold even one word. */
    test_loop("/HEH4LOW WER4LD", true);
    reserve_capacity = sizeof sample_reserve;
    reset();
    assert(sam_pvs_say("HELLO THERE"));
    assert(words == 2 && begins == 2 && samples > 1000 && services > 0);
    assert(last_bits == 3 && live_rate == 22050 && !sam_pvs_is_busy() && !playing);
    uint32_t first_hash = pcm_hash;
    unsigned first_samples = samples, hits = sam_pvs_cache_hits();
    reset();
    assert(sam_pvs_say("HELLO THERE"));
    assert(sam_pvs_cache_hits() == hits + 2);
    assert(samples == first_samples && pcm_hash == first_hash && words == 2);
    reset(); cancel_at = 256;
    assert(!sam_pvs_say("HELLO THERE"));
    reset();
    assert(sam_pvs_say("HELLO THERE"));
    assert(samples == first_samples && pcm_hash == first_hash);
    hits = sam_pvs_cache_hits();
    test_voice.speed = 100;
    reset(); assert(sam_pvs_say("HELLO THERE"));
    assert(sam_pvs_cache_hits() == hits && pcm_hash != first_hash);
    uint32_t changed_hash = pcm_hash;
    test_voice.sample_rate = 16000; test_voice.bit_depth = 8;
    reset(); assert(sam_pvs_say("HELLO THERE"));
    assert(sam_pvs_cache_hits() == hits + 2 && pcm_hash == changed_hash);
    assert(live_rate == 16000 && last_bits == 8);
    test_voice = (sam_voice_t){72, 96, 128, 128, 22050, 3};
    /* A tiny reservation must stream the whole word without overflow. */
    reserve_capacity = 128;
    memset(sample_reserve, 0xa5, sizeof sample_reserve);
    reset(); assert(sam_pvs_say("BOUNDARY"));
    assert(samples > 128);
    for (size_t i = 128; i < sizeof sample_reserve; ++i) assert(sample_reserve[i] == 0xa5);
    reserve_capacity = sizeof sample_reserve;


    reset();
    assert(sam_pvs_say("one,two...three!"));
    assert(words == 1 && begins == 3 && test_time_us >= 700000);
    reset();
    assert(sam_pvs_say("HOTEL ROBOTIC")); /* Reference reciter exception spellings. */
    assert(words == 2 && begins == 2);
    reset();
    assert(sam_pvs_say_phonetic("/HEH4LOW /AY4 AEM"));
    assert(words == 3 && begins == 3 && samples > 1000);
    assert(!sam_pvs_say_phonetic("AH$"));
    assert(!sam_pvs_say_phonetic("8AH"));
    assert(!sam_pvs_is_busy() && !playing);
    char long_text[PVS_MAX_PHRASE + 1];
    memset(long_text, 'A', sizeof long_text - 1);
    long_text[sizeof long_text - 1] = '\0';
    assert(!sam_pvs_say(long_text));
    reset();
    cancel_at = 256;
    assert(!sam_pvs_say("HELLO THERE"));
    assert(words == 1 && !sam_pvs_is_busy() && !playing);

    /* Exercise every supplied editable phrase through the actual wrapper,
     * reciter, parser and vendored C renderer with sanitizer instrumentation. */
    reset();
    for (unsigned bank = 1; bank <= 12; ++bank) {
        char path[64], line[2048];
        snprintf(path, sizeof path, "data/phrases_%u.txt", bank);
        FILE *file = fopen(path, "r");
        assert(file);
        while (fgets(line, sizeof line, file)) {
            phrase_t phrase;
            bool present;
            assert(storage_parse_phrase(line, &phrase, &present));
            if (!present) continue;
            bool okay = phrase.kind == PHRASE_PHONETIC ? sam_pvs_say_phonetic(phrase.text) : sam_pvs_say(phrase.text);
            if (!okay) fprintf(stderr, "Rejected factory phrase %s: %s\n", path, phrase.text);
            assert(okay);
        }
        assert(!ferror(file));
        fclose(file);
    }
    /* Valid phoneme mixtures stress short transitions, punctuation, sampled
     * consonants, extreme formants and repeated rendering without stale state. */
    static const char *const tokens[] = {
        "AH4", "IY8", "S", "Z", "SH", "/H", "N", "T", "R", "L", "CH",
        "DH", ".", "?", ",", "-", "B", "D", "G", "K", "P", "UX"
    };
    for (unsigned iteration = 0; iteration < 600; ++iteration) {
        char text[256] = {0};
        size_t used = 0;
        unsigned count = 1 + random_next() % 35;
        for (unsigned i = 0; i < count; ++i) {
            const char *token = tokens[random_next() % (sizeof tokens / sizeof tokens[0])];
            size_t n = strlen(token);
            memcpy(text + used, token, n); used += n;
        }
        sam_phonemes_t p;
        assert(sam_parse(text, &p));
        size_t count_pcm_bytes = 0;
        bool okay = sam_render(&p, (uint8_t)(1 + random_next() % 255),
            (uint8_t)random_next(), (uint8_t)random_next(), (uint8_t)random_next(),
            count_pcm, &count_pcm_bytes);
        assert(okay || count_pcm_bytes >= 1000000);
    }
    /* Delay DSP: bypass, impulse echo timing, low-pass feedback rolloff, tail drain & cancel. */
    audio_delay_set(0, 50);
    assert(!audio_delay_active() && !audio_delay_has_tail());
    for (unsigned s = 0; s < 256; ++s)
        assert(audio_delay_process_sample((uint8_t)s) == (uint8_t)s);

    audio_delay_set(100, 50); /* 100 ms = 2205 samples at 22050 Hz, 50% fb, 50% mix, LPF. */
    assert(audio_delay_active());
    int dry_out = (int)audio_delay_process_sample(208) - 128; /* +80 impulse (linear region) */
    assert(dry_out == 80);
    int echo1_peak = 0, echo2_peak = 0;
    unsigned echo1_spread = 0;
    for (unsigned t = 1; t < 7000; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 2200 && t <= 2250) {
            if (v > echo1_peak) echo1_peak = v;
            if (v >= 2) ++echo1_spread;
        }
        if (t >= 4405 && t <= 4470) {
            if (v > echo2_peak) echo2_peak = v;
        }
    }
    assert(echo1_peak >= 12 && echo1_peak <= 25); /* LPF-smoothed 50% mix of +80 impulse */
    assert(echo2_peak > 0 && echo2_peak < echo1_peak);
    assert(echo1_spread >= 3); /* Low-pass spreads impulse across multiple samples */

    /* Verify low-pass filter attenuates Nyquist alternation far more than low-freq signal. */
    audio_delay_clear();
    audio_delay_set(50, 70);
    int hi_echo_peak = 0;
    for (unsigned t = 0; t < 500; ++t)
        (void)audio_delay_process_sample((t & 1u) ? 228 : 28);
    for (unsigned t = 0; t < 2000; ++t) {
        int v = abs((int)audio_delay_process_sample(128) - 128);
        if (t >= 600 && t <= 1200 && v > hi_echo_peak) hi_echo_peak = v;
    }
    audio_delay_clear();
    int lo_echo_peak = 0;
    for (unsigned t = 0; t < 500; ++t)
        (void)audio_delay_process_sample(228);
    for (unsigned t = 0; t < 2000; ++t) {
        int v = abs((int)audio_delay_process_sample(128) - 128);
        if (t >= 600 && t <= 1200 && v > lo_echo_peak) lo_echo_peak = v;
    }
    assert(lo_echo_peak > hi_echo_peak * 2);

    /* Self-oscillation at 115% feedback sustains cleanly without DC rail latch. */
    audio_delay_clear();
    audio_delay_set(100, 115);
    assert(audio_delay_is_self_oscillating());
    for (unsigned t = 0; t < 1000; ++t)
        (void)audio_delay_process_sample((t / 36u) & 1u ? 198 : 78);
    int64_t dc_sum = 0;
    int late_peak = 0;
    for (unsigned t = 0; t < 44100; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 33075) {
            dc_sum += v;
            if (abs(v) > late_peak) late_peak = abs(v);
        }
    }
    assert(late_peak >= 35); /* Sustained self-oscillation after 2 seconds */
    assert(llabs(dc_sum / 11025) <= 2); /* DC blocker prevents DC latch */
    /* Pulling feedback below 100% decays back to silence cleanly. */
    audio_delay_set(100, 50);
    assert(!audio_delay_is_self_oscillating());
    for (unsigned t = 0; t < 50000 && audio_delay_has_tail(); ++t)
        (void)audio_delay_process_sample(128);
    assert(!audio_delay_has_tail());

    /* Delay FX: Mix 0% (transparent dry, no tail), Mix 100% (wet only), and independent delay bit depth. */
    audio_delay_clear();
    audio_delay_set(50, 50);
    audio_delay_set_fx(0, 8);
    assert(audio_delay_process_sample(255) == 255); /* Bit-exact dry at 0% mix */
    assert(!audio_delay_has_tail() && !audio_delay_is_self_oscillating());

    audio_delay_clear();
    audio_delay_set_fx(100, 8);
    assert(audio_delay_process_sample(208) == 128); /* 100% wet mutes dry impulse */
    int wet100_peak = 0;
    for (unsigned t = 1; t < 1500; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 1095 && t <= 1140 && v > wet100_peak) wet100_peak = v;
    }
    assert(wet100_peak >= 28); /* Full-level LPF-smoothed wet echo */

    /* Delay bit depth crushes delayed repeats independently of dry output. */
    audio_delay_clear();
    audio_delay_set_fx(50, 8);
    assert(audio_delay_process_sample(148) == 148); /* +20 impulse, dry uncrushed */
    int bits8_small_peak = 0;
    for (unsigned t = 1; t < 1300; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 1095 && t <= 1140 && v > bits8_small_peak) bits8_small_peak = v;
    }
    audio_delay_clear();
    audio_delay_set_fx(50, 2);
    assert(audio_delay_process_sample(148) == 148); /* Dry remains uncrushed at delay_bits=2 */
    int bits2_small_peak = 0;
    for (unsigned t = 1; t < 1300; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 1095 && t <= 1140 && v > bits2_small_peak) bits2_small_peak = v;
    }
    assert(bits8_small_peak >= 3 && bits2_small_peak == 0); /* 2-bit mid-tread deadzone crushes quiet echo */
    audio_delay_clear();
    assert(audio_delay_process_sample(208) == 208); /* +80 dry stays exact while delayed echo quantizes to +64 */
    int bits2_loud_peak = 0;
    for (unsigned t = 1; t < 1300; ++t) {
        int v = (int)audio_delay_process_sample(128) - 128;
        if (t >= 1095 && t <= 1140 && v > bits2_loud_peak) bits2_loud_peak = v;
    }
    assert(bits2_loud_peak >= 10 && bits2_loud_peak < wet100_peak);
    audio_delay_set_fx(AUDIO_DELAY_DEFAULT_MIX, AUDIO_DELAY_DEFAULT_BITS);

    /* Live delay time slew & full decay to silence. */
    audio_delay_set(300, 90);
    for (unsigned t = 0; t < 50000 && audio_delay_has_tail(); ++t)
        (void)audio_delay_process_sample(128);
    audio_delay_set(100, 50);
    audio_delay_clear();
    reset();
    assert(sam_pvs_say("HELLO, THERE!"));
    assert(begins == 1 && samples > 10000); /* Continuous stream across comma & tail drain */
    unsigned with_delay_samples = samples;
    /* Immediate cancellation during delay tail. */
    audio_delay_clear();
    reset();
    cancel_at = with_delay_samples - 512;
    assert(!sam_pvs_say("HELLO, THERE!"));
    assert(!sam_pvs_is_busy() && !playing);
    audio_delay_set(0, 50);

    puts("Speech wrapper, factory corpus, delay DSP, cancellation and 600 renderer sanitizer cases passed");
}
