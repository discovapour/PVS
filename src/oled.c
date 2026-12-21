/* SSD1306 128x64, PIO0 SM1 I2C SDA GP15 / SCL GP14. No DMA/IRQ resources; audio IRQs stay enabled.
 * Page addressing commands follow the Solomon Systech SSD1306 datasheet.
 * Each task sends at most 16 pixels-columns (plus address commands), bounded
 * by two 2 ms I2C timeouts. Missing/faulty displays disable themselves. */
#include "oled.h"
#include "oled_font.h"
#include "oled_small_font.h"
#include "oled_logo.h"
#include "keypad.h"
#include "pvs_config.h"
#include "pico/stdlib.h"
#include "oled_i2c.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint8_t frame[1024], sent[1024];
static uint8_t address;
static bool online;
static bool inverted, sent_inverted;
static int last_result, probe_result[2];
static const char *stage = "not initialized";
static unsigned chunks_sent;
static unsigned cursor, failures;
static uint32_t last_transfer;
static bool splash_active, splash_started;
static uint32_t splash_start;
static bool frame_dirty;
static uint32_t display_revision = 1u;
static void bump_display_revision(void) {
    if (++display_revision == 0u) display_revision = 1u;
}
bool oled_copy_display(uint8_t pixels[1024], bool *polarity) {
    memcpy(pixels, online ? sent : frame, sizeof sent);
    *polarity = online ? sent_inverted : inverted;
    return online;
}
uint32_t oled_display_revision(void) { return display_revision; }
bool oled_splash_active(void) { return splash_active; }
#define SPLASH_DURATION_US 3000000u
static const oled_glyph_t *glyph(unsigned char c) {
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (c < 32 || c > 126) c = '?';
    return &oled_font[c - 32];
}
static void draw_line(unsigned y, const char *text) {
    if (!text) return;
    unsigned width=0, count=0;
    /* Bound both reading and drawing even for an unexpectedly long label. */
    while (count<32 && text[count]) width += glyph((unsigned char)text[count++])->width;
    unsigned x = width < 128 ? (128-width)/2 : 0;
    for (unsigned i=0;i<count && x<128;++i) {
        const oled_glyph_t *g = glyph((unsigned char)text[i]);
        for (unsigned col=0;col<g->width && x<128;++col,++x)
            for (unsigned bit=0;bit<16 && y+bit<64;++bit)
                if (g->columns[col] & (1u<<bit))
                    frame[((y+bit)/8)*128+x] |= (uint8_t)(1u<<((y+bit)%8));
    }
}
void oled_message(const char *top, const char *middle, const char *bottom) {
    if (splash_active) return;
    inverted = false;
    memset(frame,0,sizeof frame);
    draw_line(2,top);
    draw_line(24,middle);
    draw_line(46,bottom);
    frame_dirty = true;
    if (!online) bump_display_revision();
}
void oled_flash_screen(unsigned build) {
    char label[24];
    snprintf(label,sizeof label,"BUILD %03u",build);
    splash_active = false;
    oled_message("FIRMWARE","FLASH",label);
}
/* A7/A6 invert the panel without rewriting its 1024-byte display RAM. */
void oled_notice(const char *top, const char *middle) {
    if (splash_active) return;
    oled_message(top,middle,"");
    inverted = true;
    if (!online) bump_display_revision();
}
void oled_show(const char *mode, const char *pot1, const char *pot2) {
    oled_message(mode,pot2,pot1);
}
static void set_pixel(unsigned x, unsigned y, bool on) {
    if (x >= 128u || y >= 64u) return;
    uint8_t mask = (uint8_t)(1u << (y & 7u));
    if (on) frame[(y >> 3u) * 128u + x] |= mask;
    else frame[(y >> 3u) * 128u + x] &= (uint8_t)~mask;
}
static void draw_small_char(unsigned x, unsigned y, unsigned char ch, bool on) {
    if (ch < 32u || ch > 126u) ch = '?';
    const uint8_t *cols = oled_small_font[ch - 32u];
    for (unsigned col = 0; col < 5u; ++col) {
        uint8_t bits = cols[col];
        for (unsigned row = 0; row < 7u; ++row)
            if (bits & (1u << row)) set_pixel(x + col, y + row, on);
    }
}
static void draw_small_text(unsigned x, unsigned y, const char *text, unsigned max_chars, bool on) {
    if (!text) return;
    for (unsigned i = 0; i < max_chars && text[i]; ++i)
        draw_small_char(x + i * 6u, y, (unsigned char)text[i], on);
}
/* The bottom page changes independently of the waveform. A filled badge
 * marks repeat, with a separate play/stop symbol for the actual transport. */
