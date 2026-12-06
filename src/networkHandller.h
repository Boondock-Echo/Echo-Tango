#pragma once
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#if defined(ECHO)
constexpr uint32_t kNetworkTaskStackSize = 10 * 1024;
#else
constexpr uint32_t kNetworkTaskStackSize = 16 * 1024;
#endif
extern TaskHandle_t networkTaskHandle;
void networkTask(void *pvParameters);
bool networkHandler_isUploading();

void networkHandler_init();
void networkHandler_requestShutdown();
void networkHandler_setUploadPaused(bool paused);
bool networkHandler_isUploadPaused();
