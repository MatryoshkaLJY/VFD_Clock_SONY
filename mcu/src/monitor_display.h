#ifndef MONITOR_DISPLAY_H
#define MONITOR_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#define MONITOR_DISPLAY_DEFAULT_PAGE 1u
#define MONITOR_DISPLAY_UNAVAILABLE_PERCENT 255u
#define MONITOR_DISPLAY_UNAVAILABLE_RATE UINT32_MAX

int monitor_display_init(void);

void monitor_display_control(bool enabled, bool set_page, uint8_t page,
			     bool show_now);
void monitor_display_show(void);
void monitor_display_set_time(uint8_t hour, uint8_t minute, uint8_t second);
void monitor_display_set_date(uint16_t year, uint8_t month, uint8_t day);
void monitor_display_set_stats(uint8_t cpu_percent, uint8_t mem_percent,
			       uint8_t gpu_percent, uint32_t rx_bps,
			       uint32_t tx_bps);
void monitor_display_toggle_view(void);
void monitor_display_invalidate_page(uint8_t page);

uint8_t monitor_display_get_page(void);
bool monitor_display_is_enabled(void);
bool monitor_display_valid_page(uint8_t page);
bool monitor_display_valid_percent(uint8_t percent);
bool monitor_display_valid_date(uint16_t year, uint8_t month, uint8_t day);

#endif /* MONITOR_DISPLAY_H */
