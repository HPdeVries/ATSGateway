#include "ats_keypad_text.h"

#include <ctype.h>
#include <stdbool.h>
#include <string.h>

typedef struct {
    const char *name;
    uint8_t code;
} key_name_t;

/* Key codes as the original keypad sends them; see docs/PROTOCOL.md. */
static const key_name_t KEYS[] = {
    {"ON", 0x3E},    {"OFF", 0x3F},   {"OPEN", 0x48},  {"CLEAR", 0x3D},
    {"MENU", 0x3A},  {"ENTER", 0x3B}, {"UP", 0x3F},    {"DOWN", 0x3E},
    {"LEFT", 0x44},  {"RIGHT", 0x45}, {"F1", 0x46},    {"F2", 0x47},
};

static int lookup(const char *token, size_t length)
{
    char upper[8];
    if (length >= sizeof(upper)) {
        return -1;
    }
    for (size_t i = 0; i < length; ++i) {
        upper[i] = (char)toupper((unsigned char)token[i]);
    }
    upper[length] = '\0';
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); ++i) {
        if (strcmp(upper, KEYS[i].name) == 0) {
            return KEYS[i].code;
        }
    }
    return -1;
}

size_t ats_keypad_text_parse(const char *text, uint8_t *codes,
                             size_t capacity)
{
    if (text == NULL || codes == NULL) {
        return 0U;
    }
    size_t count = 0U;
    const char *p = text;
    for (;;) {
        while (*p == ' ' || *p == ',') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != ',') {
            ++p;
        }
        const size_t length = (size_t)(p - start);
        bool digits = true;
        for (size_t i = 0; i < length; ++i) {
            digits = digits && start[i] >= '0' && start[i] <= '9';
        }
        if (digits) {
            for (size_t i = 0; i < length; ++i) {
                if (count >= capacity) {
                    return 0U;
                }
                codes[count++] = (uint8_t)(0x30 + (start[i] - '0'));
            }
            continue;
        }
        const int code = lookup(start, length);
        if (code < 0 || count >= capacity) {
            return 0U;
        }
        codes[count++] = (uint8_t)code;
    }
    return count;
}