static void transport(unsigned px, unsigned py, unsigned mx, unsigned my, bool playing, bool looping) {
    static const uint8_t play[] = {0x7f,0x7f,0x3e,0x3e,0x1c,0x1c,0x08};
    static const uint8_t stop[] = {0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f};
    static const uint16_t repeat[] = {
        0x080, 0x180, 0x3fe, 0x181, 0x489, 0x40c, 0x3fe, 0x00c, 0x008
    };
    for (unsigned x = 0; x < 7; ++x)
        for (unsigned y = 0; y < 7; ++y)
            set_pixel(px+x, py+y, ((playing ? play[x] : stop[x]) >> y) & 1);
    if (looping) {
        for (unsigned y = 0; y < 9; ++y)
            for (unsigned x = 0; x < 15; ++x)
                set_pixel(mx+x, my+y, x < 2 || x >= 13 || !(repeat[y] & (1u << (x-2))));
    } else {
        /* One arrow running into an end bar. */
        static const uint8_t once[] = {8,8,8,8,8,0x49,0x2a,0x1c,8,0,0x7f,0x7f};
        for (unsigned x = 0; x < sizeof once; ++x)
            for (unsigned y = 0; y < 7; ++y)
                set_pixel(mx+2+x, my+1+y, (once[x] >> y) & 1);
    }
}

void oled_home_transport(char key, bool playing, bool looping) {
    if (splash_active) return;
    draw_small_char(5, 1, key, true);
    transport(4, 11, 112, 5, playing, looping);
}

void oled_trim(unsigned bank, char key, bool edit_end, uint16_t start, uint16_t end,
               const uint8_t *peaks, bool playing, bool looping, bool marking, int playhead, bool zero_cross) {
    if (splash_active) return;
    inverted = false;
    memset(frame, 0, sizeof frame);
    char line[32];
    draw_small_text(1, 1, marking ? "MARK" : "TRIM", 4, true);
    snprintf(line, sizeof line, "%02u/%c", bank, key);
    memset(frame + 30, 0xff, 29);
    draw_small_text(33, 1, line, 4, false);
    if (zero_cross) memset(frame + 64, 0xff, 16);
    draw_small_text(67, 1, "ZC", 2, !zero_cross);
    draw_small_text(edit_end ? 98 : 86, 1, edit_end ? "# END" : "* START", 7, true);
    if (key == '-') {
        draw_small_text(25, 28, "PLAY A PHRASE", 13, true);
    } else {
        unsigned left = start * 127u / 10000u;
        unsigned right = (end * 127u + 9999u) / 10000u;
        for (unsigned x = 0; x < 128; ++x) {
            unsigned height = peaks ? (peaks[x] * 17u + 64u) / 128u : 0u;
            bool inside = x >= left && x <= right;
            for (unsigned y = 32-height; y <= 32+height; ++y)
                if (inside || ((x+y) & 1u) == 0) set_pixel(x, y, true);
        }
        /* Clear a one-pixel gutter around both handles, then draw their stems.
         * Opposite tabs stay distinguishable even at minimum slice width. */
        for (unsigned y = 10; y <= 54; ++y) {
            set_pixel(left-1, y, false); set_pixel(left+1, y, false);
            set_pixel(right-1, y, false); set_pixel(right+1, y, false);
            set_pixel(left, y, true); set_pixel(right, y, true);
        }
        for (unsigned i = 1; i <= 5; ++i) {
            set_pixel(left+i, 10, true); set_pixel(right-i, 54, true);
            if (!edit_end) set_pixel(left+i, 11, true);
            else set_pixel(right-i, 53, true);
        }
        snprintf(line, sizeof line, "%c%u.%02u%%", edit_end ? ' ' : '>', start/100u, start%100u);
        draw_small_text(0, 57, line, 9, true);
        snprintf(line, sizeof line, "%c%u.%02u%%", edit_end ? '>' : ' ', end/100u, end%100u);
        draw_small_text(80, 57, line, 8, true);
        if (playing && playhead >= 0 && playhead < 128) {
            /* A tiny pointer above an inverted line stays visible in both
             * loud and silent sections. Leave the marker stems intact. */
            unsigned x = (unsigned)playhead;
            for (unsigned row = 0; row < 3; ++row)
                for (unsigned i = 0; i < 5-2*row; ++i)
                    set_pixel(x + row + i - 2, 12 + row, true);
            if (x != left && x != right)
                for (unsigned y = 15; y <= 51; ++y)
                    frame[(y >> 3)*128 + x] ^= (uint8_t)(1u << (y & 7u));
        }
        transport(51, 57, 61, 55, playing, looping);
    }
    frame_dirty = true;
    if (!online) bump_display_revision();
}

