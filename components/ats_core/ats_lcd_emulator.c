#include "ats_lcd_emulator.h"

#include <stdbool.h>
#include <string.h>

static void lcd_clear(ats_lcd_emulator_t *lcd)
{
    memset(lcd->cells, ' ', sizeof(lcd->cells));
    lcd->cursor_row = 0;
    lcd->cursor_column = 0;
}

static void lcd_newline(ats_lcd_emulator_t *lcd)
{
    lcd->cursor_column = 0;
    lcd->cursor_row = (uint8_t)((lcd->cursor_row + 1) % ATS_LCD_ROWS);
}

static void lcd_put_ascii(ats_lcd_emulator_t *lcd, char character)
{
    lcd->cells[lcd->cursor_row][lcd->cursor_column] = character;
    ++lcd->cursor_column;
    if (lcd->cursor_column >= ATS_LCD_COLUMNS) {
        lcd_newline(lcd);
    }
}

static void lcd_reset_masked_code(ats_lcd_emulator_t *lcd)
{
    bool prompt_found = false;
    for (size_t row = 0; row < ATS_LCD_ROWS; ++row) {
        for (size_t column = 0; column + 5U <= ATS_LCD_COLUMNS; ++column) {
            if (memcmp(&lcd->cells[row][column], "Code:", 5) != 0) {
                continue;
            }
            size_t cursor = column + 5U;
            if (cursor < ATS_LCD_COLUMNS && lcd->cells[row][cursor] == ' ') {
                ++cursor;
            }
            for (size_t i = cursor; i < ATS_LCD_COLUMNS; ++i) {
                if (lcd->cells[row][i] == '*') {
                    lcd->cells[row][i] = ' ';
                }
            }
            lcd->cursor_row = (uint8_t)row;
            lcd->cursor_column = (uint8_t)cursor;
            prompt_found = true;
            break;
        }
        if (prompt_found) {
            break;
        }
    }

    if (!prompt_found) {
        /* The captured reset is authoritative even if an earlier text frame
         * was missed: never leave stale masked digits visible. */
        for (size_t row = 0; row < ATS_LCD_ROWS; ++row) {
            for (size_t column = 0; column < ATS_LCD_COLUMNS; ++column) {
                if (lcd->cells[row][column] == '*') {
                    lcd->cells[row][column] = ' ';
                }
            }
        }
    }
}

void ats_lcd_emulator_init(ats_lcd_emulator_t *lcd)
{
    lcd_clear(lcd);
}

ats_lcd_apply_result_t ats_lcd_emulator_apply(ats_lcd_emulator_t *lcd,
                                              const uint8_t *payload,
                                              size_t length)
{
    ats_lcd_apply_result_t result = {
        .buzzer = ATS_PANEL_BUZZER_NONE,
        .signal = ATS_LCD_SIGNAL_NONE,
    };

    if (length == 1U && payload[0] == 0x13) {
        /* A captured valid-area action ends with 0x16 and a changed LED
         * state. A rejected/unavailable area returns standalone 0x13 and
         * redraws the code prompt. MQTT applies this only while an automated
         * operation is waiting for its submitted area number. */
        result.signal = ATS_LCD_SIGNAL_AREA_REJECTED;
        return result;
    }

    if (length == 3U && payload[0] == 0x12
            && (payload[1] == 0x04 || payload[1] == 0x06)
            && payload[2] == 0x13) {
        lcd_reset_masked_code(lcd);
        result.signal = ATS_LCD_SIGNAL_KEYPAD_REJECTED;
        result.buzzer = payload[1] == 0x04 ? ATS_PANEL_BUZZER_REJECTION_FOUR
                                           : ATS_PANEL_BUZZER_REJECTION_SIX;
        return result;
    }

    for (size_t i = 0; i < length; ++i) {
        const uint8_t value = payload[i];

        switch (value) {
        case 0x08:
            if (lcd->cursor_column > 0) {
                --lcd->cursor_column;
            }
            break;

        case 0x0A:
            lcd_newline(lcd);
            break;

        case 0x0B:
        case 0x0C:
            lcd_clear(lcd);
            break;

        case 0x0D:
            lcd->cursor_column = 0;
            break;

        case 0x1B:
            /* ESC has one captured parameter; its exact function is unknown. */
            if (i + 1 < length) {
                ++i;
            }
            break;

        case 0xE9:
            /* Captured Latin-1 e-acute; use ASCII on the compact local font. */
            lcd_put_ascii(lcd, 'e');
            break;

        default:
            if (value >= 0x20 && value <= 0x7E) {
                lcd_put_ascii(lcd, (char)value);
            } else if (value >= 0xA0) {
                lcd_put_ascii(lcd, '?');
            }
            break;
        }
    }
    return result;
}

void ats_lcd_emulator_format(const ats_lcd_emulator_t *lcd, char *text,
                             size_t capacity)
{
    size_t position = 0;
    for (size_t row = 0; row < ATS_LCD_ROWS; ++row) {
        size_t first = 0;
        size_t last = ATS_LCD_COLUMNS;
        while (first < last && lcd->cells[row][first] == ' ') {
            ++first;
        }
        while (last > first && lcd->cells[row][last - 1U] == ' ') {
            --last;
        }
        if (first == last) {
            continue;
        }
        if (position > 0U) {
            if (position + 1U >= capacity) {
                break;
            }
            text[position++] = '\n';
        }
        const size_t row_length = last - first;
        if (position + row_length >= capacity) {
            break;
        }
        memcpy(text + position, lcd->cells[row] + first, row_length);
        position += row_length;
    }
    text[position] = '\0';
}

void ats_lcd_emulator_format_compact(const ats_lcd_emulator_t *lcd, char *text,
                                     size_t capacity)
{
    size_t position = 0;

    for (size_t row = 0; row < ATS_LCD_ROWS; ++row) {
        size_t row_length = ATS_LCD_COLUMNS;
        while (row_length > 0 && lcd->cells[row][row_length - 1U] == ' ') {
            --row_length;
        }

        if (row_length == 0) {
            continue;
        }
        if (position > 0 && position + 1U < capacity) {
            text[position++] = '\n';
        }

        const size_t available = capacity - position - 1U;
        const size_t copy_length = row_length < available
                                 ? row_length : available;
        memcpy(text + position, lcd->cells[row], copy_length);
        position += copy_length;
        if (copy_length != row_length) {
            break;
        }
    }

    if (position == 0 && capacity > 1U) {
        text[position++] = '-';
    }
    text[position] = '\0';
}

ats_panel_display_mode_t ats_lcd_emulator_mode(const char *formatted_text)
{
    return strstr(formatted_text, "Code:") != NULL
        ? ATS_PANEL_DISPLAY_MODE_CODE_ENTRY
        : ATS_PANEL_DISPLAY_MODE_NORMAL;
}
