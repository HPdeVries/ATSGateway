#include <string.h>

#include "ats_keypad_text.h"
#include "test_util.h"

int main(void)
{
    uint8_t c[ATS_KEYPAD_TEXT_MAX_KEYS];
    EXPECT(ats_keypad_text_parse("1234 ENTER", c, sizeof(c)) == 5);
    EXPECT(c[0] == 0x31 && c[3] == 0x34 && c[4] == 0x3B);
    EXPECT(ats_keypad_text_parse("menu,down , enter", c, sizeof(c)) == 3);
    EXPECT(c[0] == 0x3A && c[1] == 0x3E && c[2] == 0x3B);
    EXPECT(ats_keypad_text_parse("0", c, sizeof(c)) == 1 && c[0] == 0x30);
    EXPECT(ats_keypad_text_parse("F1 f2 OPEN clear Left RIGHT up on off", c,
                                 sizeof(c)) == 9);
    EXPECT(c[0] == 0x46 && c[2] == 0x48 && c[4] == 0x44 && c[6] == 0x3F);
    EXPECT(ats_keypad_text_parse("", c, sizeof(c)) == 0);
    EXPECT(ats_keypad_text_parse("  , ", c, sizeof(c)) == 0);
    EXPECT(ats_keypad_text_parse("1234 ENTRE", c, sizeof(c)) == 0);
    EXPECT(ats_keypad_text_parse("12a4", c, sizeof(c)) == 0);
    EXPECT(ats_keypad_text_parse("ENTERENTER", c, sizeof(c)) == 0);
    EXPECT(ats_keypad_text_parse("12345", c, 4) == 0);
    EXPECT(ats_keypad_text_parse("1234", c, 4) == 4);
    EXPECT(ats_keypad_text_parse(NULL, c, sizeof(c)) == 0);
    return test_summary("test_ats_keypad_text");
}
