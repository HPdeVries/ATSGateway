#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ats_panel_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_LCD_ROWS 4
#define ATS_LCD_COLUMNS 48

typedef struct {
    char cells[ATS_LCD_ROWS][ATS_LCD_COLUMNS];
    uint8_t cursor_row;
    uint8_t cursor_column;
} ats_lcd_emulator_t;

typedef enum {
    ATS_LCD_SIGNAL_NONE = 0,
    ATS_LCD_SIGNAL_AREA_REJECTED,    /* standalone 0x13 */
    ATS_LCD_SIGNAL_KEYPAD_REJECTED,  /* 12 04 13 / 12 06 13 */
} ats_lcd_signal_t;

typedef struct {
    ats_panel_buzzer_action_t buzzer;
    ats_lcd_signal_t signal;
} ats_lcd_apply_result_t;

/* Clears the cells and homes the cursor. */
void ats_lcd_emulator_init(ats_lcd_emulator_t *lcd);

/* Applies one captured text frame. Side effects the caller must perform
 * (buzzer, MQTT reports) come back in the result. */
ats_lcd_apply_result_t ats_lcd_emulator_apply(ats_lcd_emulator_t *lcd,
                                              const uint8_t *payload,
                                              size_t length);

/* Trimmed rows joined by '\n'; empty rows are skipped. */
void ats_lcd_emulator_format(const ats_lcd_emulator_t *lcd, char *text,
                             size_t capacity);

/* Right-trimmed rows joined by '\n'; "-" when the buffer is empty. */
void ats_lcd_emulator_format_compact(const ats_lcd_emulator_t *lcd, char *text,
                                     size_t capacity);

/* CODE_ENTRY when the formatted text contains the "Code:" prompt. */
ats_panel_display_mode_t ats_lcd_emulator_mode(const char *formatted_text);

#ifdef __cplusplus
}
#endif
