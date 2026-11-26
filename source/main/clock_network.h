#pragma once
#include "weather_data.h"
#include "nvs.h"
#include <time.h>
void network_start(nvs_handle_t storage);
bool network_has_ip(void);
bool network_take_week(WeatherWeek *result);
time_t network_take_time(void);
bool network_configure(nvs_handle_t storage,const char *line);
