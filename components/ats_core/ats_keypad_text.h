#pragma once

/* Parse a key sequence sent as text ("1234 ENTER", "MENU,DOWN") into RAS
 * key codes. Tokens are separated by spaces or commas; names are case
 * insensitive: 0-9, ON, OFF, OPEN, CLEAR, MENU, ENTER, UP, DOWN, LEFT, RIGHT,
 * F1, F2. A run of digits is one key per digit. Pure C for host tests. */

#include <stddef.h>
#include <stdint.h>

#define ATS_KEYPAD_TEXT_MAX_KEYS 24U

/* Number of codes written, or 0 when the text is empty, holds an unknown
 * token or more than `capacity` keys (nothing is then to be sent). */
size_t ats_keypad_text_parse(const char *text, uint8_t *codes,
                             size_t capacity);
