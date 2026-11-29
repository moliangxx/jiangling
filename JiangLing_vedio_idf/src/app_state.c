#include "app_state.h"

#include "esp_timer.h"

jl_app_state_t g_app = {
    .stage = 0,
    .ip = {0, 0, 0, 0},
    .camera_ready = false,
    .http_ready = false,
    .streaming = false,
};

uint32_t jl_millis(void) {
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

uint8_t jl_crc8(const uint8_t *data, uint8_t len) {
    uint8_t crc = 0x00;
    for (uint8_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}
