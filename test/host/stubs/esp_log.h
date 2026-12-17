// Host stand-in for ESP-IDF's esp_log.h: logs nothing.
#pragma once
#define ESP_LOGI(tag, ...) ((void)(tag))
