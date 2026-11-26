#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { int day, code, high, low, rain; } Forecast;
typedef struct { int day; uint8_t humidity[24]; uint16_t wind_tenths[24]; } Hourly;
typedef struct { Forecast daily[7]; Hourly hours[7]; } WeatherWeek;
bool parse_weather_week(const char *json,size_t length,WeatherWeek *week);
