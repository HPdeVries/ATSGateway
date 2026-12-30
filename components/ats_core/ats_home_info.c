#include "ats_home_info.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static ats_home_info_t s_info;
static int64_t s_received_us;
static uint32_t s_revision;

static void copy_field(char *dst, size_t capacity, const char *src)
{
    snprintf(dst, capacity, "%s", src != NULL ? src : "");
}

void ats_home_info_set(const char *indoor, const char *outdoor,
                       const char *rain)
{
    ats_home_info_t next = {.valid = true};
    copy_field(next.indoor, sizeof(next.indoor), indoor);
    copy_field(next.outdoor, sizeof(next.outdoor), outdoor);
    copy_field(next.rain, sizeof(next.rain), rain);

    portENTER_CRITICAL(&s_lock);
    const bool changed = !s_info.valid
        || strcmp(next.indoor, s_info.indoor) != 0
        || strcmp(next.outdoor, s_info.outdoor) != 0
        || strcmp(next.rain, s_info.rain) != 0;
    if (changed) {
        ++s_revision;
    }
    next.revision = s_revision;
    s_info = next;
    s_received_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_lock);
}

void ats_home_info_get(ats_home_info_t *out)
{
    if (out == NULL) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (s_info.valid && now - s_received_us
            > (int64_t)ATS_HOME_INFO_STALE_SECONDS * 1000000) {
        s_info.valid = false;
        ++s_revision;
        s_info.revision = s_revision;
    }
    *out = s_info;
    portEXIT_CRITICAL(&s_lock);
}
