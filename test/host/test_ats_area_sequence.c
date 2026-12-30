#include "ats_area_sequence.h"
#include "test_util.h"

static uint8_t k[ATS_AREA_SEQUENCE_KEYS_MAX];
static size_t n;

#define STEP(conf, pend, now) \
    ats_area_sequence_step(&s, (conf), (pend), (now), k, &n)

int main(void)
{
    ats_area_sequence_t s;

    /* ENTER goes right behind the area number. No CLEAR before the panel
     * confirms, however long it takes. */
    ats_area_sequence_start(&s, 0x0002, false, true);
    EXPECT(STEP(0, false, 1000) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 2 && k[0] == '2' && k[1] == 0x3B);
    EXPECT(STEP(0, true, 1100) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 1200) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 20000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0002, false, 21000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0002, false, 21499) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0002, false, 21500) == ATS_AREA_SEQUENCE_CLOSE);

    /* Areas 1 and 3: the 3 waits for area 1, CLEAR waits for area 3. */
    ats_area_sequence_start(&s, 0x0005, false, true);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 2 && k[0] == '1' && k[1] == 0x3B);
    EXPECT(STEP(0, false, 5000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 6000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 6500) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 2 && k[0] == '3' && k[1] == 0x3B);
    EXPECT(STEP(0x0005, false, 9200) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0005, false, 9700) == ATS_AREA_SEQUENCE_CLOSE);

    /* ENTER switched off: never sent, also not while waiting. */
    ats_area_sequence_start(&s, 0x0005, false, false);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 1 && k[0] == '1');
    EXPECT(STEP(0, false, 100) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 20000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 20100) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 20600) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 1 && k[0] == '3');
    ats_area_sequence_start(&s, 0, true, false);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 1 && k[0] == '0');

    /* A confirmation that drops away starts the settle time again. */
    ats_area_sequence_start(&s, 0x0001, false, true);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(STEP(0x0001, false, 100) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 300) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 700) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0x0001, false, 1200) == ATS_AREA_SEQUENCE_CLOSE);

    /* An area switched elsewhere in the meantime is not sent again. */
    ats_area_sequence_start(&s, 0x0003, false, true);
    EXPECT(STEP(0x0001, false, 0) == ATS_AREA_SEQUENCE_SEND && k[0] == '2');

    /* Two-digit area: both digits belong together. */
    ats_area_sequence_start(&s, 0x8000, false, true);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 3 && k[0] == '1' && k[1] == '6' && k[2] == 0x3B);

    /* All areas: 0 and ENTER, then a fixed pause from when both were sent. */
    ats_area_sequence_start(&s, 0, true, true);
    EXPECT(STEP(0, false, 0) == ATS_AREA_SEQUENCE_SEND);
    EXPECT(n == 2 && k[0] == '0' && k[1] == 0x3B);
    EXPECT(STEP(0, true, 4000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 5000) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 7999) == ATS_AREA_SEQUENCE_WAIT);
    EXPECT(STEP(0, false, 8000) == ATS_AREA_SEQUENCE_CLOSE);

    return test_summary("test_ats_area_sequence");
}
