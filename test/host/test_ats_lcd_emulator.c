#include <string.h>

#include "ats_lcd_emulator.h"
#include "test_util.h"

static const uint8_t k_startup[] = {
    0x0B, 0x47, 0x65, 0x65, 0x6E, 0x20, 0x61, 0x63, 0x63, 0x75, 0x2C, 0x0A,
    0x1B, 0x00, 0x43, 0x6F, 0x64, 0x65, 0x3A, 0x20,
};

static ats_lcd_apply_result_t apply(ats_lcd_emulator_t *lcd, const uint8_t *p,
                                    size_t n)
{
    return ats_lcd_emulator_apply(lcd, p, n);
}

static void format(const ats_lcd_emulator_t *lcd, char *text, size_t n)
{
    ats_lcd_emulator_format(lcd, text, n);
}

static void test_startup_frame(void)
{
    ats_lcd_emulator_t lcd;
    char text[256];
    ats_lcd_emulator_init(&lcd);
    const ats_lcd_apply_result_t r = apply(&lcd, k_startup, sizeof(k_startup));
    EXPECT(r.signal == ATS_LCD_SIGNAL_NONE);
    EXPECT(r.buzzer == ATS_PANEL_BUZZER_NONE);
    format(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "Geen accu,\nCode:") == 0);
    EXPECT(lcd.cursor_row == 1);
    EXPECT(lcd.cursor_column == 6);
    EXPECT(ats_lcd_emulator_mode(text) == ATS_PANEL_DISPLAY_MODE_CODE_ENTRY);
    EXPECT(ats_lcd_emulator_mode("Geen accu,") == ATS_PANEL_DISPLAY_MODE_NORMAL);
}

static void test_star_appends(void)
{
    ats_lcd_emulator_t lcd;
    char text[256];
    const uint8_t star = 0x2A;
    ats_lcd_emulator_init(&lcd);
    apply(&lcd, k_startup, sizeof(k_startup));
    apply(&lcd, &star, 1);
    format(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "Geen accu,\nCode: *") == 0);
}

static void test_area_rejection(void)
{
    ats_lcd_emulator_t lcd;
    char before[256], after[256];
    const uint8_t reject = 0x13;
    ats_lcd_emulator_init(&lcd);
    apply(&lcd, k_startup, sizeof(k_startup));
    format(&lcd, before, sizeof(before));
    const ats_lcd_apply_result_t r = apply(&lcd, &reject, 1);
    EXPECT(r.signal == ATS_LCD_SIGNAL_AREA_REJECTED);
    EXPECT(r.buzzer == ATS_PANEL_BUZZER_NONE);
    format(&lcd, after, sizeof(after));
    EXPECT(strcmp(before, after) == 0);
}

static void test_keypad_rejection_clears_stars(void)
{
    ats_lcd_emulator_t lcd;
    char text[256];
    const uint8_t stars[] = {0x2A, 0x2A};
    const uint8_t four[] = {0x12, 0x04, 0x13};
    const uint8_t six[] = {0x12, 0x06, 0x13};
    ats_lcd_emulator_init(&lcd);
    apply(&lcd, k_startup, sizeof(k_startup));
    apply(&lcd, stars, sizeof(stars));
    format(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "Geen accu,\nCode: **") == 0);

    ats_lcd_apply_result_t r = apply(&lcd, four, sizeof(four));
    EXPECT(r.signal == ATS_LCD_SIGNAL_KEYPAD_REJECTED);
    EXPECT(r.buzzer == ATS_PANEL_BUZZER_REJECTION_FOUR);
    format(&lcd, text, sizeof(text));
    EXPECT(strchr(text, '*') == NULL);
    EXPECT(lcd.cursor_row == 1);
    EXPECT(lcd.cursor_column == 6);

    apply(&lcd, stars, sizeof(stars));
    r = apply(&lcd, six, sizeof(six));
    EXPECT(r.signal == ATS_LCD_SIGNAL_KEYPAD_REJECTED);
    EXPECT(r.buzzer == ATS_PANEL_BUZZER_REJECTION_SIX);
}

static void test_latin1_e(void)
{
    ats_lcd_emulator_t lcd;
    char text[64];
    const uint8_t e[] = {0x0B, 0xE9, 0xE9, 0x6E};
    const uint8_t other[] = {0x0B, 0x41, 0xA5};
    ats_lcd_emulator_init(&lcd);
    apply(&lcd, e, sizeof(e));
    format(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "een") == 0);
    apply(&lcd, other, sizeof(other));
    format(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "A?") == 0);
}

static void test_compact_empty(void)
{
    ats_lcd_emulator_t lcd;
    char text[64];
    ats_lcd_emulator_init(&lcd);
    ats_lcd_emulator_format_compact(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "-") == 0);
    apply(&lcd, k_startup, sizeof(k_startup));
    ats_lcd_emulator_format_compact(&lcd, text, sizeof(text));
    EXPECT(strcmp(text, "Geen accu,\nCode:") == 0);
}

int main(void)
{
    test_startup_frame();
    test_star_appends();
    test_area_rejection();
    test_keypad_rejection_clears_stars();
    test_latin1_e();
    test_compact_empty();
    return test_summary("ats_lcd_emulator");
}
