#include "config.h"
#include "logger.h"

#include <cstdint>
#include <esp_private/wifi.h>
#include <esp_wifi.h>

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t *config);
extern "C" esp_err_t __real_esp_wifi_internal_tx_by_ref(wifi_interface_t iface, void *buffer,
                                                       size_t length, void *pbuf);

extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t *config)
{
    // Arduino overrides the ESP32 SDK's static TX pool with heap allocations.
    // Restore just the SDK's TX pool and keep Arduino's RX and cache sizing.
    wifi_init_config_t reservedConfig = *config;
    static_assert(WIFI_STATIC_TX_BUFFER_NUM > 0, "This ESP32 build needs the SDK static Wi-Fi TX pool");
    reservedConfig.tx_buf_type = 0; // Static TX buffers in wifi_init_config_t.
    reservedConfig.static_tx_buf_num = WIFI_STATIC_TX_BUFFER_NUM;
    reservedConfig.dynamic_tx_buf_num = 0;
    const esp_err_t result = __real_esp_wifi_init(&reservedConfig);
    if (result != ESP_OK)
    {
        logLocalWarnf("[WiFi] Static TX pool init failed buffers=%d esp_err=%d",
                      reservedConfig.static_tx_buf_num, result);
    }
    return result;
}

extern "C" esp_err_t __wrap_esp_wifi_internal_tx_by_ref(wifi_interface_t iface, void *buffer,
                                                       size_t length, void *pbuf)
{
    if (iface != WIFI_IF_STA)
    {
        return __real_esp_wifi_internal_tx_by_ref(iface, buffer, length, pbuf);
    }
#if WIFI_STA_USE_COPY_TX
    if (length > UINT16_MAX)
    {
        return ESP_ERR_INVALID_ARG;
    }
    // The copy API does not retain the lwIP pbuf while the frame is queued.
    return esp_wifi_internal_tx(iface, buffer, static_cast<uint16_t>(length));
#else
    return __real_esp_wifi_internal_tx_by_ref(iface, buffer, length, pbuf);
#endif
}