void oled_bank_list(unsigned bank, const char *const lines[12], unsigned count,
                    unsigned scroll_row, unsigned scroll_col) {
    if (splash_active) return;
    const unsigned max_scroll = 12u - OLED_BANK_VISIBLE_ROWS;
    if (scroll_row > max_scroll) scroll_row = max_scroll;
    if (count > 12u) count = 12u;
    inverted = false;
    memset(frame, 0, sizeof frame);
    /* Inverted 9px top header bar (y=0..8) with 1px padding around 5x7 text. */
    memset(frame, 0xff, 128u);
    for (unsigned x = 0; x < 128u; ++x) frame[128u + x] = 0x01u;
    char header[16];
    snprintf(header, sizeof header, "BANK %02u", bank);
    draw_small_text(2u, 1u, header, 10u, false);
    if (scroll_col > 0u) {
        snprintf(header, sizeof header, "+%u", scroll_col > 999u ? 999u : scroll_col);
        draw_small_text(52u, 1u, header, 4u, false);
    }
    snprintf(header, sizeof header, "%u-%u/12", scroll_row + 1u, scroll_row + OLED_BANK_VISIBLE_ROWS);
    unsigned right_len = (unsigned)strlen(header);
    unsigned right_x = right_len * 6u < 126u ? 126u - right_len * 6u : 0u;
    draw_small_text(right_x, 1u, header, right_len, false);
    /* Six phrase rows (9px pitch: 7px glyph + 2px spacing) from y=10..63. */
    for (unsigned r = 0; r < OLED_BANK_VISIBLE_ROWS; ++r) {
        unsigned key = scroll_row + r;
        unsigned y = 10u + r * 9u;
        draw_small_char(1u, y, (unsigned char)keypad_label(key), true);
        draw_small_char(6u, y, ':', true);
        const char *text = (lines && key < count && lines[key] && lines[key][0]) ? lines[key] : NULL;
        if (!text) {
            draw_small_text(11u, y, "---", 3u, true);
            continue;
        }
        unsigned len = 0u;
        while (len < PVS_MAX_PHRASE && text[len]) ++len;
        unsigned offset = 0u;
        if (len > OLED_BANK_VISIBLE_COLS) {
            unsigned max_off = len - OLED_BANK_VISIBLE_COLS;
            offset = scroll_col < max_off ? scroll_col : max_off;
        }
        draw_small_text(11u, y, text + offset, OLED_BANK_VISIBLE_COLS, true);
        if (offset + OLED_BANK_VISIBLE_COLS < len) {
            /* Subtle 3x5 right continuation chevron at x=120..122. */
            set_pixel(120u, y + 1u, true);
            set_pixel(121u, y + 2u, true);
            set_pixel(122u, y + 3u, true);
            set_pixel(121u, y + 4u, true);
            set_pixel(120u, y + 5u, true);
        }
    }
    /* Right-edge vertical scrollbar (x=125..127, y=10..63). */
    const unsigned track_top = 10u, track_h = 54u, thumb_h = 27u;
    for (unsigned y = track_top; y < track_top + track_h; y += 2u)
        set_pixel(126u, y, true);
    unsigned thumb_y = track_top + (scroll_row * (track_h - thumb_h)) / max_scroll;
    for (unsigned y = thumb_y; y < thumb_y + thumb_h; ++y)
        for (unsigned x = 125u; x <= 127u; ++x) set_pixel(x, y, true);
    frame_dirty = true;
    if (!online) bump_display_revision();
}
static bool write_bytes(const uint8_t *data, size_t size) {
    last_result = oled_i2c_write(address, data, size, 2000);
    return last_result == (int)size;
}
void oled_init(void) {
    stage = "PIO init";
    if (!oled_i2c_init()) return;
    /* Probe the two SSD1306 addresses with display-off (no bus-wide scan). */
    const uint8_t probe[] = {0, 0xae};
    stage = "probe";
    for (address=0x3c; address<=0x3d; ++address) {
        bool found = write_bytes(probe,sizeof probe);
        probe_result[address-0x3c] = last_result;
        if (found) { online=true; break; }
    }
    if (!online) return;
    const uint8_t setup[] = {0,0xae,0xd5,0x80,0xa8,0x3f,0xd3,0,0x40,
        /* Rotate 180 degrees from the prototype mounting, for the new PCB. */
        0x8d,0x14,0x20,0x02,0xa1,0xc8,0xda,0x12,0x81,0x7f,
        0xd9,0xf1,0xdb,0x40,0xa4,0xa6,0x2e,0xaf};
    stage = "setup";
    if (!write_bytes(setup,sizeof setup)) { online=false; ++failures; return; }
    stage = "ready";
    memcpy(frame,oled_boot_logo,sizeof frame);
    /* Complement every byte so all initial chunks are sent, even solid ones. */
    for (unsigned i=0;i<sizeof sent;++i) sent[i]=(uint8_t)~frame[i];
    frame_dirty = true;
    bump_display_revision();
    splash_active=true;
    splash_started=false;
}
void oled_task(void) {
    uint32_t now = time_us_32();
    if (!online) return;
    if (splash_active && splash_started &&
        (uint32_t)(now-splash_start)>=SPLASH_DURATION_US)
        splash_active=false; /* The next UI refresh draws the current mode. */
    /* Prioritize a polarity change over pixel chunks and their pacing delay.
     * One short command changes the whole background without a visible wipe. */
    if (inverted != sent_inverted) {
        const uint8_t command[] = {0, inverted ? 0xa7 : 0xa6};
        stage = "inversion";
        if (!write_bytes(command,sizeof command)) {
            online=false; ++failures; bump_display_revision(); return;
        }
        sent_inverted = inverted;
        bump_display_revision();
        stage = "ready";
        last_transfer = time_us_32();
        return;
    }
    if (!frame_dirty || (uint32_t)(now-last_transfer) < 1000u) return;
    for (unsigned checked=0; checked<64; ++checked) {
        unsigned block=cursor;
        cursor=(cursor+1)%64;
        unsigned offset=block*16;
        if (!memcmp(frame+offset,sent+offset,16)) continue;
        uint8_t col=(uint8_t)(offset%128);
        uint8_t command[]={0,(uint8_t)(0xb0+offset/128),(uint8_t)(col&15),(uint8_t)(0x10+(col>>4))};
        uint8_t data[17]={0x40};
        memcpy(data+1,frame+offset,16);
        stage = "page address";
        if (!write_bytes(command,sizeof command)) {
            online=false; ++failures; bump_display_revision(); return;
        }
        stage = "pixel data";
        if (!write_bytes(data,sizeof data)) {
            online=false; ++failures; bump_display_revision(); return;
        }
        ++chunks_sent;
        stage = "ready";
        memcpy(sent+offset,data+1,16);
        bump_display_revision();
        last_transfer=time_us_32();
        return;
    }
    frame_dirty = false;
    /* Start the hold only after the complete logo has reached the panel. */
    if (splash_active && !splash_started) {
        splash_start=now;
        splash_started=true;
    }
}
void oled_print_status(void) {
    printf("OLED: SSD1306 128x64 PIO0 SM1 I2C SDA GP%d SCL GP%d, %s, address 0x%02x, errors%u\n",
           PVS_OLED_SDA,PVS_OLED_SCL,online?"online":"offline",address<=0x3d?address:0,failures);
    printf("OLED diagnostic: stage=%s result=%d probe3C=%d probe3D=%d chunks=%u\n",
           stage,last_result,probe_result[0],probe_result[1],chunks_sent);
}
