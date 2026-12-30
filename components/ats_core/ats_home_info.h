#ifndef ATS_HOME_INFO_H
#define ATS_HOME_INFO_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Home Assistant information shown on the panel: indoor and outdoor
 * temperature and the rain alert, pushed by Home Assistant to the retained
 * MQTT topic <prefix>/home. Home Assistant formats the values itself
 * ("19,7°", "Regen over 15 min"), so the panel never parses numbers or
 * knows a locale.
 *
 * Nothing here is ever needed for the alarm: a panel without Home Assistant
 * simply shows "–". Values older than ATS_HOME_INFO_STALE_SECONDS read as
 * stale, so an old temperature is never shown as if it were current. */

#define ATS_HOME_INFO_VALUE_MAX     15
#define ATS_HOME_INFO_RAIN_MAX      63
#define ATS_HOME_INFO_STALE_SECONDS (20 * 60)

typedef struct {
    bool valid;      /* received and not stale */
    char indoor[ATS_HOME_INFO_VALUE_MAX + 1];
    char outdoor[ATS_HOME_INFO_VALUE_MAX + 1];
    char rain[ATS_HOME_INFO_RAIN_MAX + 1];   /* empty: dry, nothing to show */
    uint32_t revision;  /* changes on every update and on going stale */
} ats_home_info_t;

/** Store a fresh update. Any argument may be NULL to clear that field. */
void ats_home_info_set(const char *indoor, const char *outdoor,
                       const char *rain);

/** Copy the current snapshot; safe from any task. */
void ats_home_info_get(ats_home_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ATS_HOME_INFO_H */
