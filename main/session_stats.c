#include "session_stats.h"
#include <stdio.h>
#include "esp_system.h"
#include "esp_timer.h"

static uint32_t min_heap;
static int64_t started_us;

void session_stats_start(void)
{
    min_heap = esp_get_free_heap_size();
    started_us = esp_timer_get_time();
}

void session_stats_sample(void)
{
    uint32_t free_now = esp_get_free_heap_size();
    if (free_now < min_heap) min_heap = free_now;
}

void session_stats_text(char *out, unsigned size)
{
    snprintf(out, size, "after %llu s, session min heap %u",
             (unsigned long long)((esp_timer_get_time() - started_us) / 1000000), (unsigned)min_heap);
}
