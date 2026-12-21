#pragma once
#include <stdbool.h>
#include <stdint.h>
/* Core 0 only. Copy panel state, or the virtual frame if no OLED is online.
 * Returns whether a physical display is online; pixels are valid either way. */
bool oled_copy_display(uint8_t pixels[1024], bool *inverted);
uint32_t oled_display_revision(void);
bool oled_splash_active(void);
void oled_init(void);
void oled_show(const char *mode, const char *pot1, const char *pot2);
/* Top-to-bottom lines for messages, independent of physical pot order. */
void oled_message(const char *top, const char *middle, const char *bottom);
void oled_task(void);
void oled_print_status(void);

void oled_notice(const char *top, const char *middle);
void oled_trim(unsigned bank, char key, bool edit_end, uint16_t start, uint16_t end,
               const uint8_t *peaks, bool playing, bool looping, bool marking, int playhead, bool zero_cross);
void oled_home_transport(char key, bool playing, bool looping);

#define OLED_BANK_VISIBLE_ROWS 6u
#define OLED_BANK_VISIBLE_COLS 18u
/* Compact 128x64 bank phrase browser: header + 6 small-text rows + scrollbar. */
void oled_bank_list(unsigned bank, const char *const lines[12], unsigned count,
                    unsigned scroll_row, unsigned scroll_col);

/* Override the boot splash for an imminent firmware reboot. */
void oled_flash_screen(unsigned build);
