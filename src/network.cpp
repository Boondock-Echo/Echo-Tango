#include "network.h"

#include <HTTPClient.h>
#include <mdns.h>
#include "sd_bus.h"
#include <WiFi.h>
#include <WiFiClient.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <lwip/sockets.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>
#include <fcntl.h>
#include <unistd.h>
#include <ArduinoJson.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <new>

#include "boondock_server.h"
#include "wifi_enterprise.h"
#include "common.h"
#include "config.h"
#include "logger.h"
#include "nvs.h"
#include "health.h"
#include "main.h"
#include "recorder.h"
#include "settings.h"
#include "timekeeper.h"
#include "upload_queue.h"
#include "system_assets.h"
#include "networkHandller.h"
#if defined(ECHO)
#include "mqtt_task.h"
#endif

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>

namespace
{
	constexpr unsigned long kMdnsRetryIntervalMs = 30UL * 1000UL;
	unsigned long lastMdnsStartAttemptMs = 0;
	bool mdnsResponderRunning = false;
	IPAddress mdnsResponderIp;
	char mdnsResponderHostname[MAX_HOSTNAME_LENGTH + 1] = {};

	const String &getLocalHostname()
	{
		static String hostname;
		hostname = appSettings.hostname;
		return hostname;
	}

	bool startMdnsResponder()
	{
		const String &hostname = getLocalHostname();
		const bool wasRunning = mdnsResponderRunning;
		lastMdnsStartAttemptMs = millis();
		mdns_free();
		esp_err_t error = mdns_init();
		if (error == ESP_OK)
		{
			error = mdns_hostname_set(hostname.c_str());
			if (error == ESP_OK)
			{
				error = mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
			}
			if (error != ESP_OK)
			{
				mdns_free();
			}
		}
		if (error != ESP_OK)
		{
			mdnsResponderRunning = false;
			logLocalWarnf("[mDNS] Failed to register %s.local", hostname.c_str());
			return false;
		}

		mdnsResponderRunning = true;
		mdnsResponderIp = WiFi.localIP();
		std::strncpy(mdnsResponderHostname, hostname.c_str(), sizeof(mdnsResponderHostname) - 1);
		if (wasRunning)
		{
			logDebugf("[mDNS] Refreshed http://%s.local", hostname.c_str());
		}
		else
		{
			logEventf("[mDNS] Device available at http://%s.local\n", hostname.c_str());
		}
		return true;
	}

	void stopMdnsResponder()
	{
		if (mdnsResponderRunning)
			mdns_free();
		mdnsResponderRunning = false;
		lastMdnsStartAttemptMs = 0;
	}

	void maintainMdnsResponder()
	{
		if (!appSettings.webserverEnabled || boondock_server_isAPModeActive())
		{
			stopMdnsResponder();
			return;
		}
		if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED)
		{
			return;
		}

		const unsigned long now = millis();
		if (mdnsResponderRunning)
		{
			if (mdnsResponderIp == WiFi.localIP() &&
				std::strcmp(mdnsResponderHostname, appSettings.hostname) == 0)
			{
				return;
			}
		}
		else if (lastMdnsStartAttemptMs != 0 && now - lastMdnsStartAttemptMs < kMdnsRetryIntervalMs)
		{
			return;
		}

		// Keep a working responder on a stable connection. Rebuilding it needs
		// another contiguous SDK task stack and can fail while uploads use RAM.
		startMdnsResponder();
	}

bool cloudPathMonitoringPaused()
{
	if (networkHandler_isUploadPaused() || networkHandler_isUploading())
	{
		return true;
	}
#if defined(ECHO)
	if (mqtt_isCommandInProgress())
	{
		return true;
	}
#endif
	return false;
}

/** Terminal JSON on UART (record/upload pattern); not gated by log.serialEvent */
static void wifiEmitStaTerminalSimple(const char *ev, const String &summaryLine)
{
	StaticJsonDocument<512> terminalDoc;
	terminalDoc["tm"] = getFormattedTimeWithTimezone();
	terminalDoc["ty"] = "event";
	terminalDoc["ev"] = ev;
	terminalDoc["ms"] = summaryLine;
	terminalDoc["mc"] = getDeviceId();
	terminalDoc["si"] = getSessionId();
	String terminalJson;
	serializeJson(terminalDoc, terminalJson);
	serialWriteJsonAtomic(terminalJson);
}
} // namespace

// Cloud path health: TCP to API while STA reports connected (file scope; used by anonymous namespace helpers).
static std::atomic<uint32_t> g_cloudPathConsecutiveFailures{0};
static std::atomic<unsigned long> g_cloudPathLastSuccessMs{0};
static unsigned long g_cloudPathLastRecoveryMs = 0;
static unsigned long g_cloudPathLastIdleProbeMs = 0;
static std::atomic<unsigned long> g_cloudPathBootMs{0};
static std::atomic<bool> g_cloudPathFullRebootDue{false};
// Only NetworkTask changes this streak. A successful TCP handshake alone does not clear it.
static uint8_t g_cloudPathAudioStalls = 0;
static constexpr uint8_t kAudioStallsBeforeRecovery = 2;

void network_clearCloudPathFullRebootDue()
{
	g_cloudPathFullRebootDue = false;
}

bool network_isCloudPathFullRebootDue()
{
	return g_cloudPathFullRebootDue;
}

void network_recordCloudPathConnectResult(bool success)
{
	if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED)
	{
		return;
	}
	if (success)
	{
		g_cloudPathConsecutiveFailures = 0;
		g_cloudPathLastSuccessMs = millis();
		g_cloudPathFullRebootDue = false;
		return;
	}
	if (g_cloudPathConsecutiveFailures < 0xFFFFU)
	{
		g_cloudPathConsecutiveFailures++;
	}
}

bool network_isCloudPathOk()
{
	return g_cloudPathConsecutiveFailures == 0;
}

// Mutex timeout tracking (file scope for access from other files)
MutexMetrics g_mutexMetrics = {};

// Network quality metrics (file scope for access from other files)
NetworkQualityMetrics g_networkQualityMetrics = {};

// Endpoint health metrics (file scope for access from other files)
EndpointHealthMetrics g_endpointHealthMetrics[kApiEndpointCount] = {};

static uint16_t getUploadPort(size_t idx)
{
	return appSettings.upload.apiPorts[idx];
}

namespace
{
	// Shared WiFi client for uploadAudioFile + cooperative event send from NetworkTask (single-threaded use).
	WiFiClient g_networkSharedWiFiClient;
	// Helper function to mask hostnames in logs for security
	const char *maskHostnameForLogging(const char *host)
	{
		if (host == nullptr || strlen(host) == 0)
		{
			return "[null]";
		}
		// Return generic placeholder to avoid exposing server infrastructure
		//return "boondockecho.com";
		return host;
	}

	bool wifiEverConnected = false;
	bool wifiDisconnectLogged = false;
	std::atomic<unsigned long> wifiConnectedAtMs{0};				  // Timestamp when WiFi last got IP address
	constexpr unsigned long kEventSendDelayAfterWiFiConnectMs = 3000; // Wait 3 seconds after WiFi connects before sending events

	// Deferred WiFi event handling to avoid stack overflow in arduino_events task
	struct DeferredWiFiEvent
	{
		bool gotIp = false;
		bool lostIp = false;
		bool disconnected = false;
		int disconnectReason = 0;
		char ipAddress[16]; // IPv4 address max length
	};
	DeferredWiFiEvent deferredWiFiEvent = {};

	constexpr size_t kUploadChunkSize = UPLOAD_TCP_CHUNK_SIZE;
	alignas(4) uint8_t uploadBuffer[kUploadChunkSize];

	SemaphoreHandle_t uploadMutex = nullptr;

	// Event queue for async event sending
#if defined(ECHO)
	constexpr size_t kEventQueueSize = 10;
	constexpr unsigned long kMaxEventAgeMs = 30000; // drop events older than 30s
#else
	constexpr size_t kEventQueueSize = 32;
#endif
	// sendConfigMessage() JSON must fit here; long Wi‑Fi SSID + full recorder config exceeded 512 and broke parsing server-side.
	constexpr size_t kMaxEventMessageLength = 1536;
	struct EventQueueEntry
	{
		char eventType[32];
		char eventMessage[kMaxEventMessageLength];
		bool hasSettings;
		char settingsJson[1024];
		uint32_t sequence;
#if defined(ECHO)
		unsigned long enqueuedAtMs;
		uint32_t eventCounter;
#endif
	};
	std::atomic<QueueHandle_t> eventQueue{nullptr};
	std::atomic_flag eventQueueStarting = ATOMIC_FLAG_INIT;
	StaticQueue_t eventQueueControl;
	StaticSemaphore_t eventQueueMutexStorage;
	SemaphoreHandle_t eventQueueMutex = nullptr;
	uint32_t nextEventSequence = 0;

	struct UploadEventBatch
	{
		std::unique_ptr<char[], decltype(&heap_caps_free)> json{nullptr, heap_caps_free};
		size_t bytes = 0;
		uint32_t firstSequence = 0;
		uint32_t lastSequence = 0;
	};

	UploadEventBatch prepareUploadEvents(QueueHandle_t queue)
	{
		UploadEventBatch batch;
		if (queue == nullptr || uxQueueMessagesWaiting(queue) == 0)
			return batch;

		// Copy a FIFO snapshot while producers are excluded. The originals stay
		// in the queue until the entire multipart request has been written.
		constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
		void *storage = heap_caps_malloc(kEventQueueSize * sizeof(EventQueueEntry), caps);
		if (storage == nullptr)
			return batch;
		std::unique_ptr<EventQueueEntry[], decltype(&heap_caps_free)> snapshot(
			new (storage) EventQueueEntry[kEventQueueSize], heap_caps_free);
		xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
		const size_t count = uxQueueMessagesWaiting(queue);
		for (size_t i = 0; i < count; ++i)
		{
			xQueueReceive(queue, &snapshot[i], 0);
			xQueueSend(queue, &snapshot[i], 0);
		}
		xSemaphoreGive(eventQueueMutex);
		if (count == 0)
			return batch;

		// Reuse the JSON document for each entry and grow the wire buffer in PSRAM.
		DynamicJsonDocument doc(4096);
		DynamicJsonDocument message(3072);
		if (doc.capacity() == 0 || message.capacity() == 0)
			return batch;
		size_t length = 1; // Space for the opening bracket.
		size_t capacity = 0;
		for (size_t i = 0; i < count; ++i)
		{
			const EventQueueEntry &entry = snapshot[i];
			doc.clear();
			JsonObject object = doc.to<JsonObject>();
			object["event_type"] = entry.eventType;
			if (!deserializeJson(message, entry.eventMessage) && message.is<JsonObject>())
				object["event_data"] = message;
			else
				object.createNestedObject("event_data")["message"] = entry.eventMessage;
			if (entry.hasSettings && !deserializeJson(message, entry.settingsJson) && message.is<JsonObject>())
				object["event_data"]["settings"] = message;
			if (doc.overflowed())
				return UploadEventBatch{};

			const size_t required = length + (i != 0) + measureJson(doc) + 2;
			if (required > capacity)
			{
				capacity = std::max(required, capacity + capacity / 2);
				char *oldJson = batch.json.release();
				auto *json = static_cast<char *>(heap_caps_realloc(oldJson, capacity, caps));
				batch.json.reset(json != nullptr ? json : oldJson);
				if (json == nullptr)
					return UploadEventBatch{};
			}
			if (i != 0)
				batch.json[length++] = ',';
			length += serializeJson(doc, batch.json.get() + length, capacity - length);
		}
		batch.json[0] = '[';
		batch.json[length++] = ']';
		batch.bytes = length;
		batch.firstSequence = snapshot[0].sequence;
		batch.lastSequence = snapshot[count - 1].sequence;
		return batch;
	}

	void removeSentUploadEvents(QueueHandle_t queue, const UploadEventBatch &batch)
	{
		// Producers may have evicted older entries while the upload ran.
		// Only remove entries in the transmitted sequence range, including wrap.
		const uint32_t span = batch.lastSequence - batch.firstSequence;
		EventQueueEntry entry;
		xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
		while (xQueuePeek(queue, &entry, 0) == pdTRUE &&
			   entry.sequence - batch.firstSequence <= span)
		{
			xQueueReceive(queue, &entry, 0);
		}
		xSemaphoreGive(eventQueueMutex);
	}


	QueueHandle_t ensureEventQueue()
	{
		QueueHandle_t queue = eventQueue.load();
		if (queue != nullptr || eventQueueStarting.test_and_set())
		{
			return queue;
		}

		queue = eventQueue.load();
		if (queue == nullptr)
		{
			const size_t bytes = kEventQueueSize * sizeof(EventQueueEntry);
			auto *storage = static_cast<uint8_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
			if (storage != nullptr)
			{
				// The queue is task-only. Its control block stays in internal RAM.
				queue = xQueueCreateStatic(kEventQueueSize, sizeof(EventQueueEntry), storage, &eventQueueControl);
				if (queue == nullptr)
				{
					heap_caps_free(storage);
				}
			}
			if (queue == nullptr)
			{
				queue = xQueueCreate(kEventQueueSize, sizeof(EventQueueEntry));
			}
			if (queue != nullptr)
				eventQueueMutex = xSemaphoreCreateMutexStatic(&eventQueueMutexStorage);
			eventQueue.store(queue);
		}
		eventQueueStarting.clear();
		return queue;
	}

#if defined(ECHO)
	static unsigned long g_eventDroppedTooOld = 0;
	static unsigned long g_eventDroppedNoTime = 0;
	static std::atomic<unsigned long> g_eventDroppedQueueFull{0};
#endif

	// Startup grace period for event send failures (suppress warnings for first 60 seconds)
	static unsigned long deviceStartupMs = 0;
	constexpr unsigned long kEventSendFailureGracePeriodMs = 60000; // 60 seconds

	// Circuit breaker constants
	constexpr uint32_t kCircuitBreakerFailureThreshold = 3;
	constexpr unsigned long kCircuitBreakerResetTimeMs = 60000; // Reset after 60 seconds

	constexpr uint8_t kApiFailureThreshold = 5;

	// Rate limiting for event sending failures
	unsigned long lastEventSendFailedLogMs = 0;					   // Last time event send failure was logged
	bool lastEventSendFailedState = false;						   // Previous state of event send failure
	constexpr unsigned long kEventErrorLogIntervalMs = 30000;	   // Log errors at most every 30 seconds
	constexpr unsigned long kEventStateChangeLogIntervalMs = 1000; // Log state changes immediately (1 second debounce)

	// Upload and event statistics tracking
	time_t lastUploadEpoch = 0;			   // Epoch time of the start time of the last file uploaded
	unsigned long totalUploadCount = 0;	   // Total number of successful uploads
	unsigned long totalUploadAttempts = 0; // Total number of upload attempts (successful + failed)
	unsigned long totalEventCount = 0;	   // Total number of events sent
	time_t lastEventEpoch = 0;			   // Epoch time of the last event sent

	// Simplified endpoint state - tracks failures, dead status, and recovery timing
	struct ApiEndpointState
	{
		const char *host = nullptr;
		uint8_t failureCount = 0;
		bool dead = false;
		unsigned long markedDeadAtMs = 0; // Timestamp when endpoint was marked dead (0 if not dead)
	};

	ApiEndpointState apiEndpointStates[kApiEndpointCount];
	bool apiEndpointsInitialized = false;

	// Initialize endpoint health metrics
	void initializeEndpointHealthMetrics()
	{
		for (size_t i = 0; i < kApiEndpointCount; ++i)
		{
			const char *configured = appSettings.upload.apiHosts[i];
			if (configured == nullptr || configured[0] == '\0')
			{
				configured = (i < (sizeof(kApiEndpoints) / sizeof(kApiEndpoints[0]))) ? kApiEndpoints[i] : nullptr;
			}
			g_endpointHealthMetrics[i].host = configured;
			g_endpointHealthMetrics[i].healthScore = 100.0f;
			g_endpointHealthMetrics[i].minResponseTimeMs = UINT32_MAX;
			g_endpointHealthMetrics[i].consecutiveFailures = 0;
			network_resetCircuitBreaker(i);
		}
	}

	void ensureUploadResources()
	{
		if (uploadMutex == nullptr)
		{
			uploadMutex = xSemaphoreCreateMutex();
			if (uploadMutex == nullptr)
			{
				Serial.println("Failed to create upload mutex");
			}
		}
	}

	// Helper function to get User-Agent string (cached to avoid stack allocations)
	const char *getUserAgentString()
	{
		// Cache the User-Agent string in static storage to avoid stack allocations
		static char userAgentBuffer[64] = {0};
		static bool initialized = false;

		if (!initialized)
		{
			// Extract prefix from FIRMWARE (everything before first dash)
			String firmware = String(FIRMWARE);
			int dashIndex = firmware.indexOf('-');
			String prefix = (dashIndex > 0) ? firmware.substring(0, dashIndex) : "TANGO";

			// Format: "Boondock-<PREFIX> V-<FIRMWARE>"
			String userAgent = "Boondock-" + prefix + " V-" + firmware;

			// Copy to static buffer (truncate if too long)
			size_t len = userAgent.length();
			if (len >= sizeof(userAgentBuffer))
			{
				len = sizeof(userAgentBuffer) - 1;
			}
			strncpy(userAgentBuffer, userAgent.c_str(), len);
			userAgentBuffer[len] = '\0';

			initialized = true;
		}

		return userAgentBuffer;
	}

	static unsigned long uploadBodyTimeoutMs(size_t contentLength)
	{
		const uint64_t estimatedMs =
			(static_cast<uint64_t>(contentLength) * 1000ULL + UPLOAD_MIN_BYTES_PER_SECOND - 1ULL) /
			UPLOAD_MIN_BYTES_PER_SECOND;
		return estimatedMs > UPLOAD_BODY_TIMEOUT_MS ? static_cast<unsigned long>(estimatedMs) : UPLOAD_BODY_TIMEOUT_MS;
	}


	// Exponential backoff between TCP retries; always brief cooldown after final failure (incl. maxRetries=1).
	static void delayAfterTcpConnectFailure(uint8_t attempt, uint8_t maxRetries)
	{
		esp_task_wdt_reset();
		uint32_t delayMs = 50u;
		if (attempt + 1u < maxRetries)
		{
			delayMs = 50u << attempt;
			if (delayMs > 500u)
			{
				delayMs = 500u;
			}
		}
		vTaskDelay(pdMS_TO_TICKS(delayMs > 0 ? delayMs : 1));
	}

	static void delayAfterEndpointFailure(size_t endpointIndex)
	{
		constexpr uint32_t kBaseBackoffMs = 50;
		const uint32_t backoffMs = network_calculateAdaptiveBackoff(endpointIndex, kBaseBackoffMs);
		esp_task_wdt_reset();
		vTaskDelay(pdMS_TO_TICKS(backoffMs > 0 ? backoffMs : 1));
	}

	// WiFi.hostByName() has its own long wait. Submit to lwIP's TCP/IP task
	// instead. A late callback only has a ticket, never a caller's stack address.
	struct ApiLookup
	{
		uintptr_t ticket = 0;
		char host[kMaxApiHostLength + 1];
		uint32_t address = 0;
		bool done = false;
	};
	ApiLookup apiLookups[DNS_TABLE_SIZE];
	portMUX_TYPE lookupLock = portMUX_INITIALIZER_UNLOCKED;
	uintptr_t nextLookupTicket = 0;

	void finishApiLookup(const char *, const ip_addr_t *result, void *arg)
	{
		portENTER_CRITICAL(&lookupLock);
		for (auto &lookup : apiLookups)
		{
			if (lookup.ticket != reinterpret_cast<uintptr_t>(arg)) continue;
			lookup.address = result && IP_IS_V4(result) ? ip4_addr_get_u32(ip_2_ip4(result)) : 0;
			lookup.done = true;
			break;
		}
		portEXIT_CRITICAL(&lookupLock);
	}

	void startApiLookup(void *arg)
	{
		char name[kMaxApiHostLength + 1] = {};
		portENTER_CRITICAL(&lookupLock);
		for (const auto &lookup : apiLookups)
		{
			if (lookup.ticket != reinterpret_cast<uintptr_t>(arg)) continue;
			memcpy(name, lookup.host, sizeof(name));
			break;
		}
		portEXIT_CRITICAL(&lookupLock);
		if (!name[0]) return; // The caller already timed out.

		ip_addr_t ip = {};
		const err_t rc = dns_gethostbyname_addrtype(name, &ip, finishApiLookup, arg, LWIP_DNS_ADDRTYPE_IPV4);
		if (rc != ERR_INPROGRESS)
			finishApiLookup(name, rc == ERR_OK ? &ip : nullptr, arg);
	}

	int resolveApiHost(const char *host, IPAddress &address, uint32_t started, uint32_t timeoutMs)
	{
		if (!host || !*host || strlen(host) > kMaxApiHostLength) return EINVAL;
		if (address.fromString(host)) return uint32_t(address) ? 0 : EHOSTUNREACH;

		ApiLookup *request = nullptr;
		portENTER_CRITICAL(&lookupLock);
		for (auto &lookup : apiLookups)
		{
			if (lookup.ticket) continue;
			if (!++nextLookupTicket) ++nextLookupTicket;
			lookup.ticket = nextLookupTicket;
			lookup.done = false;
			strlcpy(lookup.host, host, sizeof(lookup.host));
			request = &lookup;
			break;
		}
		portEXIT_CRITICAL(&lookupLock);
		if (!request) return EAGAIN;

		void *ticket = reinterpret_cast<void *>(request->ticket);
		const bool posted = tcpip_try_callback(startApiLookup, ticket) == ERR_OK;
		for (;;)
		{
			const uint32_t elapsed = millis() - started;
			portENTER_CRITICAL(&lookupLock);
			const bool done = request->done;
			const uint32_t ip = request->address;
			const bool stop = !posted || done || elapsed >= timeoutMs;
			if (stop) request->ticket = 0;
			portEXIT_CRITICAL(&lookupLock);
			if (stop)
			{
				if (!posted) return EAGAIN;
				if (!done || elapsed >= timeoutMs) return ETIMEDOUT;
				if (!ip) return EHOSTUNREACH;
				address = ip;
				return 0;
			}
			vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(5, timeoutMs - elapsed)));
		}
	}

	// Retain the socket error before closing the descriptor. WiFiClient::connect()
	// can return after select() or SO_ERROR with errno still set to EINPROGRESS.
	int connectApiSocket(WiFiClient &client, const char *host, uint16_t port,
						 unsigned long timeoutMs, const char *&stage)
	{
		const uint32_t started = millis();
		IPAddress address;
		stage = "resolve";
		const int resolveError = resolveApiHost(host, address, started, timeoutMs);
		if (resolveError != 0) return resolveError;
		if (uint32_t(millis() - started) >= timeoutMs) return ETIMEDOUT;

		stage = "socket";
		const int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
		{
			return errno;
		}
		const auto fail = [fd](int error) {
			close(fd);
			return error;
		};

		stage = "nonblocking";
		if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
		{
			return fail(errno);
		}
		sockaddr_in remote = {};
		remote.sin_family = AF_INET;
		remote.sin_port = htons(port);
		remote.sin_addr.s_addr = static_cast<uint32_t>(address);

		stage = "connect";
		if (lwip_connect(fd, reinterpret_cast<const sockaddr *>(&remote), sizeof(remote)) < 0)
		{
			if (errno != EINPROGRESS)
			{
				return fail(errno);
			}

			stage = "select";
			fd_set writable;
			FD_ZERO(&writable);
			FD_SET(fd, &writable);
			const uint32_t elapsed = millis() - started;
			if (elapsed >= timeoutMs) return fail(ETIMEDOUT);
			const uint32_t remaining = timeoutMs - elapsed;
			timeval wait = {static_cast<long>(remaining / 1000), static_cast<long>((remaining % 1000) * 1000)};
			const int ready = select(fd + 1, nullptr, &writable, nullptr, &wait);
			if (ready <= 0)
			{
				return fail(ready == 0 ? ETIMEDOUT : errno);
			}

			stage = "so_error";
			int socketError = 0;
			socklen_t length = sizeof(socketError);
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &length) < 0)
			{
				return fail(errno);
			}
			if (socketError != 0)
			{
				return fail(socketError);
			}
		}

		stage = "socket_options";
		const timeval timeout = {static_cast<long>(timeoutMs / 1000), static_cast<long>((timeoutMs % 1000) * 1000)};
		if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0 ||
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
			fcntl(fd, F_SETFL, 0) < 0)
		{
			return fail(errno);
		}
		client = WiFiClient(fd);
		return 0;
	}

	// Helper function to connect WiFiClient with watchdog feeding and retry logic
	// Returns true if connection successful, false otherwise
	// The timeout applies to each connection attempt.
	bool connectWiFiClientWithRetry(WiFiClient &client, const char *host, uint16_t port,
									const char *operation, uint8_t maxRetries, unsigned long connectionTimeoutMs)
	{
		for (uint8_t attempt = 0; attempt < maxRetries; ++attempt)
		{
			// Feed watchdog before connection attempt
			esp_task_wdt_reset();

			unsigned long attemptStartMs = millis();
			const char *stage = nullptr;
			const int connectError = connectApiSocket(client, host, port, connectionTimeoutMs, stage);
			const unsigned long elapsedMs = millis() - attemptStartMs;

			// Feed watchdog immediately after connection attempt
			esp_task_wdt_reset();

			if (connectError == 0)
			{
				logDebugf("[Network] Successfully connected to %s:%u operation=%s attempt=%u/%u elapsed_ms=%lu",
						  maskHostnameForLogging(host), port, operation, attempt + 1, maxRetries, elapsedMs);
				network_recordCloudPathConnectResult(true);
				return true;
			}

			logLocalWarnf("[Network] Connection error to %s:%u operation=%s attempt=%u/%u elapsed_ms=%lu "
						  "timeout_ms=%lu stage=%s errno=%d",
						  maskHostnameForLogging(host), port, operation, attempt + 1, maxRetries, elapsedMs,
						  connectionTimeoutMs, stage, connectError);

			delayAfterTcpConnectFailure(attempt, maxRetries);
		}

		// All retries failed
		if (WiFi.isConnected() && WiFi.status() == WL_CONNECTED)
		{
			network_recordCloudPathConnectResult(false);
		}
		return false;
	}

	void ensureApiEndpoints()
	{
		if (apiEndpointsInitialized)
		{
			return;
		}

		for (size_t i = 0; i < kApiEndpointCount; ++i)
		{
			const char *configured = appSettings.upload.apiHosts[i];
			if (configured == nullptr || configured[0] == '\0')
			{
				configured = (i < (sizeof(kApiEndpoints) / sizeof(kApiEndpoints[0]))) ? kApiEndpoints[i] : nullptr;
			}
			apiEndpointStates[i].host = configured;
			apiEndpointStates[i].failureCount = 0;
			apiEndpointStates[i].dead = false;
			apiEndpointStates[i].markedDeadAtMs = 0;
		}

		apiEndpointsInitialized = true;
		initializeEndpointHealthMetrics();
	}

	void notifyApiFailure(const char *host, const String &reason, uint8_t failures, bool markedDead)
	{
		// Report dead endpoints to Serial port (always JSON format)
		if (markedDead)
		{
			String message = "Endpoint marked DEAD: ";
			message += (host ? host : "(null)");
			message += " (failures=";
			message += String(static_cast<unsigned>(failures));
			message += ")";
			Serial.print("{\"ty\":\"error\",\"ms\":\"");
			// Escape JSON special characters
			for (size_t i = 0; i < message.length(); ++i)
			{
				char c = message.charAt(i);
				if (c == '"' || c == '\\')
				{
					Serial.print('\\');
				}
				Serial.print(c);
			}
			Serial.print("\",\"mc\":\"");
			Serial.print(getDeviceId());
			Serial.print("\",\"si\":\"");
			Serial.print(getSessionId());
			Serial.println("\"}");
		}
		else
		{
		}
	}

	void handleWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
	{
		logDebugf("[WiFi] Event received: %d", static_cast<int>(event));
		switch (event)
		{
		case ARDUINO_EVENT_WIFI_STA_CONNECTED:
			logDebugf("[WiFi] Station connected to AP");
			break;
		case ARDUINO_EVENT_WIFI_STA_GOT_IP:
		{
			// MINIMAL work in event handler to prevent stack overflow
			// Defer all logging and event sending to network_loop()
			deferredWiFiEvent.gotIp = true;
			IPAddress ip = WiFi.localIP();
			snprintf(deferredWiFiEvent.ipAddress, sizeof(deferredWiFiEvent.ipAddress),
					 "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
			wifiEverConnected = true;
			wifiDisconnectLogged = false;
			wifiConnectedAtMs = millis(); // Record when WiFi connected for event delay
			timeKeeper().notifyNetworkConnected();

			// Reset dead endpoints when WiFi reconnects to allow retry
			for (size_t i = 0; i < kApiEndpointCount; ++i)
			{
				if (apiEndpointStates[i].dead)
				{
					apiEndpointStates[i].dead = false;
					apiEndpointStates[i].failureCount = 0;
					apiEndpointStates[i].markedDeadAtMs = 0;
				}
			}
		}
		break;
		case ARDUINO_EVENT_WIFI_STA_LOST_IP:
			// Defer logging to network_loop()
			deferredWiFiEvent.lostIp = true;
			wifiConnectedAtMs = 0; // Reset connection timestamp
			break;
		case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
			// Defer logging to network_loop()
			logDebugf("[WiFi] Station disconnected (reason: %d)",
					  info.wifi_sta_disconnected.reason);
			wifiDisconnectLogged = false;
			wifiConnectedAtMs = 0; // Reset connection timestamp
			deferredWiFiEvent.disconnected = true;
			deferredWiFiEvent.disconnectReason = info.wifi_sta_disconnected.reason;
			break;
		case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
		{
			// Station connected to AP - print MAC address
			// In AP mode, logger will output plain text automatically
			uint8_t *mac = info.wifi_ap_staconnected.mac;
			Serial.printf("[AP] Client connected - MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
						  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
		break;
		case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
		{
			// Station disconnected from AP - print MAC address
			// In AP mode, logger will output plain text automatically
			uint8_t *mac = info.wifi_ap_stadisconnected.mac;
			Serial.printf("[AP] Client disconnected - MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
						  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
		break;
		default:
			break;
		}
	}

	// Fill outIndices with healthy endpoint indices in random order (Fisher-Yates shuffle).
	// When Custom (slot 3) is enabled and valid, use only slot 3 for all API. Otherwise use regions 0,1,2.
	void getHealthyEndpointIndices(size_t *outIndices, size_t maxCount, size_t &outCount, bool shuffle = true)
	{
		ensureApiEndpoints();
		outCount = 0;

		const ApiEndpointState &customEp = apiEndpointStates[3];
		const bool customValid = appSettings.upload.enabled[3] && customEp.host != nullptr && std::strlen(customEp.host) > 0 && getUploadPort(3) != 0;

		if (customValid)
		{
			if (maxCount > 0)
			{
				outIndices[0] = 3;
				outCount = 1;
			}
			return;
		}

		for (size_t i = 0; i < 3 && outCount < maxCount; ++i)
		{
			const ApiEndpointState &endpoint = apiEndpointStates[i];
			if (!appSettings.upload.enabled[i] || endpoint.dead || endpoint.host == nullptr || std::strlen(endpoint.host) == 0)
				continue;
			uint16_t port = getUploadPort(i);
			if (port == 0)
				continue;
			outIndices[outCount++] = i;
		}
		for (size_t i = outCount; shuffle && i > 1; --i)
		{
			size_t j = static_cast<size_t>(random(i));
			size_t tmp = outIndices[j];
			outIndices[j] = outIndices[i - 1];
			outIndices[i - 1] = tmp;
		}
	}

	bool cloudPathSecondaryWanProbeOk()
	{
		WiFiClient c;
		esp_task_wdt_reset();
		const unsigned long startMs = millis();
		errno = 0;
		const bool ok = c.connect(CLOUD_PATH_SECONDARY_PROBE_HOST, CLOUD_PATH_SECONDARY_PROBE_PORT,
								  CLOUD_PATH_SECONDARY_PROBE_TIMEOUT_MS);
		const int probeErrno = errno;
		const unsigned long elapsedMs = millis() - startMs;
		esp_task_wdt_reset();
		if (ok)
		{
			c.stop();
		}
		else
		{
			logLocalWarnf("[Network] Secondary WAN probe failed host=%s port=%u elapsed_ms=%lu timeout_ms=%lu errno=%d",
					 CLOUD_PATH_SECONDARY_PROBE_HOST, CLOUD_PATH_SECONDARY_PROBE_PORT, elapsedMs,
					 CLOUD_PATH_SECONDARY_PROBE_TIMEOUT_MS, probeErrno);
		}
		return ok;
	}

	void cloudPathTryIdleProbe()
	{
		if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED)
		{
			return;
		}
		ensureApiEndpoints();
		size_t idx = 0;
		const char *host = nullptr;
		uint16_t port = 0;
		if (!network_getRandomHealthyEndpoint(idx, host, port) || host == nullptr)
		{
			for (size_t i = 0; i < kApiEndpointCount; ++i)
			{
				if (!appSettings.upload.enabled[i])
				{
					continue;
				}
				const char *h = appSettings.upload.apiHosts[i];
				if (h == nullptr || h[0] == '\0')
				{
					h = (i < (sizeof(kApiEndpoints) / sizeof(kApiEndpoints[0]))) ? kApiEndpoints[i] : nullptr;
				}
				if (h == nullptr || h[0] == '\0')
				{
					continue;
				}
				host = h;
				port = getUploadPort(i);
				if (port == 0)
				{
					port = DEFAULT_API_PORT;
				}
				break;
			}
		}
		if (host == nullptr || host[0] == '\0')
		{
			return;
		}
		WiFiClient client;
		connectWiFiClientWithRetry(client, host, port, "idle_probe", 1, 2000);
	}

	bool cloudPathMaybeRecover(unsigned long nowMs)
	{
		if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED || networkHandler_isUploading())
		{
			return false;
		}
		const bool stalled = g_cloudPathAudioStalls != 0;
		const uint32_t failureCount = g_cloudPathConsecutiveFailures;
		constexpr uint32_t kFailuresAfterStall = 3;
		if (failureCount < (stalled ? kFailuresAfterStall : CLOUD_PATH_FAILURE_THRESHOLD) &&
			g_cloudPathAudioStalls < kAudioStallsBeforeRecovery)
		{
			return false;
		}
		if (g_cloudPathLastRecoveryMs != 0 &&
			nowMs - g_cloudPathLastRecoveryMs < CLOUD_PATH_RECOVERY_MIN_INTERVAL_MS)
		{
			return false;
		}
		const unsigned long lastSuccess = g_cloudPathLastSuccessMs;
		if (lastSuccess > 0)
		{
			if (!stalled && (nowMs - lastSuccess) < CLOUD_PATH_MIN_TIME_SINCE_LAST_SUCCESS_MS)
			{
				return false;
			}
		}
		else
		{
			if (g_cloudPathBootMs > 0 && (nowMs - g_cloudPathBootMs) < CLOUD_PATH_BOOT_GRACE_MS)
			{
				return false;
			}
		}

		if (!stalled && cloudPathSecondaryWanProbeOk())
		{
			logInfof("[Network] Cloud path recovery skipped: secondary probe OK (WAN reachable; likely API outage)");
			g_cloudPathLastRecoveryMs = nowMs;
			return false;
		}

		logLocalWarnf("[Network] Rebuilding station after TCP failures=%lu audio_stalls=%u",
					  static_cast<unsigned long>(failureCount), static_cast<unsigned>(g_cloudPathAudioStalls));
		g_cloudPathLastRecoveryMs = nowMs;
		g_cloudPathConsecutiveFailures = 0;
		g_cloudPathAudioStalls = 0;
		network_reconnectWiFi();
		return true;
	}

	void cloudPathUpdateFullRebootDue(unsigned long nowMs)
	{
		if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED || g_cloudPathFullRebootDue)
		{
			return;
		}
		if (g_cloudPathLastRecoveryMs != 0 && nowMs - g_cloudPathLastRecoveryMs < CLOUD_PATH_FULL_REBOOT_EVAL_INTERVAL_MS)
		{
			return;
		}

		static unsigned long s_lastEvalMs = 0;
		if (s_lastEvalMs != 0 && (nowMs - s_lastEvalMs) < CLOUD_PATH_FULL_REBOOT_EVAL_INTERVAL_MS)
		{
			return;
		}
		s_lastEvalMs = nowMs;

		bool pastDeadline = false;
		if (g_cloudPathLastSuccessMs > 0)
		{
			pastDeadline = (nowMs - g_cloudPathLastSuccessMs) >= CLOUD_PATH_FULL_REBOOT_AFTER_MS;
		}
		else if (g_cloudPathBootMs > 0)
		{
			pastDeadline = (nowMs - g_cloudPathBootMs) >= CLOUD_PATH_FULL_REBOOT_AFTER_MS;
		}
		else
		{
			return;
		}

		if (!pastDeadline)
		{
			return;
		}

		if (cloudPathSecondaryWanProbeOk())
		{
			return;
		}

		g_cloudPathFullRebootDue = true;
		logErrorf("[Network] No successful cloud TCP for %lu min and WAN probe failed — full reboot after recording completes",
				  static_cast<unsigned long>(CLOUD_PATH_FULL_REBOOT_AFTER_MS / 60000UL));
	}

} // namespace

bool network_getRandomHealthyEndpoint(size_t &indexOut, const char *&hostOut, uint16_t &portOut)
{
	ensureApiEndpoints();

	if (appSettings.upload.enabled[3] && apiEndpointStates[3].host != nullptr && std::strlen(apiEndpointStates[3].host) > 0 && getUploadPort(3) != 0)
	{
		indexOut = 3;
		hostOut = apiEndpointStates[3].host;
		portOut = getUploadPort(3);
		return true;
	}

	struct Candidate
	{
		size_t index;
		const char *host;
		uint16_t port;
	};

	Candidate candidates[3];
	size_t candidateCount = 0;

	for (size_t i = 0; i < 3; ++i)
	{
		ApiEndpointState &endpoint = apiEndpointStates[i];
		const char *host = endpoint.host;

		if (!appSettings.upload.enabled[i] || endpoint.dead || host == nullptr || std::strlen(host) == 0)
		{
			continue;
		}

		uint16_t port = getUploadPort(i);
		if (port == 0)
		{
			port = DEFAULT_API_PORT;
		}

		candidates[candidateCount].index = i;
		candidates[candidateCount].host = host;
		candidates[candidateCount].port = port;
		++candidateCount;
	}

	if (candidateCount == 0)
	{
		return false;
	}

	size_t choice = (candidateCount == 1) ? 0 : static_cast<size_t>(random(candidateCount));

	indexOut = candidates[choice].index;
	hostOut = candidates[choice].host;
	portOut = candidates[choice].port;
	return true;
}

bool network_hasAnyWiFiCredentials()
{
	if (enterpriseWiFiConfigured())
		return true;
	for (size_t idx = 0; idx < kMaxWifiCredentials; ++idx)
	{
		const char *ssid_c = appSettings.wifi[idx].ssid;
		if (ssid_c != nullptr && std::strlen(ssid_c) > 0)
		{
			return true;
		}
	}
	return false;
}

void network_prepare()
{
	ensureUploadResources();
	apiEndpointsInitialized = false;

	// Record device startup time for grace period (only set once, on first call)
	static bool startupTimeSet = false;
	if (!startupTimeSet)
	{
		deviceStartupMs = millis();
		g_cloudPathBootMs = deviceStartupMs;
		startupTimeSet = true;
	}

	WiFi.disconnect(true, true);
	const String &hostname = getLocalHostname();
	if (!WiFi.setHostname(hostname.c_str()))
	{
		logWarnf("[WiFi] Failed to set DHCP hostname to %s", hostname.c_str());
	}

	ensureEventQueue();

	wifiEverConnected = false;
	wifiDisconnectLogged = false;
}

void network_begin()
{
	network_prepare();
	connectToWiFi();
}

static bool connectToWiFiInternal(bool forceReconnect);
static bool startRecoveryAP();

void network_loop()
{
	static unsigned long lastHeartbeatMs = 0;
	static unsigned long firstConnectedInElseMs = 0;

	// Process deferred WiFi events (moved from event handler to avoid stack overflow)
	if (deferredWiFiEvent.gotIp)
	{
		deferredWiFiEvent.gotIp = false;
		g_cloudPathConsecutiveFailures = 0;
		g_cloudPathFullRebootDue = false;
		const char *ipStr = deferredWiFiEvent.ipAddress;
		maintainMdnsResponder();
		logEventf("[WiFi] 📶 WiFi connected, IP: %s, Gateway: %s, Subnet: %s, DNS1: %s\n",
				  ipStr,
				  WiFi.gatewayIP().toString().c_str(),
				  WiFi.subnetMask().toString().c_str(),
				  WiFi.dnsIP().toString().c_str());

		{
			const String gwStr = WiFi.gatewayIP().toString();
			const String snStr = WiFi.subnetMask().toString();
			const String dnsStr = WiFi.dnsIP().toString();
			String summary = "[WiFi] 📶 WiFi connected, IP: ";
			summary += ipStr;
			summary += ", Gateway: ";
			summary += gwStr;
			summary += ", Subnet: ";
			summary += snStr;
			summary += ", DNS1: ";
			summary += dnsStr;
			wifiEmitStaTerminalSimple("wifi_connected", summary);
		}

		// Send online event with reset reason metadata
		{
			StaticJsonDocument<256> onlineDoc;
			onlineDoc["message"] = "Device started";
			onlineDoc["ip"] = ipStr;
			onlineDoc["resetReason"] = system_getResetReasonString();
			String eventMessage;
			serializeJson(onlineDoc, eventMessage);
			sendEvent("online", eventMessage);
		}

		// Best-effort CDN sync for system files (SPA + notification sounds).
		system_assets_syncFromCdnBestEffort();
	}

	if (deferredWiFiEvent.lostIp)
	{
		deferredWiFiEvent.lostIp = false;
		stopMdnsResponder();
		logEventf("[WiFi] ✗ Lost IP address\n");
		wifiEmitStaTerminalSimple("wifi_lost_ip", "[WiFi] ✗ Lost IP address");
	}

	if (deferredWiFiEvent.disconnected)
	{
		deferredWiFiEvent.disconnected = false;
		stopMdnsResponder();
		int reasonCode = deferredWiFiEvent.disconnectReason;

		// Provide a human-readable description for the disconnect reason
		const char *reasonDesc = nullptr;
		switch (reasonCode)
		{
		case 1:
			reasonDesc = "General Network Error";
			break;
		case 2:
			reasonDesc = "Authentication Expired";
			break;
		case 3:
			reasonDesc = "Graceful Dissconnect";
			break;
		case 4:
			reasonDesc = "Session Expired";
			break;
		case 5:
			reasonDesc = "Router is full";
			break;
		case 6:
			reasonDesc = "Not logged in";
			break;
		case 7:
			reasonDesc = "WiFi Link Lost";
			break;
		case 8:
			reasonDesc = "Left the network";
			break;
		case 9:
			reasonDesc = "Router rejected request";
			break;
		case 10:
			reasonDesc = "Power Requirement mismatch";
			break;
		case 11:
			reasonDesc = "Router channel mismatch";
			break;
		case 12:
			reasonDesc = "Information mismatch";
			break;
		case 13:
			reasonDesc = "Security data corrupted";
			break;
		case 14:
			reasonDesc = "Wrong Password or weak signal";
			break;
		case 15:
			reasonDesc = "Group Key Update Timeout";
			break;
		case 16:
			reasonDesc = "IE In 4Way Differs";
			break;
		case 17:
			reasonDesc = "Group Cipher Invalid";
			break;
		case 18:
			reasonDesc = "Pairwise Cipher Invalid";
			break;
		case 19:
			reasonDesc = "AKMP Invalid";
			break;
		case 20:
			reasonDesc = "Unsupported RSN IE Version";
			break;
		case 23:
			reasonDesc = "IEEE 802.1X Auth Failed";
			break;
		case 24:
			reasonDesc = "Cipher Suite Rejected";
			break;
		case 201:
			reasonDesc = "Lost Connection. Out of range";
			break;
		case 202:
			reasonDesc = "Router Out of Range";
			break;
		case 203:
			reasonDesc = "Authentication failed";
			break;
		case 204:
			reasonDesc = "Failed to link";
			break;
		case 205:
			reasonDesc = "Connection too lsow";
			break;
		default:
			reasonDesc = "Unknown reason";
			break;
		}

		logWarnf("[WiFi] Disconnected from WiFi, reason code: %d (%s)\n", reasonCode, reasonDesc);
		logErrorf("[WiFi] ✗ Disconnected from WiFi (reason code: %d - %s)\n", reasonCode, reasonDesc);

		{
			String summary = "[WiFi] Disconnected from WiFi, reason code: ";
			summary += String(reasonCode);
			summary += " (";
			summary += reasonDesc;
			summary += ")";
			wifiEmitStaTerminalSimple("wifi_disconnected", summary);
		}
	}

	// Web server is now handled in its own dedicated task (webServerTask)
	// No need to call boondock_server_loop() here anymore

	if (boondock_server_isAPModeActive())
	{
		stopMdnsResponder();
		firstConnectedInElseMs = 0;
		return;
	}

	if (!network_hasAnyWiFiCredentials())
	{
		logInfof("[Network] No WiFi credentials - starting Access Point mode");
		boondock_server_startAPMode();
		return;
	}

	// Enhanced WiFi auto-recovery with exponential backoff
	static unsigned long lastWiFiReconnectAttemptMs = 0;
	static uint32_t wifiReconnectAttemptCount = 0;
	constexpr uint32_t kRecoveryAPFailureCount = 3;
	constexpr unsigned long kMinWiFiReconnectIntervalMs = 5000;	  // Minimum 5 seconds between attempts
	constexpr unsigned long kMaxWiFiReconnectIntervalMs = 300000; // Max 5 minutes between attempts
	constexpr uint32_t kMaxWiFiReconnectAttempts = 20;			  // Max attempts before giving up for a while

	if (!WiFi.isConnected())
	{
		firstConnectedInElseMs = 0; // Reset so next connect we wait before first heartbeat
		if (wifiEverConnected && !wifiDisconnectLogged)
		{
			logEventf("[WiFi] ✗ Connection lost, attempting reconnect\n");
			wifiDisconnectLogged = true;
		}

		// Enhanced auto-recovery with exponential backoff
		const unsigned long now = millis();
		unsigned long reconnectInterval = kMinWiFiReconnectIntervalMs;

		// Calculate exponential backoff
		if (wifiReconnectAttemptCount > 0)
		{
			reconnectInterval = kMinWiFiReconnectIntervalMs * (1UL << (wifiReconnectAttemptCount < 6 ? wifiReconnectAttemptCount : 6));
			if (reconnectInterval > kMaxWiFiReconnectIntervalMs)
			{
				reconnectInterval = kMaxWiFiReconnectIntervalMs;
			}
		}

		// Attempt reconnect if enough time has passed
		if (lastWiFiReconnectAttemptMs == 0 || (now - lastWiFiReconnectAttemptMs) >= reconnectInterval)
		{
			if (wifiReconnectAttemptCount < kMaxWiFiReconnectAttempts)
			{
				logDebugf("[WiFi] Reconnection attempt %u/%u (backoff: %lums)",
						  wifiReconnectAttemptCount + 1, kMaxWiFiReconnectAttempts, reconnectInterval);
				lastWiFiReconnectAttemptMs = now;
				if (connectToWiFiInternal(false))
				{
					++wifiReconnectAttemptCount;
					logDebugf("[WiFi] Reconnection attempt completed (status: %d)", WiFi.status());
					if (wifiReconnectAttemptCount >= kRecoveryAPFailureCount && startRecoveryAP())
					{
						wifiReconnectAttemptCount = 0;
						lastWiFiReconnectAttemptMs = 0;
					}
				}
			}
			else
			{
				// Too many attempts, wait longer before retrying
				if ((now - lastWiFiReconnectAttemptMs) >= kMaxWiFiReconnectIntervalMs * 2)
				{
					logDebugf("[WiFi] Resetting reconnection counter after extended wait");
					// Reset attempt count after extended wait
					wifiReconnectAttemptCount = 0;
					lastWiFiReconnectAttemptMs = 0;
				}
			}
		}
	}
	else
	{
		maintainMdnsResponder();

		// WiFi is connected - reset reconnect attempt counter
		if (wifiReconnectAttemptCount > 0)
		{
			wifiReconnectAttemptCount = 0;
			lastWiFiReconnectAttemptMs = 0;
		}

		// Queue a heartbeat once per minute while connected. NetworkTask sends it between transfers.
		unsigned long now = millis();
		if (firstConnectedInElseMs == 0)
		{
			firstConnectedInElseMs = now;
		}
		constexpr unsigned long kHeartbeatIntervalMs = 60000;
		constexpr unsigned long kHeartbeatDelayAfterConnectMs = 3000;
		bool intervalElapsed = (lastHeartbeatMs == 0 || (now - lastHeartbeatMs >= kHeartbeatIntervalMs));
		bool pastConnectDelay = (now - firstConnectedInElseMs >= kHeartbeatDelayAfterConnectMs);
		if (intervalElapsed && pastConnectDelay)
		{
			RecordingStats sessionStats = recorder_getSessionStats();
			SystemHealthMetrics metrics = health_getHealthMetrics();
			DynamicJsonDocument heartbeatDoc(512);
			heartbeatDoc["message"] = "Ping";
			JsonObject health = heartbeatDoc.createNestedObject("health");
			health["tm"] = getFormattedTimeWithTimezone();
			health["rc"] = sessionStats.recordingCount;
			health["uc"] = sessionStats.uploadedCount;
			health["pq"] = system_getUploadQueueSize();
			health["td"] = static_cast<int>(sessionStats.totalDurationMs / 1000);
			health["am"] = metrics.apiMinResponseTimeMs;
			health["ax"] = metrics.apiMaxResponseTimeMs;
			health["aa"] = metrics.apiAverageResponseTimeMs;
			health["si"] = getSessionId();
			String heartbeatJson;
			serializeJson(heartbeatDoc, heartbeatJson);
			sendEvent("ping", heartbeatJson);
			lastHeartbeatMs = now;
		}
	}
}

// Run recovery on the same task as audio and event sends so it cannot tear down
// the station while that task still owns a socket.
void network_serviceCloudPath()
{
	if (!WiFi.isConnected() || boondock_server_isAPModeActive() || cloudPathMonitoringPaused())
	{
		return;
	}

	const unsigned long now = millis();
	if (cloudPathMaybeRecover(now))
	{
		return;
	}
	const unsigned long lastSuccess = g_cloudPathLastSuccessMs;
	const unsigned long lastActivity = lastSuccess != 0 ? lastSuccess : g_cloudPathBootMs.load();
	if (lastActivity != 0 && now - lastActivity >= CLOUD_PATH_IDLE_NO_SUCCESS_MS &&
		(g_cloudPathLastIdleProbeMs == 0 || now - g_cloudPathLastIdleProbeMs >= CLOUD_PATH_PROBE_INTERVAL_MS))
	{
		cloudPathTryIdleProbe();
		g_cloudPathLastIdleProbeMs = now;
	}
	cloudPathUpdateFullRebootDue(millis());
}

bool isWiFiConnected()
{
	return WiFi.isConnected();
}

// Connectivity verification removed - simplified for reliability

static char g_lastUploadFailureReason[64] = {0};

static void setUploadFailureReason(const char *r)
{
	if (r == nullptr || *r == '\0')
	{
		g_lastUploadFailureReason[0] = '\0';
		return;
	}
	strncpy(g_lastUploadFailureReason, r, sizeof(g_lastUploadFailureReason) - 1);
	g_lastUploadFailureReason[sizeof(g_lastUploadFailureReason) - 1] = '\0';
}

const char *network_getLastUploadFailureReason()
{
	return g_lastUploadFailureReason;
}

bool network_canUploadAudio()
{
	size_t indices[kApiEndpointCount];
	size_t count = 0;
	getHealthyEndpointIndices(indices, kApiEndpointCount, count, false);
	for (size_t i = 0; i < count; ++i)
	{
		const size_t idx = indices[i];
		if (!apiEndpointStates[idx].dead && !network_isCircuitBreakerOpen(idx))
		{
			return true;
		}
	}
	return false;
}

struct SocketWriteDeadline
{
	bool budgetExpired = false;
	bool progressTimedOut = false;
};

// Bound time inside each send as well as the total request. Arduino's write()
// has its own retry loop, so another retry around it cannot honor these limits.
static bool writeAudioUploadBuffer(int fd, const void *data, size_t length,
								   unsigned long startMs, unsigned long budgetMs, SocketWriteDeadline &deadline)
{
	const auto *bytes = static_cast<const uint8_t *>(data);
	unsigned long lastProgressMs = millis();
	size_t offset = 0;
	int sendError = 0;
	while (offset < length)
	{
		esp_task_wdt_reset();
		const unsigned long now = millis();
		const bool budgetExpired = now - startMs >= budgetMs;
		const bool progressTimedOut = now - lastProgressMs >= UPLOAD_WRITE_STALL_TIMEOUT_MS;
		if (budgetExpired || progressTimedOut)
		{
			deadline.budgetExpired = budgetExpired;
			deadline.progressTimedOut = progressTimedOut;
			int socketError = 0;
			socklen_t errorLength = sizeof(socketError);
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorLength) < 0)
			{
				socketError = -1;
			}
			logLocalWarnf("[Network] TCP send deadline reason=%s slice_bytes=%zu/%zu stall_ms=%lu elapsed_ms=%lu "
					 "budget_ms=%lu last_send_errno=%d socket_error=%d",
					 progressTimedOut ? "no_progress" : "send_budget",
					 offset, length, now - lastProgressMs, now - startMs, budgetMs, sendError, socketError);
			return false;
		}

		const ssize_t written = lwip_send(fd, bytes + offset, length - offset, MSG_DONTWAIT);
		if (written > 0)
		{
			offset += static_cast<size_t>(written);
			lastProgressMs = millis();
			sendError = 0;
			continue;
		}

		sendError = written == 0 ? EPIPE : errno;
		if (sendError != EAGAIN && sendError != EWOULDBLOCK && sendError != ENOBUFS &&
			sendError != ENOMEM && sendError != EINTR)
		{
			logLocalWarnf("[Network] TCP send failed errno=%d slice_bytes=%zu/%zu", sendError, offset, length);
			return false;
		}
		const unsigned long retryStartMs = millis();
		if (sendError == EAGAIN || sendError == EWOULDBLOCK)
		{
			// Wake on send readiness. Recheck after a short interval so an ACK
			// that frees less than lwIP's select low-water mark can still help.
			fd_set writable;
			FD_ZERO(&writable);
			FD_SET(fd, &writable);
			timeval wait = {0, 5000};
			if (select(fd + 1, nullptr, &writable, nullptr, &wait) < 0 || millis() == retryStartMs)
			{
				delay(1);
			}
		}
		else
		{
			delay(20);
		}
	}
	return true;
}

// Hard-drop a stalled upload socket. Never write more bytes (closing boundary, etc.)
// after a timeout — print/write/stop can block past the 30s task WDT.
static void dropUploadClient(WiFiClient *client)
{
	if (client == nullptr)
	{
		return;
	}
	esp_task_wdt_reset();
	client->stop();
	esp_task_wdt_reset();
}

// Retry the same file offset before giving up on the HTTP request. Never
// hold the SD bus while waiting between attempts or sending over TCP.
static const char *readAudioUploadChunk(sd_bus::SdFile &file, const char *path, size_t offset,
									   uint8_t *buffer, size_t chunkSize, unsigned long bodyStartMs,
									   unsigned long sendBudgetMs, size_t &bytesRead)
{
	const unsigned long startMs = millis();
	const unsigned long elapsedMs = startMs - bodyStartMs;
	if (elapsedMs >= sendBudgetMs)
		return "upload_send_budget_exhausted";

	const unsigned long readBudgetMs = std::min(SD_BUS_LOCK_TIMEOUT_MS, sendBudgetMs - elapsedMs);
	constexpr unsigned int kReadAttempts = 3;
	sd_bus::ReadResult result{sd_bus::ReadStatus::LockTimeout, 0, 0};
	unsigned int attempts = 0;
	while (attempts < kReadAttempts)
	{
		const unsigned long readElapsedMs = millis() - startMs;
		if (readElapsedMs >= readBudgetMs)
			break;

		result = file.readAt(offset, buffer, chunkSize, readBudgetMs - readElapsedMs,
							 attempts == 0 ? nullptr : path);
		++attempts;
		if (result.status == sd_bus::ReadStatus::Ok)
		{
			bytesRead = result.bytes;
			return nullptr;
		}
		if (result.status == sd_bus::ReadStatus::InvalidFile || result.status == sd_bus::ReadStatus::LockTimeout)
			break;
		if (attempts < kReadAttempts)
			delay(20);
	}

	const char *detail = "no_data";
	switch (result.status)
	{
		case sd_bus::ReadStatus::LockTimeout: detail = "bus_lock_timeout"; break;
		case sd_bus::ReadStatus::InvalidFile: detail = "invalid_file"; break;
		case sd_bus::ReadStatus::OpenFailed: detail = "reopen_failed"; break;
		case sd_bus::ReadStatus::SeekFailed: detail = "seek_failed"; break;
		default: break;
	}
	logLocalWarnf("[Upload] SD read stopped reason=%s offset=%zu requested=%zu attempts=%u elapsed_ms=%lu errno=%d",
				  detail, offset, chunkSize, attempts, millis() - startMs, result.errorNumber);
	if (result.status == sd_bus::ReadStatus::LockTimeout)
		return "sd_bus_timeout";

	storage_recordReadError();
	return "sd_read_failed";
}

bool uploadAudioFile(const UploadRequest &request, bool sendTags)
{
	ensureUploadResources();
	g_lastUploadFailureReason[0] = '\0';

	if (!WiFi.isConnected())
	{
		setUploadFailureReason("wifi");
		// Don't send event here - WiFi is not connected, so event would fail anyway
		return false;
	}
	if (!hasApiAuthToken())
	{
		setUploadFailureReason("waiting_for_api_token");
		return false;
	}
	if (request.isPsramMode && request.psramData == nullptr)
	{
		setUploadFailureReason("no_psram_data");
		return false;
	}

	ensureApiEndpoints();

	if (uploadMutex != nullptr)
	{
		g_mutexMetrics.totalAttempts++;
		unsigned long mutexStartMs = millis();
		if (xSemaphoreTake(uploadMutex, pdMS_TO_TICKS(5000)) != pdTRUE)
		{
			g_mutexMetrics.timeoutCount++;
			g_mutexMetrics.lastTimeoutMs = millis();
			g_mutexMetrics.consecutiveTimeouts++;

			// Calculate timeout rate
			if (g_mutexMetrics.totalAttempts > 0)
			{
				g_mutexMetrics.timeoutRate = static_cast<float>(g_mutexMetrics.timeoutCount) /
											 static_cast<float>(g_mutexMetrics.totalAttempts);
			}

			// Alert if timeout rate > 10%
			if (g_mutexMetrics.timeoutRate > 0.10f && g_mutexMetrics.totalAttempts >= 10)
			{
				logErrorf("[Upload] Mutex timeout rate high: %.1f%% (%u/%u)\n",
						  g_mutexMetrics.timeoutRate * 100.0f,
						  static_cast<unsigned>(g_mutexMetrics.timeoutCount),
						  static_cast<unsigned>(g_mutexMetrics.totalAttempts));
			}

			// sendEvent("audio_upload_skipped", "{\"reason\":\"busy\"}");
			setUploadFailureReason("mutex_timeout");
			return false;
		}
		else
		{
			g_mutexMetrics.successCount++;
			g_mutexMetrics.consecutiveTimeouts = 0;

			// Calculate timeout rate
			if (g_mutexMetrics.totalAttempts > 0)
			{
				g_mutexMetrics.timeoutRate = static_cast<float>(g_mutexMetrics.timeoutCount) /
											 static_cast<float>(g_mutexMetrics.totalAttempts);
			}
		}
	}

	bool overallResult = false;
	const String sourcePath(request.path);
	size_t fileSize = request.fileSize;

	// PSRAM mode: data is already in memory, no file to open
	if (request.isPsramMode && request.psramData != nullptr)
	{
		fileSize = request.fileSize; // Use fileSize from request
	}
	else
	{
		// SD card mode: open file
		if (!isStorageModeSdCard())
		{
			setUploadFailureReason("sd_unavailable");
			if (uploadMutex != nullptr)
			{
				xSemaphoreGive(uploadMutex);
			}
			return false;
		}
		sd_bus::SdFile fileProbe = sd_bus::open(sourcePath, FILE_READ);
		if (!fileProbe)
		{
			storage_recordReadError();
			setUploadFailureReason("open_failed");
			if (uploadMutex != nullptr) xSemaphoreGive(uploadMutex);
			return false;
		}
		fileSize = fileProbe.size();
		fileProbe.close();
	}

	const String boundary = "----BoondockBoundary";
	const String lineBreak = "\r\n";

	const String &deviceId = getDeviceId();

	String uploadFileName = sourcePath.substring(sourcePath.lastIndexOf('/') + 1);
	if (uploadFileName.isEmpty())
	{
		uploadFileName = "audio.wav";
	}

	// A fallback retained across reboot has no recoverable UTC. Edge accepts
	// an absent timestamp, but rejects uptime strings as ISO 8601.
	const String isoTimestamp = isEpochValid(request.recordedAtEpoch)
		? formatIsoTimestamp(request.recordedAtEpoch, 0) : String();

	// convertToMp3 will be set per-endpoint in the loop below

	// These parts are common for all endpoints
	String macPart = "--" + boundary + lineBreak +
					 "Content-Disposition: form-data; name=\"mac_address\"" + lineBreak + lineBreak +
					 deviceId + lineBreak;

	String filenamePart = "--" + boundary + lineBreak +
						  "Content-Disposition: form-data; name=\"filename\"" + lineBreak + lineBreak +
						  uploadFileName + lineBreak;

	String timestampPart;
	if (!isoTimestamp.isEmpty())
	{
		timestampPart = "--" + boundary + lineBreak +
			"Content-Disposition: form-data; name=\"timestamp\"" + lineBreak + lineBreak +
			isoTimestamp + lineBreak;
	}

	String tagsPart;
	if (sendTags)
	{
		DynamicJsonDocument tagsDoc(1024);
		JsonObject recorderObject = tagsDoc.createNestedObject("recorder");
		recorderObject["id"] = deviceId;
		recorderObject["trigger"] = 1;
		if (std::strlen(request.endReason) > 0)
		{
			recorderObject["endReason"] = request.endReason;
		}
		recorderObject["duration"] = static_cast<uint32_t>(request.durationMs / 1000U);
		recorderObject["durationMs"] = request.durationMs;
		recorderObject["size"] = static_cast<uint32_t>(fileSize);
		recorderObject["dataBytes"] = static_cast<uint32_t>(request.sizeBytes);
		if (!isoTimestamp.isEmpty()) recorderObject["timestamp"] = isoTimestamp;
		recorderObject["path"] = uploadFileName;
		if (request.peakDb > -120.0f)
		{
			recorderObject["decibel"] = request.peakDb;
		}

		JsonObject dockObject = tagsDoc.createNestedObject("dock");
		dockObject["id"] = deviceId;

		JsonObject userObject = tagsDoc.createNestedObject("user");
		userObject["name"] = deviceId;
		userObject["ip"] = WiFi.localIP().toString();

		String tagsJson;
		serializeJson(tagsDoc, tagsJson);

		tagsPart = "--" + boundary + lineBreak +
				   "Content-Disposition: form-data; name=\"tags\"" + lineBreak + lineBreak +
				   tagsJson + lineBreak;
	}

	String fileHeader = "--" + boundary + lineBreak +
						"Content-Disposition: form-data; name=\"audio_file\"; filename=\"" + uploadFileName + "\"" + lineBreak +
						"Content-Type: audio/wav" + lineBreak + lineBreak;

	String closing = lineBreak + "--" + boundary + "--" + lineBreak;

	const QueueHandle_t queue = eventQueue.load();
	UploadEventBatch eventBatch = prepareUploadEvents(queue);
	const String eventsHeader = eventBatch.bytes == 0 ? String() : "--" + boundary + lineBreak +
		"Content-Disposition: form-data; name=\"events\"" + lineBreak + lineBreak;

	// Limit total time for all endpoint attempts to prevent watchdog timeout
	const unsigned long uploadStartMs = millis();
	const unsigned long bodyTimeoutMs = uploadBodyTimeoutMs(fileSize);
	const unsigned long kMaxTotalUploadTimeMs =
		(bodyTimeoutMs + UPLOAD_RESPONSE_WAIT_MS > UPLOAD_TOTAL_TIMEOUT_MS)
			? bodyTimeoutMs + UPLOAD_RESPONSE_WAIT_MS : UPLOAD_TOTAL_TIMEOUT_MS;

	size_t order[kApiEndpointCount];
	size_t orderCount = 0;
	getHealthyEndpointIndices(order, kApiEndpointCount, orderCount);

	bool endpointAvailable = false;
	String lastAttemptError;
	for (size_t i = 0; i < orderCount; ++i)
	{
		size_t idx = order[i];
		// Check if we've exceeded maximum total time
		if ((millis() - uploadStartMs) >= kMaxTotalUploadTimeMs)
		{
			logWarnf("[Upload] Maximum upload time exceeded (%lums), aborting endpoint attempts\n", kMaxTotalUploadTimeMs);
			esp_task_wdt_reset();
			break;
		}

		// Feed watchdog periodically during endpoint loop
		esp_task_wdt_reset();

		ApiEndpointState &endpoint = apiEndpointStates[idx];
		if (!appSettings.upload.enabled[idx] || endpoint.dead || endpoint.host == nullptr || std::strlen(endpoint.host) == 0)
		{
			continue;
		}

		// Check circuit breaker
		if (network_isCircuitBreakerOpen(idx))
		{
			continue;
		}

		// Get per-endpoint settings
		uint16_t endpointPort = getUploadPort(idx);
		if (endpointPort == 0)
		{
			// Port must be specified - skip this endpoint
			continue;
		}

		if (!endpointAvailable)
		{
			++totalUploadAttempts;
			endpointAvailable = true;
		}
		const unsigned long attemptStartMs = millis();

		sd_bus::SdFile audioFile;
		if (!request.isPsramMode)
		{
			// SD card mode: open the selected file
			if (!isStorageModeSdCard())
			{
				break;
			}
			audioFile = sd_bus::open(sourcePath, FILE_READ);
			if (!audioFile)
			{
				// sendEvent("audio_upload_failed", "{\"reason\":\"file_open\",\"path\":\"" + sourcePath + "\"}");
				setUploadFailureReason("open_failed");
				break;
			}
		}

		WiFiClient *clientPtr = &g_networkSharedWiFiClient;
		clientPtr->stop();

		const bool attachEvents = eventBatch.bytes != 0 && !eventsHeader.isEmpty();
		const size_t eventPartBytes = attachEvents ? eventsHeader.length() + eventBatch.bytes + lineBreak.length() : 0;
		// Calculate content length for this endpoint
		const size_t contentLength = macPart.length() + filenamePart.length() +
				timestampPart.length() + (sendTags ? tagsPart.length() : 0) +
				eventPartBytes + fileHeader.length() + closing.length() + fileSize;

		bool attemptSuccess = true;
		bool localSdFailure = false;
		String attemptError;
		SocketWriteDeadline writeDeadline;
		size_t audioBytesWritten = 0;

		// Feed watchdog before connection attempt
		esp_task_wdt_reset();

		logDebugf("[Upload] File: %s, Size: %lu bytes, Duration: %lu ms\n",
				  sourcePath.c_str(), static_cast<unsigned long>(fileSize), static_cast<unsigned long>(request.durationMs));

		// Use single attempt with 3 second timeout to allow server time to accept connection
		// Multiple endpoints will be tried, so we don't need retries per endpoint
		const bool connected = connectWiFiClientWithRetry(*clientPtr, endpoint.host, endpointPort, "audio_upload", 1, 3000);
		if (!connected)
		{
			attemptSuccess = false;
			attemptError = "upload_server_unreachable";
		}
		else
		{
			String uploadUrl = String(DEFAULT_AUDIO_UPLOAD_PATH);
			String hostHeader = String(endpoint.host) + ":" + String(endpointPort);

			String requestLine = "POST " + uploadUrl + " HTTP/1.1";
			String headers = "Host: " + hostHeader + "\r\n";
			headers += "User-Agent: " + String(getUserAgentString()) + "\r\n";
			headers += getApiAuthorizationHeader();
			headers += "Accept: application/json\r\n";
			headers += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
			headers += "Content-Length: " + String(static_cast<unsigned long>(contentLength)) + "\r\n";
			headers += "Connection: close\r\n";

			// Stable across retries; the edge/API must deduplicate this key.
			headers += "Idempotency-Key: " + deviceId + ":" + uploadFileName + ":" + String(fileSize) + "\r\n";

			const unsigned long bodySendStartMs = millis();
			const unsigned long elapsedMs = bodySendStartMs - uploadStartMs;
			const unsigned long remainingMs = elapsedMs < kMaxTotalUploadTimeMs
				? kMaxTotalUploadTimeMs - elapsedMs : 0;
			const unsigned long sendBudgetMs = std::min(bodyTimeoutMs, remainingMs);
			const int uploadFd = clientPtr->fd();
			auto writePart = [&](const String &part) {
				return writeAudioUploadBuffer(uploadFd, part.c_str(), part.length(), bodySendStartMs, sendBudgetMs, writeDeadline);
			};

			const char *bodyFailReason = nullptr;
			if (!writePart(requestLine) ||
				!writeAudioUploadBuffer(uploadFd, "\r\n", 2, bodySendStartMs, sendBudgetMs, writeDeadline) ||
				!writePart(headers) ||
				!writeAudioUploadBuffer(uploadFd, "\r\n", 2, bodySendStartMs, sendBudgetMs, writeDeadline) ||
				!writePart(macPart) || !writePart(filenamePart) || (!timestampPart.isEmpty() && !writePart(timestampPart)) ||
				(sendTags && !writePart(tagsPart)) ||
				(attachEvents && (!writePart(eventsHeader) ||
					!writeAudioUploadBuffer(uploadFd, eventBatch.json.get(), eventBatch.bytes, bodySendStartMs, sendBudgetMs, writeDeadline) ||
					!writePart(lineBreak))) || !writePart(fileHeader))
			{
				bodyFailReason = "tcp_header_write_failed";
			}

			// Bound the burst handed to lwIP so Wi-Fi can service ACKs and other
			// traffic between groups of SD reads and socket writes.
			constexpr size_t kAudioBurstBytes = 2 * sizeof(uploadBuffer);
			constexpr unsigned long kAudioBurstIntervalMs = 20;
			size_t burstBytes = 0;
			unsigned long burstStartMs = millis();
			while (bodyFailReason == nullptr && audioBytesWritten < fileSize)
			{
				esp_task_wdt_reset();
				if (burstBytes == kAudioBurstBytes)
				{
					const unsigned long elapsed = millis() - burstStartMs;
					if (elapsed < kAudioBurstIntervalMs)
					{
						delay(kAudioBurstIntervalMs - elapsed);
					}
					burstStartMs = millis();
					burstBytes = 0;
				}
				const size_t chunkSize = std::min({fileSize - audioBytesWritten,
												  sizeof(uploadBuffer), kAudioBurstBytes - burstBytes});
				size_t bytesRead = chunkSize;
				if (request.isPsramMode)
				{
					std::memcpy(uploadBuffer, request.psramData + audioBytesWritten, chunkSize);
				}
				else
				{
					bodyFailReason = readAudioUploadChunk(audioFile, sourcePath.c_str(), audioBytesWritten, uploadBuffer,
														 chunkSize, bodySendStartMs, sendBudgetMs, bytesRead);
					if (bodyFailReason != nullptr)
					{
						localSdFailure = true;
						break;
					}
				}

				if (!writeAudioUploadBuffer(uploadFd, uploadBuffer, bytesRead, bodySendStartMs, sendBudgetMs, writeDeadline))
				{
					bodyFailReason = "tcp_write_failed";
					break;
				}
				audioBytesWritten += bytesRead;
				burstBytes += bytesRead;
			}

			if (bodyFailReason == nullptr && !writePart(closing))
			{
				bodyFailReason = "tcp_trailer_write_failed";
			}

			if (bodyFailReason != nullptr)
			{
				attemptSuccess = false;
				const bool sendBudgetOnly = writeDeadline.budgetExpired && !writeDeadline.progressTimedOut;
				const char *failure = sendBudgetOnly ? "upload_send_budget_exhausted" : bodyFailReason;
				attemptError = failure;
				if (!localSdFailure)
				{
					if (writeDeadline.progressTimedOut && g_cloudPathAudioStalls < kAudioStallsBeforeRecovery)
					{
						++g_cloudPathAudioStalls;
					}
					if (!sendBudgetOnly)
					{
						network_recordCloudPathConnectResult(false);
					}
				}
				logLocalWarnf("[Upload] Closing incomplete upload (%s) endpoint=%s:%u "
						 "full_chunks_bytes=%zu total_audio_bytes=%zu body_elapsed_ms=%lu wifi_status=%d",
						 failure, maskHostnameForLogging(endpoint.host), endpointPort,
						 audioBytesWritten, fileSize, millis() - bodySendStartMs, static_cast<int>(WiFi.status()));
			}
			else
			{
				if (attachEvents)
				{
					removeSentUploadEvents(queue, eventBatch);
					eventBatch = UploadEventBatch{};
				}

				unsigned long responseStartMs = millis();
				String response;
				uint32_t responseLoopCount = 0;
				unsigned long lastWatchdogFeedMs = millis();
				constexpr unsigned long kMaxResponseWaitMs = UPLOAD_RESPONSE_WAIT_MS;

				while ((millis() - responseStartMs) < kMaxResponseWaitMs &&
					   (millis() - uploadStartMs) < kMaxTotalUploadTimeMs)
				{
					unsigned long now = millis();
					if (++responseLoopCount >= 10 || (now - lastWatchdogFeedMs) >= 500)
					{
						esp_task_wdt_reset();
						responseLoopCount = 0;
						lastWatchdogFeedMs = now;
					}

					uint32_t readLoopCount = 0;
					while (clientPtr->available())
					{
						if (response.length() >= 10000)
						{
							attemptError = "response_too_large";
							break;
						}
						const int next = clientPtr->read();
						if (next < 0)
						{
							break;
						}
						if (!response.concat(static_cast<char>(next)))
						{
							attemptError = "response_no_memory";
							break;
						}

						if (++readLoopCount >= 1000)
						{
							esp_task_wdt_reset();
							readLoopCount = 0;
						}
					}

					if (!attemptError.isEmpty() || (!clientPtr->connected() && clientPtr->available() == 0))
					{
						break;
					}

					delay(10);
				}
				if (!attemptError.isEmpty())
				{
					attemptSuccess = false;
					logWarnf("[Upload] Response rejected endpoint=%s:%u reason=%s response_bytes=%u free_heap_bytes=%lu",
							 maskHostnameForLogging(endpoint.host), endpointPort, attemptError.c_str(),
							 response.length(), static_cast<unsigned long>(ESP.getFreeHeap()));
				}
				else if (response.isEmpty())
				{
					attemptSuccess = false;
					attemptError = "empty_response";
					logWarnf("[Upload] Empty response from %s:%u - file: %s (response %lums)\n", endpoint.host, endpointPort, 
						sourcePath.c_str(), millis() - attemptStartMs);
				}
				else
				{
					int statusCode = 0;
					int firstSpace = response.indexOf(' ');
					if (firstSpace >= 0)
					{
						int secondSpace = response.indexOf(' ', firstSpace + 1);
						if (secondSpace > firstSpace)
						{
							statusCode = response.substring(firstSpace + 1, secondSpace).toInt();
						}
					}

					const int bodyIndex = response.indexOf("\r\n\r\n");
					String body = bodyIndex >= 0 ? response.substring(bodyIndex + 4) : "";
					if (statusCode < 200 || statusCode >= 300)
					{
						attemptSuccess = false;
						attemptError = statusCode == 0 ? "invalid_status" : String("http_") + statusCode;
						logErrorf("[Upload] HTTP error from %s:%u - Status: %d\n", endpoint.host, endpointPort, statusCode);
					}
					else
					{
						String analysis = analyzeServerResponse(body);
						if (analysis != "OK")
						{
							attemptSuccess = false;
							attemptError = analysis;
							logErrorf("[Upload] Server response error from %s:%u - %s\n", endpoint.host, endpointPort, analysis.c_str());
						}
					}
					// Do not sync the device clock from the upload response: body.timestamp
					// is often recording/upload metadata, not reliable server wall clock.
				}
			}
		}

		const unsigned long responseTimeMs = millis() - attemptStartMs;
		dropUploadClient(clientPtr);
		if (!request.isPsramMode)
		{
			audioFile.close();
		}

		// The same local file feeds every endpoint. Let the queue retry it
		// without charging this failure to any server or circuit breaker.
		if (localSdFailure)
		{
			setUploadFailureReason(attemptError.c_str());
			if (uploadMutex != nullptr)
				xSemaphoreGive(uploadMutex);
			return false;
		}

		// Record endpoint request metrics
		network_recordEndpointRequest(idx, attemptSuccess, responseTimeMs);

		if (attemptSuccess)
		{
			g_cloudPathAudioStalls = 0;
			endpoint.failureCount = 0;
			// Reset dead flag on successful upload - connectivity restored
			if (endpoint.dead)
			{
				// Endpoint recovered via successful upload
				// Send recovery message in JSON format
				String message = "Endpoint recovered: ";
				message += (endpoint.host ? endpoint.host : "(null)");
				message += " (successful upload)";
				Serial.print("{\"ty\":\"info\",\"ms\":\"");
				// Escape JSON special characters
				for (size_t i = 0; i < message.length(); ++i)
				{
					char c = message.charAt(i);
					if (c == '"' || c == '\\')
					{
						Serial.print('\\');
					}
					Serial.print(c);
				}
				Serial.print("\",\"mc\":\"");
				Serial.print(getDeviceId());
				Serial.print("\",\"si\":\"");
				Serial.print(getSessionId());
				Serial.println("\"}");
				endpoint.dead = false;
				endpoint.markedDeadAtMs = 0;
			}
			// overallResult = true;

			// Build index record with upload metadata
			UploadIndexRecord indexRecord;
			indexRecord.durationMs = request.durationMs;
			indexRecord.peakDb = request.peakDb;
			indexRecord.sizeBytes = request.sizeBytes;
			indexRecord.fileSize = fileSize;
			strncpy(indexRecord.endReason, request.endReason, sizeof(indexRecord.endReason) - 1);
			strncpy(indexRecord.timestamp, isoTimestamp.c_str(), sizeof(indexRecord.timestamp) - 1);

			// Set upload completion time
			time_t uploadNow;
			time(&uploadNow);
			indexRecord.uploadedAtEpoch = uploadNow;
			String uploadedAtStr = formatIsoTimestamp(uploadNow, millis());
			strncpy(indexRecord.uploadedAtTimestamp, uploadedAtStr.c_str(), sizeof(indexRecord.uploadedAtTimestamp) - 1);

			/*
			// Mark entry as uploaded and append to index
			uploadQueue_markUploadedWithRecord(request.path, indexRecord);
			recorder_incrementUploadedCount();
			*/

			if (!request.isPsramMode && !uploadQueue_markUploadedWithRecord(request.path, indexRecord))
			{
				logWarnf("[Upload] Server OK but pending move failed (retry): %s\n", request.path);
				lastAttemptError = "pending_move_failed";
				break;
			}
			overallResult = true;
			recorder_incrementUploadedCount();

			// Track last upload time and increment upload count
			if (isEpochValid(request.recordedAtEpoch))
			{
				lastUploadEpoch = request.recordedAtEpoch;
			}
			else
			{
				// Fallback to current time if epoch is invalid
				time(&lastUploadEpoch);
			}
			totalUploadCount++;

			unsigned long uploadElapsedMs = millis() - attemptStartMs;
			if (uploadElapsedMs == 0)
			{
				uploadElapsedMs = 1;
			}
			double uploadSpeedX = 0.0;
			if (request.durationMs > 0)
			{
				uploadSpeedX = static_cast<double>(request.durationMs) / static_cast<double>(uploadElapsedMs);
			}
			logEventf("[Upload] ✅ Sent '%s' size=%lu bytes speed=%.2fx (elapsed %lums, response %lums)\n",
					  uploadFileName.c_str(),
					  static_cast<unsigned long>(fileSize),
					  uploadSpeedX,
					  static_cast<unsigned long>(uploadElapsedMs),
					  static_cast<unsigned long>(responseTimeMs));

			// Send upload success event
			DynamicJsonDocument uploadEventData(512);
			uploadEventData["message"] = "Audio file successfully uploaded";
			uploadEventData["filename"] = uploadFileName;
			uploadEventData["size_bytes"] = static_cast<unsigned long>(fileSize);
			uploadEventData["duration_ms"] = request.durationMs;
			uploadEventData["peak_db"] = request.peakDb;
			uploadEventData["speed_x"] = uploadSpeedX;
			String uploadEventMessage;
			serializeJson(uploadEventData, uploadEventMessage);
			// sendEvent("audio_upload_success", uploadEventMessage);

			// Print upload success event to terminal in JSON format
			StaticJsonDocument<512> terminalDoc;
			terminalDoc["tm"] = getFormattedTimeWithTimezone();
			terminalDoc["ty"] = "event";
			terminalDoc["ms"] = "[Upload] ✅ Audio file successfully uploaded";
			terminalDoc["ev"] = "audio_upload_success";
			terminalDoc["file"] = uploadFileName;
			terminalDoc["size"] = static_cast<unsigned long>(fileSize);
			terminalDoc["dur"] = request.durationMs;
			if (request.peakDb > -120.0f)
			{
				terminalDoc["db"] = request.peakDb;
			}
			terminalDoc["speed"] = uploadSpeedX;
			terminalDoc["elapsed"] = static_cast<unsigned long>(uploadElapsedMs);
			terminalDoc["mc"] = getDeviceId();
			terminalDoc["si"] = getSessionId();
			String terminalJson;
			serializeJson(terminalDoc, terminalJson);
			serialWriteJsonAtomic(terminalJson);

			break;
		}

		endpoint.failureCount++;

		// Update health score and check circuit breaker
		network_updateEndpointHealthScore(idx);

		bool markedDead = false;
		if (endpoint.failureCount >= kApiFailureThreshold)
		{
			endpoint.dead = true;
			endpoint.markedDeadAtMs = millis(); // Record when endpoint was marked dead
			markedDead = true;
			// Report dead endpoint using logger system
			logErrorf("[Upload] Endpoint marked DEAD: %s (failures=%u)\n",
					  endpoint.host ? endpoint.host : "(null)",
					  static_cast<unsigned>(endpoint.failureCount));
		}

		if (attemptError.isEmpty())
		{
			attemptError = "unknown";
		}
		lastAttemptError = attemptError;
		notifyApiFailure(endpoint.host, attemptError, endpoint.failureCount, markedDead);
		if (i + 1 < orderCount)
		{
			delayAfterEndpointFailure(idx);
		}
	}

	if (uploadMutex != nullptr)
	{
		xSemaphoreGive(uploadMutex);
	}

	if (!endpointAvailable)
	{
		setUploadFailureReason("no_eligible_endpoint");
		return false;
	}

	if (!overallResult)
	{
		if (lastAttemptError.length() > 0)
		{
			logErrorf("[Upload] Unable to upload audio recording '%s' (all endpoints failed: %s)\n", sourcePath.c_str(), lastAttemptError.c_str());
		}
		else
		{
			logErrorf("[Upload] Unable to upload audio recording '%s' (all endpoints failed)\n", sourcePath.c_str());
		}
	}

	if (overallResult)
	{
		setUploadFailureReason(nullptr);
	}
	else if (g_lastUploadFailureReason[0] == '\0')
	{
		if (lastAttemptError.length() > 0)
		{
			setUploadFailureReason(lastAttemptError.c_str());
		}
		else
		{
			setUploadFailureReason("all_endpoints_failed");
		}
	}

	return overallResult;
}

namespace {
constexpr uint32_t kLogDaySeconds = 86400;
constexpr uint32_t kLogDiscoveryDays = 30;
constexpr uint32_t kLogPollMs = 15000;
constexpr uint32_t kLogRetryMs = 300000;
constexpr size_t kLogMinDmaFree = 8192;
constexpr size_t kLogMinDmaBlock = 2048;
constexpr size_t kLogMinInternalFree = 32768;
constexpr const char *kLogCursorKey = "uploaded_day";
std::atomic<bool> g_logUploading{false};

struct LogUploadResult
{
    const char *reason = "no_endpoint";
    size_t size = 0;
    int status = 0;
};

// The uploader and the CLI share the existing upload mutex and static buffer.
struct LogUploadLock
{
    explicit LogUploadLock(bool automatic)
    {
        locked = uploadMutex != nullptr &&
                 xSemaphoreTake(uploadMutex, automatic ? 0 : pdMS_TO_TICKS(5000)) == pdTRUE;
        if (locked) g_logUploading.store(true);
    }
    ~LogUploadLock()
    {
        if (locked)
        {
            g_logUploading.store(false);
            xSemaphoreGive(uploadMutex);
        }
    }
    bool locked = false;
};

// Only the HTTP status line is needed. Do not accumulate the response body.
static int readLogHttpStatus(WiFiClient &client, unsigned long timeoutMs)
{
    const unsigned long start = millis();
    char line[64] = {};
    size_t used = 0;
    while (millis() - start < timeoutMs)
    {
        esp_task_wdt_reset();
        if (client.available())
        {
            const int next = client.read();
            if (next < 0) continue;
            if (next == '\n')
            {
                // Require an HTTP/1.x status and a complete three-digit code.
                if (used >= 12 && std::strncmp(line, "HTTP/1.", 7) == 0 &&
                    (line[7] == '0' || line[7] == '1') && line[8] == ' ' &&
                    line[9] >= '1' && line[9] <= '5' &&
                    line[10] >= '0' && line[10] <= '9' &&
                    line[11] >= '0' && line[11] <= '9' &&
                    (used == 12 || line[12] == ' ' || line[12] == '\r'))
                    return (line[9] - '0') * 100 + (line[10] - '0') * 10 + line[11] - '0';
                return 0;
            }
            if (used < sizeof(line) - 1) line[used++] = static_cast<char>(next);
        }
        else
        {
            if (!client.connected()) break;
            delay(10);
        }
    }
    return 0;
}

// A temporary target belongs to a single manual job, never to normal auth.
struct ManualLogTarget
{
    String host;
    uint16_t port = 0;
    String token;
};

// Bootstrap with a bounded HTTP/1.0 response (close-delimited, no chunking).
// Reuse uploadBuffer while holding uploadMutex; no second SD or DMA buffer.
static bool bootstrapLogTarget(ManualLogTarget &target, LogUploadResult &result)
{
    WiFiClient client;
    const char *stage = nullptr;
    result.reason = "log_auth_connect_failed";
    if (connectApiSocket(client, target.host.c_str(), target.port, 3000, stage) != 0)
        return false;
    const String body = String("{\"mac_address\":\"") + getDeviceId() +
        "\",\"event_type\":\"log_upload_requested\"}";
    const String request = "POST " + String(DEFAULT_EVENT_PATH) + " HTTP/1.0\r\nHost: " +
        target.host + ":" + String(static_cast<unsigned long>(target.port)) +
        "\r\nUser-Agent: " + String(getUserAgentString()) +
        "\r\nAccept: application/json\r\nContent-Type: application/json\r\nContent-Length: " +
        String(static_cast<unsigned long>(body.length())) + "\r\nConnection: close\r\n\r\n";
    const unsigned long start = millis();
    SocketWriteDeadline deadline;
    const int fd = client.fd();
    if (!writeAudioUploadBuffer(fd, request.c_str(), request.length(), start, 5000, deadline) ||
        !writeAudioUploadBuffer(fd, body.c_str(), body.length(), start, 5000, deadline))
    {
        result.reason = "log_auth_write_failed";
        dropUploadClient(&client);
        return false;
    }
    result.status = readLogHttpStatus(client, 5000);
    if (result.status < 200 || result.status >= 300)
    {
        result.reason = "log_auth_http_error";
        dropUploadClient(&client);
        return false;
    }
    size_t headerBytes = 0, lineBytes = 0, bodyBytes = 0;
    bool headersDone = false, closed = false, tooLarge = false;
    const unsigned long receiveStart = millis();
    while (millis() - receiveStart < 5000)
    {
        esp_task_wdt_reset();
        if (!client.available())
        {
            if (!client.connected()) { closed = true; break; }
            delay(10);
            continue;
        }
        const int ch = client.read();
        if (ch < 0) { delay(1); continue; }
        if (!headersDone)
        {
            if (++headerBytes > 2048) { tooLarge = true; break; }
            if (ch == '\n')
            {
                headersDone = lineBytes == 0;
                lineBytes = 0;
            }
            else if (ch != '\r') ++lineBytes;
            continue;
        }
        if (bodyBytes >= sizeof(uploadBuffer) - 1) { tooLarge = true; break; }
        uploadBuffer[bodyBytes++] = static_cast<uint8_t>(ch);
    }
    dropUploadClient(&client);
    if (tooLarge || !closed || !headersDone || !bodyBytes)
    {
        std::memset(uploadBuffer, 0, bodyBytes);
        result.reason = tooLarge ? "log_auth_response_too_large" : "log_auth_response_incomplete";
        return false;
    }
    uploadBuffer[bodyBytes] = 0;
    // Ignore every response field except the credential. In particular, do not
    // pass settings, clock, events or the token to the normal response handler.
    StaticJsonDocument<128> filter;
    filter["token"] = true;
    filter["new_token"] = true;
    StaticJsonDocument<192> doc;
    const auto error = deserializeJson(doc, reinterpret_cast<char *>(uploadBuffer), bodyBytes,
                                       DeserializationOption::Filter(filter));
    const char *token = doc["new_token"] | "";
    if (!*token) token = doc["token"] | "";
    const size_t length = std::strlen(token);
    bool valid = !error && length > 0 && length <= 512;
    for (size_t i = 0; valid && i < length; ++i)
    {
        const unsigned char ch = token[i];
        if (ch <= 32 || ch >= 127) valid = false;
    }
    if (valid) target.token = String(token);
    // ArduinoJson parsed in place; clear the shared response scratch bytes.
    std::memset(uploadBuffer, 0, bodyBytes + 1);
    if (!valid || target.token.length() != length)
    {
        target.token = String();
        result.reason = "log_auth_invalid_token";
        return false;
    }
    return true;
}

// Uses the same bounded SD reads and nonblocking TCP writes as the WAV uploader.
// An interrupted transfer never sends a final multipart boundary or records success.
static bool uploadLogFileImpl(const String &path, bool automatic, LogUploadResult &result,
                              ManualLogTarget *target = nullptr)
{
    ensureUploadResources();
    if (!WiFi.isConnected() || (!target && !hasApiAuthToken()))
    {
        result.reason = "offline_or_no_token";
        return false;
    }
    if (!target) ensureApiEndpoints();
    LogUploadLock lock(automatic);
    if (!lock.locked)
    {
        result.reason = "upload_busy";
        return false;
    }
    if (!isStorageModeSdCard())
    {
        result.reason = "sd_unavailable";
        return false;
    }
    if (automatic && (networkHandler_isUploadPaused() || uploadQueue_getPendingCount() || psramQueue_getPendingCount()))
    {
        result.reason = "audio_pending";
        return false;
    }

    // Open and snapshot the size once. The closed daily log is immutable; for
    // PUSHLOGS the current file can grow, but only the snapshot is transmitted.
    sd_bus::SdFile logFile;
    {
        sd_bus::Guard guard(automatic ? 50 : SD_BUS_LOCK_TIMEOUT_MS);
        if (!guard.locked())
        {
            result.reason = "sd_bus_timeout";
            return false;
        }
        logFile = sd_bus::open(path, FILE_READ);
        if (!logFile)
        {
            result.reason = "log_open_failed";
            return false;
        }
        result.size = logFile.size();
    }

    String apiFilename = path.substring(path.lastIndexOf('/') + 1);
    apiFilename.replace("-LOG.txt", ".LOG");
    apiFilename.replace("-LOG.TXT", ".LOG");
    apiFilename.replace(".txt", ".LOG");
    apiFilename.replace(".TXT", ".LOG");
    const String boundary = "----BoondockBoundary";
    const String lineBreak = "\r\n";
    const String &deviceId = getDeviceId();
    const String macPart = "--" + boundary + lineBreak +
        "Content-Disposition: form-data; name=\"mac_address\"" + lineBreak + lineBreak + deviceId + lineBreak;
    const String filenamePart = "--" + boundary + lineBreak +
        "Content-Disposition: form-data; name=\"filename\"" + lineBreak + lineBreak + apiFilename + lineBreak;
    const String fileHeader = "--" + boundary + lineBreak +
        "Content-Disposition: form-data; name=\"file\"; filename=\"" + apiFilename + "\"" + lineBreak +
        "Content-Type: text/plain" + lineBreak + lineBreak;
    const String closing = lineBreak + "--" + boundary + "--" + lineBreak;
    const size_t contentLength = macPart.length() + filenamePart.length() + fileHeader.length() + result.size + closing.length();
    const unsigned long start = millis();
    const unsigned long bodyBudget = uploadBodyTimeoutMs(contentLength);
    const unsigned long totalBudget = bodyBudget + 10000UL;
    size_t order[kApiEndpointCount];
    size_t count = 0;
    if (target) { order[0] = 0; count = 1; }
    else getHealthyEndpointIndices(order, kApiEndpointCount, count);
    bool success = false;
    for (size_t i = 0; i < count; ++i)
    {
        esp_task_wdt_reset();
        if (millis() - start >= totalBudget)
        {
            result.reason = "log_total_timeout";
            break;
        }
        const size_t idx = order[i];
        const char *host = target ? target->host.c_str() : apiEndpointStates[idx].host;
        const uint16_t port = target ? target->port : getUploadPort(idx);
        if (!host || !*host || !port) continue;
        if (!target && (!appSettings.upload.enabled[idx] || apiEndpointStates[idx].dead ||
                        network_isCircuitBreakerOpen(idx))) continue;
        if (automatic && (networkHandler_isUploadPaused() || uploadQueue_getPendingCount() || psramQueue_getPendingCount()))
        {
            result.reason = "audio_pending";
            break;
        }
        // Local client as before: manual PUSHLOGS may run outside NetworkTask,
        // which owns the shared event client. No parallel audio/log body buffer.
        if (target && !target->token.length() && !bootstrapLogTarget(*target, result)) break;
        // The bootstrap request is complete. Recheck priority before opening
        // another socket (new audio may have completed in the meantime).
        if (automatic && (networkHandler_isUploadPaused() || uploadQueue_getPendingCount() || psramQueue_getPendingCount()))
        {
            result.reason = "audio_pending";
            break;
        }
        WiFiClient client;
        result.status = 0;
        const char *stage = nullptr;
        // Explicit destinations must not change the normal cloud-path state.
        const bool connected = target ? connectApiSocket(client, host, port, 3000, stage) == 0 :
            connectWiFiClientWithRetry(client, host, port, "log_upload", 1, 3000);
        if (!connected)
        {
            result.reason = "log_connect_failed";
            dropUploadClient(&client);
            continue;
        }
        const unsigned long bodyStart = millis();
        const unsigned long used = bodyStart - start;
        const unsigned long budget = used < totalBudget ? std::min(bodyBudget, totalBudget - used) : 0;
        const int fd = client.fd();
        SocketWriteDeadline deadline;
        auto writePart = [&](const String &part) {
            return writeAudioUploadBuffer(fd, part.c_str(), part.length(), bodyStart, budget, deadline);
        };
        const String request = "POST " + String(DEFAULT_LOG_UPLOAD_PATH) + " HTTP/1.1\r\n";
        String headers = "Host: " + String(host) + ":" + String(port) + "\r\n";
        headers += "User-Agent: " + String(getUserAgentString()) + "\r\n";
        if (target)
        {
            headers += "Authorization: Bearer ";
            headers += target->token;
            headers += "\r\n";
        }
        else headers += getApiAuthorizationHeader();
        headers += "Accept: application/json\r\n";
        headers += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
        headers += "Content-Length: " + String(static_cast<unsigned long>(contentLength)) + "\r\n";
        headers += "Connection: close\r\n\r\n";
        const char *failure = nullptr;
        bool localSdFailure = false;
        if (!writePart(request) || !writePart(headers) || !writePart(macPart) ||
            !writePart(filenamePart) || !writePart(fileHeader)) failure = "log_header_write_failed";
        size_t sent = 0;
        size_t burstBytes = 0;
        unsigned long burstStart = millis();
        constexpr size_t kBurstBytes = 2 * sizeof(uploadBuffer);
        while (!failure && sent < result.size)
        {
            esp_task_wdt_reset();
            if (burstBytes == kBurstBytes)
            {
                const unsigned long elapsed = millis() - burstStart;
                if (elapsed < 20) delay(20 - elapsed);
                burstBytes = 0;
                burstStart = millis();
            }
            const size_t want = std::min({result.size - sent, sizeof(uploadBuffer), kBurstBytes - burstBytes});
            size_t got = 0;
            failure = readAudioUploadChunk(logFile, path.c_str(), sent, uploadBuffer, want, bodyStart, budget, got);
            if (failure || got == 0 || got > want)
            {
                if (!failure) failure = "log_short_read";
                localSdFailure = true;
                break;
            }
            if (!writeAudioUploadBuffer(fd, uploadBuffer, got, bodyStart, budget, deadline))
            {
                failure = "log_tcp_write_failed";
                break;
            }
            sent += got;
            burstBytes += got;
        }
        if (!failure && sent != result.size) failure = "log_incomplete_body";
        if (!failure && !writePart(closing)) failure = "log_trailer_write_failed";
        if (!failure)
        {
            const unsigned long elapsed = millis() - start;
            result.status = elapsed < totalBudget ? readLogHttpStatus(client, std::min(10000UL, totalBudget - elapsed)) : 0;
            if (result.status >= 200 && result.status < 300) success = true;
            else failure = result.status ? "log_http_error" : "log_response_timeout_or_invalid";
        }
        dropUploadClient(&client);
        if (success)
        {
            result.reason = "ok";
            break;
        }
        result.reason = failure ? failure : "log_upload_failed";
        // A log-specific HTTP failure must not disable otherwise working audio
        // endpoints. A local SD error cannot be cured by trying another server.
        if (localSdFailure) break;
    }
    logFile.close();
    return success;
}

static uint32_t dailyLogOffsetSeconds(const char *mac)
{
    const size_t len = std::strlen(mac);
    return len >= 4 ? static_cast<uint32_t>(std::strtoul(mac + len - 4, nullptr, 16) % 3600UL) : 0;
}

static bool dailyLogPath(uint32_t day, char *path, size_t capacity)
{
    const time_t epoch = static_cast<time_t>(static_cast<uint64_t>(day) * kLogDaySeconds);
    struct tm utc = {};
    if (!gmtime_r(&epoch, &utc)) return false;
    const int n = std::snprintf(path, capacity, "/logs/%04d/%02d/%04d-%02d-%02d-LOG.txt",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday);
    return n > 0 && static_cast<size_t>(n) < capacity;
}

static bool logUploadMemoryReady()
{
    return heap_caps_get_free_size(MALLOC_CAP_DMA) >= kLogMinDmaFree &&
           heap_caps_get_largest_free_block(MALLOC_CAP_DMA) >= kLogMinDmaBlock &&
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= kLogMinInternalFree;
}

static bool readLogCursor(uint32_t &day)
{
    Preferences prefs;
    if (!nvs_openNamespace(NvsNamespace::LOGS, false, prefs)) return false;
    const NvsResult rc = nvs_readUInt(prefs, kLogCursorKey, 0, day);
    nvs_closeNamespace(prefs);
    return rc == NvsResult::SUCCESS || rc == NvsResult::ERROR_KEY_NOT_FOUND;
}

static bool writeLogCursor(uint32_t day)
{
    Preferences prefs;
    if (!nvs_openNamespace(NvsNamespace::LOGS, false, prefs)) return false;
    const bool ok = nvs_writeUInt(prefs, kLogCursorKey, day) == NvsResult::SUCCESS;
    nvs_closeNamespace(prefs);
    return ok;
}

static void reportDailyLog(const char *path, bool ok, const LogUploadResult &result, unsigned long elapsed,
                           bool manual = false, int endpoint = -1)
{
    StaticJsonDocument<448> doc;
    doc["tm"] = getFormattedTimeWithTimezone();
    doc["ty"] = "event";
    doc["ev"] = ok ? "log_upload_success" : "log_upload_failed";
    doc["file"] = path;
    doc["size"] = result.size;
    doc["elapsed"] = elapsed;
    doc["http"] = result.status;
    doc["manual"] = manual;
    doc["endpoint"] = endpoint;
    doc["reason"] = result.reason;
    doc["mc"] = getDeviceId();
    doc["si"] = getSessionId();
    String json;
    serializeJson(doc, json);
    serialWriteJsonAtomic(json);
}
} // namespace

bool uploadLogFile(const String &logFilePath)
{
    LogUploadResult result;
    return uploadLogFileImpl(logFilePath, false, result);
}

bool network_isLogUploading()
{
    return g_logUploading.load();
}

namespace {
// One slot, no queue allocation. SerialTask publishes only a small descriptor;
// NetworkTask owns the descriptor and temporary credential until completion.
enum class ManualLogState : uint8_t { Idle, Writing, Ready };
std::atomic<ManualLogState> g_manualLogState{ManualLogState::Idle};
struct ManualLogJob
{
    uint32_t next = 0;
    uint32_t end = 0;
    uint32_t uploaded = 0;
    uint32_t checkedMonth = 0;
    int endpoint = -1;
    bool all = false;
};
ManualLogJob g_manualLogJob;
ManualLogTarget g_manualLogTarget;
constexpr uint32_t kEarliestLogDay = 18628; // 2021-01-01, earliest valid firmware clock

static uint32_t daysBeforeYear(uint32_t year)
{
    const uint32_t y = year - 1;
    return 365 * y + y / 4 - y / 100 + y / 400;
}

static uint32_t monthDays(uint32_t year, uint32_t month)
{
    constexpr uint8_t lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return lengths[month - 1] + (month == 2 && leap ? 1 : 0);
}

// Validate the date before calculating a UTC epoch day; no local timezone or
// mktime normalization of invalid dates (e.g. 2026-02-30).
static bool parseLogDate(const char *text, uint32_t &day)
{
    if (std::strlen(text) != 10 || text[4] != '-' || text[7] != '-') return false;
    for (size_t i = 0; i < 10; ++i)
        if (i != 4 && i != 7 && (text[i] < '0' || text[i] > '9')) return false;
    const uint32_t year = (text[0]-'0')*1000 + (text[1]-'0')*100 + (text[2]-'0')*10 + text[3]-'0';
    const uint32_t month = (text[5]-'0')*10 + text[6]-'0';
    const uint32_t date = (text[8]-'0')*10 + text[9]-'0';
    if (year < 2021 || month < 1 || month > 12 || date < 1 || date > monthDays(year, month)) return false;
    day = daysBeforeYear(year) - daysBeforeYear(1970) + date - 1;
    for (uint32_t m = 1; m < month; ++m) day += monthDays(year, m);
    return true;
}

static bool logArg(const char *&p, char *out, size_t capacity)
{
    while (*p == ' ' || *p == '\t') ++p;
    size_t n = 0;
    while (*p && *p != ' ' && *p != '\t')
    {
        if (n + 1 >= capacity) return false;
        char ch = *p++;
        out[n++] = ch >= 'A' && ch <= 'Z' ? ch + ('a'-'A') : ch;
    }
    out[n] = 0;
    return true;
}

static const char *parseManualLogArgs(const char *args, uint32_t today, ManualLogJob &job)
{
    char date[11], endpoint[2];
    if (!args || !logArg(args, date, sizeof(date)) || !logArg(args, endpoint, sizeof(endpoint)))
        return "usage: PUSHLOGS [today|yesterday|YYYY-MM-DD|all] [0-3]";
    while (*args == ' ' || *args == '\t') ++args;
    if (*args) return "usage: PUSHLOGS [today|yesterday|YYYY-MM-DD|all] [0-3]";
    if (date[0] >= '0' && date[0] <= '3' && !date[1] && !endpoint[0])
    {
        endpoint[0] = date[0]; endpoint[1] = 0; date[0] = 0;
    }
    if (endpoint[0])
    {
        if (endpoint[0] < '0' || endpoint[0] > '3') return "endpoint must be 0-3";
        job.endpoint = endpoint[0] - '0';
    }
    job.end = today;
    if (!date[0] || std::strcmp(date, "today") == 0) job.next = today;
    else if (std::strcmp(date, "yesterday") == 0) job.next = today - 1;
    else if (std::strcmp(date, "all") == 0) { job.next = kEarliestLogDay; job.all = true; }
    else if (!parseLogDate(date, job.next)) return "invalid UTC log date";
    if (job.next < kEarliestLogDay || job.next > today) return "log date out of range";
    if (!job.all) job.end = job.next;
    return nullptr;
}

static void finishManualLogJob(const char *reason)
{
    // Release the job-only token; never overwrite normal device auth or NVS.
    g_manualLogTarget = ManualLogTarget{};
    StaticJsonDocument<384> doc;
    doc["tm"] = getFormattedTimeWithTimezone();
    doc["ty"] = "event";
    doc["ev"] = reason ? "log_upload_job_failed" : "log_upload_job_complete";
    doc["reason"] = reason ? reason : "ok";
    doc["endpoint"] = g_manualLogJob.endpoint;
    doc["uploaded"] = g_manualLogJob.uploaded;
    doc["mc"] = getDeviceId();
    doc["si"] = getSessionId();
    String json;
    serializeJson(doc, json);
    serialWriteJsonAtomic(json);
    g_manualLogState.store(ManualLogState::Idle, std::memory_order_release);
}
} // namespace

const char *network_queueLogUpload(const char *args)
{
    const time_t now = time(nullptr);
    if (!timeKeeper().timeIsValid() || !isEpochValid(now)) return "time not synced";
    if (!isStorageModeSdCard()) return "SD card not available";
    ManualLogJob job;
    const char *error = parseManualLogArgs(args, static_cast<uint32_t>(now / kLogDaySeconds), job);
    if (error) return error;
    ManualLogState expected = ManualLogState::Idle;
    if (!g_manualLogState.compare_exchange_strong(expected, ManualLogState::Writing))
        return "a log upload job is already queued";
    g_manualLogJob = job;
    g_manualLogState.store(ManualLogState::Ready, std::memory_order_release);
    return nullptr;
}

// Return true while a manual job owns the log-upload slot. Audio/events are
// serviced before this function, and a busy queue or low memory defers work.
bool network_serviceManualLogs()
{
    const auto state = g_manualLogState.load(std::memory_order_acquire);
    if (state == ManualLogState::Idle) return false;
    if (state != ManualLogState::Ready) return true;
    static uint32_t lastCheck = 0;
    const uint32_t nowMs = millis();
    if (static_cast<uint32_t>(nowMs - lastCheck) < 500) return true;
    lastCheck = nowMs;
    auto &job = g_manualLogJob;
    if (!isWiFiConnected() || !isStorageModeSdCard() || !logUploadMemoryReady() ||
        networkHandler_isUploadPaused() || uploadQueue_getPendingCount() || psramQueue_getPendingCount()) return true;
    if (job.endpoint < 0)
    {
        if (!hasApiAuthToken() || !network_canUploadAudio()) return true;
        const QueueHandle_t queue = eventQueue.load();
        if (queue && uxQueueMessagesWaiting(queue)) return true;
    }
    const time_t now = time(nullptr);
    if (!timeKeeper().timeIsValid() || !isEpochValid(now)) return true;
    const uint32_t today = static_cast<uint32_t>(now / kLogDaySeconds);
    if (job.next > job.end) { finishManualLogJob(nullptr); return true; }
    if (job.next > today) return true; // clock was corrected backwards
    if (job.endpoint >= 0 && !g_manualLogTarget.host.length())
    {
        // Do not use fallback hosts, enabled flags or normal endpoint health.
        // Snapshot the configured destination for the entire manual job.
        const char *host = appSettings.upload.apiHosts[job.endpoint];
        const uint16_t port = getUploadPort(job.endpoint);
        if (!host || !*host || !port) { finishManualLogJob("log_endpoint_not_configured"); return true; }
        for (const char *p = host; *p; ++p)
            if (static_cast<unsigned char>(*p) <= 32 || static_cast<unsigned char>(*p) >= 127)
            { finishManualLogJob("log_endpoint_invalid_host"); return true; }
        g_manualLogTarget.host = String(host);
        if (!g_manualLogTarget.host.length()) { finishManualLogJob("log_endpoint_no_memory"); return true; }
        g_manualLogTarget.port = port;
    }
    char path[64];
    if (!dailyLogPath(job.next, path, sizeof(path))) { finishManualLogJob("log_invalid_path"); return true; }
    if (job.all)
    {
        // Probe each month at most once. Skip nonexistent months in one step,
        // then probe only one day per service call. No retained directory handle.
        const time_t epoch = static_cast<time_t>(static_cast<uint64_t>(job.next) * kLogDaySeconds);
        struct tm utc = {};
        if (!gmtime_r(&epoch, &utc)) { finishManualLogJob("log_invalid_date"); return true; }
        const uint32_t month = static_cast<uint32_t>(utc.tm_year + 1900) * 12 + utc.tm_mon;
        if (job.checkedMonth != month)
        {
            char directory[64];
            const int n = std::snprintf(directory, sizeof(directory), "/logs/%04d/%02d", utc.tm_year + 1900, utc.tm_mon + 1);
            if (n <= 0 || static_cast<size_t>(n) >= sizeof(directory))
            { finishManualLogJob("log_invalid_path"); return true; }
            const auto status = sd_bus::pathStatus(directory);
            if (status == sd_bus::PathStatus::Error) { finishManualLogJob("log_sd_path_error"); return true; }
            job.checkedMonth = month;
            if (status == sd_bus::PathStatus::Missing)
                job.next += monthDays(utc.tm_year + 1900, utc.tm_mon + 1) - utc.tm_mday + 1;
            return true;
        }
    }
    const auto status = sd_bus::pathStatus(path);
    if (status == sd_bus::PathStatus::Missing && job.all) { ++job.next; return true; }
    if (status != sd_bus::PathStatus::Present)
    {
        finishManualLogJob(status == sd_bus::PathStatus::Missing ? "log_not_found" : "log_sd_path_error");
        return true;
    }
    // For past dates ensure the logger has rotated before reading. Today's
    // explicit request retains the existing current-file snapshot semantics.
    if (job.next < today && !logger_prepareClosedLog(path)) return true;
    LogUploadResult result;
    const unsigned long start = millis();
    const bool ok = uploadLogFileImpl(String(path), true, result,
        job.endpoint >= 0 ? &g_manualLogTarget : nullptr);
    if (!ok && (std::strcmp(result.reason, "upload_busy") == 0 ||
                std::strcmp(result.reason, "audio_pending") == 0)) return true;
    reportDailyLog(path, ok, result, millis() - start, true, job.endpoint);
    if (!ok) { finishManualLogJob(result.reason); return true; }
    ++job.uploaded;
    ++job.next;
    if (job.next > job.end) finishManualLogJob(nullptr);
    return true;
}

// Called only by NetworkTask, after servicing audio and standalone events.
// No SD traversal or repeated NVS reads while waiting for the daily slot.
void network_serviceDailyLogs()
{
    static uint32_t lastCheck = 0;
    static uint32_t waitMs = 0;
    static bool loaded = false;
    static uint32_t cursor = 0;
    static uint32_t pendingCommit = 0;
    static const uint32_t slot = dailyLogOffsetSeconds(getDeviceId().c_str());
    const uint32_t nowMs = millis();
    if (waitMs && static_cast<uint32_t>(nowMs - lastCheck) < waitMs) return;
    lastCheck = nowMs;
    waitMs = kLogPollMs;
    if (!timeKeeper().timeIsValid()) return;
    const time_t now = time(nullptr);
    if (!isEpochValid(now)) return;
    const uint32_t today = static_cast<uint32_t>(now / kLogDaySeconds);
    if (today <= kLogDiscoveryDays + 1 || static_cast<uint32_t>(now % kLogDaySeconds) < slot) return;
    if (loaded && !pendingCommit && cursor >= today - 1) return;
    if (!isWiFiConnected() || !hasApiAuthToken() || !isStorageModeSdCard() ||
        networkHandler_isUploadPaused() || !network_canUploadAudio() ||
        uploadQueue_getPendingCount() || psramQueue_getPendingCount() || !logUploadMemoryReady()) return;
    const QueueHandle_t queue = eventQueue.load();
    if (queue && uxQueueMessagesWaiting(queue)) return;

    const uint32_t retryMs = kLogRetryMs + (slot % 60) * 1000;
    if (!loaded)
    {
        if (!readLogCursor(cursor))
        {
            waitMs = retryMs;
            return;
        }
        loaded = true;
        // Bounded first-install discovery: probe at most the previous 30 UTC
        // dates, one per service call. Subsequently keep the durable cursor.
        if (cursor == 0) pendingCommit = today - kLogDiscoveryDays - 1;
    }
    if (pendingCommit)
    {
        if (!writeLogCursor(pendingCommit))
        {
            waitMs = retryMs;
            return;
        }
        cursor = pendingCommit;
        pendingCommit = 0;
    }
    if (cursor >= today - 1) return;
    const uint32_t candidate = cursor + 1;
    char path[64];
    if (!dailyLogPath(candidate, path, sizeof(path)))
    {
        waitMs = retryMs;
        return;
    }
    const sd_bus::PathStatus status = sd_bus::pathStatus(path);
    if (status == sd_bus::PathStatus::Error)
    {
        waitMs = retryMs;
        return;
    }
    if (status == sd_bus::PathStatus::Present)
    {
        if (!logger_prepareClosedLog(path)) return;
        LogUploadResult result;
        const unsigned long start = millis();
        const bool ok = uploadLogFileImpl(String(path), true, result);
        lastCheck = millis();
        if (!ok && (std::strcmp(result.reason, "upload_busy") == 0 ||
                    std::strcmp(result.reason, "audio_pending") == 0)) return;
        reportDailyLog(path, ok, result, millis() - start);
        if (!ok)
        {
            waitMs = retryMs;
            return;
        }
    }
    // Advance only after a complete 2xx upload or a confirmed missing date.
    // Retain the in-RAM commit if NVS is temporarily unavailable; after reboot
    // a duplicate successful upload is safe on Edge (same deterministic path).
    pendingCommit = candidate;
    if (writeLogCursor(pendingCommit))
    {
        cursor = pendingCommit;
        pendingCommit = 0;
    }
    else
        waitMs = retryMs;
}

// Push full settings JSON to the API server using multipart/form-data:
// POST /api/v1/settings with fields:
//   mac_address = <deviceId>
//   settings    = <JSON string>
bool network_tryBeginSettingsSync()
{
	return uploadMutex != nullptr && xSemaphoreTake(uploadMutex, 0) == pdTRUE;
}

void network_endSettingsSync()
{
	xSemaphoreGive(uploadMutex);
}

bool network_pushSettingsToServer(const String &settingsJson)
{
	if (!WiFi.isConnected())
	{
		return false;
	}
	if (!hasApiAuthToken())
	{
		logDebugf("[Settings] Push on hold - waiting for event API token");
		return false;
	}

	const String &deviceId = getDeviceId();
	const String boundary = "----BoondockSettingsBoundary";
	const String lineBreak = "\r\n";

	// Build multipart parts
	String macPart = "--" + boundary + lineBreak +
					 "Content-Disposition: form-data; name=\"mac_address\"" + lineBreak + lineBreak +
					 deviceId + lineBreak;

	String settingsPart = "--" + boundary + lineBreak +
						  "Content-Disposition: form-data; name=\"settings\"" + lineBreak + lineBreak +
						  settingsJson + lineBreak;

	String closing = "--" + boundary + "--" + lineBreak;

	const size_t contentLength = macPart.length() +
								 settingsPart.length() +
								 closing.length();

	bool overallResult = false;

	size_t order[kApiEndpointCount];
	size_t orderCount = 0;
	getHealthyEndpointIndices(order, kApiEndpointCount, orderCount, false);
	for (size_t i = 0; i < orderCount; ++i)
	{
		const size_t idx = order[i];
		ApiEndpointState &endpoint = apiEndpointStates[idx];
		if (endpoint.dead)
			continue;
		const uint16_t endpointPort = getUploadPort(idx);

		WiFiClient client;
		const unsigned long attemptStartMs = millis();
		constexpr unsigned long kMaxApiOperationTimeMs = 5000; // 5 seconds max for connect + send + response

		// Log API endpoint attempt with settings info
		logDebugf("[Network] Attempting to push settings to API endpoint\n");
		logDebugf("[Network] Settings data length: %u bytes\n", static_cast<unsigned>(contentLength));

		// Check timeout before connection
		if ((millis() - attemptStartMs) >= kMaxApiOperationTimeMs)
		{
			logWarnf("[Settings] Timeout exceeded before connection, skipping endpoint %zu\n", idx);
			continue;
		}

		if (!connectWiFiClientWithRetry(client, endpoint.host, endpointPort, "settings_push", 1, 2000))
		{
			logDebugf("[Settings] Failed to connect to endpoint %zu for settings push", idx);
			delayAfterEndpointFailure(idx);
			continue;
		}

		logDebugf("[Settings] Connected to endpoint %zu for settings push", idx);

		String requestLine = "POST /api/v1/settings HTTP/1.1";
		String headers = "Host: " + String(endpoint.host) + ":" + String(endpointPort) + "\r\n";
		headers += "User-Agent: " + String(getUserAgentString()) + "\r\n";
		headers += getApiAuthorizationHeader();
		headers += "Accept: application/json\r\n";
		headers += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
		headers += "Content-Length: " + String(static_cast<unsigned long>(contentLength)) + "\r\n";
		headers += "Connection: close\r\n";

		client.print(requestLine + "\r\n");
		client.print(headers);
		client.print("\r\n");

		client.print(macPart);
		client.print(settingsPart);
		client.print(closing);

		// Check timeout before waiting for response
		unsigned long timeRemaining = kMaxApiOperationTimeMs - (millis() - attemptStartMs);
		if (timeRemaining <= 0)
		{
			logWarnf("[Settings] Timeout exceeded before response wait, aborting endpoint %zu\n", idx);
			client.stop();
			continue;
		}

		// Limit response wait to remaining time (max 2 seconds)
		constexpr unsigned long kMaxResponseWaitMs = 2000;
		unsigned long responseTimeoutMs = (timeRemaining < kMaxResponseWaitMs) ? timeRemaining : kMaxResponseWaitMs;

		// Read response
		unsigned long responseTimer = millis();
		String response;
		uint32_t watchdogFeedCounter = 0;
		while ((millis() - responseTimer) < responseTimeoutMs)
		{
			// Check overall timeout
			if ((millis() - attemptStartMs) >= kMaxApiOperationTimeMs)
			{
				logWarnf("[Settings] Overall timeout exceeded during response wait, aborting endpoint %zu\n", idx);
				break;
			}

			// Feed watchdog periodically during response wait (every 10 iterations = ~100ms)
			if (++watchdogFeedCounter >= 10)
			{
				esp_task_wdt_reset();
				watchdogFeedCounter = 0;
			}

			while (client.available())
			{
				char c = static_cast<char>(client.read());
				response += c;
				responseTimer = millis();
			}

			if (!client.connected() && client.available() == 0)
			{
				break;
			}

			delay(10);
		}

		client.stop();

		bool attemptSuccess = true;
		if (response.isEmpty())
		{
			attemptSuccess = false;
			continue;
		}

		// Parse HTTP status
		int statusCode = 0;
		int firstSpace = response.indexOf(' ');
		if (firstSpace >= 0)
		{
			int secondSpace = response.indexOf(' ', firstSpace + 1);
			if (secondSpace > firstSpace)
			{
				statusCode = response.substring(firstSpace + 1, secondSpace).toInt();
			}
		}

		if (statusCode >= 200 && statusCode < 300)
		{
			overallResult = true;
			unsigned long responseTimeMs = millis() - attemptStartMs;
			network_recordEndpointRequest(idx, true, responseTimeMs);
			network_updateEndpointHealthScore(idx);
			logDebugf("[Settings] Settings pushed successfully to endpoint %zu (response_time: %lums)",
					  idx, responseTimeMs);
			break;
		}
		else
		{
			attemptSuccess = false;
		}

		unsigned long responseTimeMs = millis() - attemptStartMs;
		network_recordEndpointRequest(idx, attemptSuccess, responseTimeMs);
		network_updateEndpointHealthScore(idx);
	}

	return overallResult;
}

// Fetch settings JSON from API server:
// GET /api/v1/settings/{mac_address}
// On success, outSettingsJson will contain the response body (JSON).
bool network_pullSettingsFromServer(String &outSettingsJson)
{
	outSettingsJson = String();

	// Check WiFi connection status - use both isConnected() and status() for more reliable detection
	if (!WiFi.isConnected() || WiFi.status() != WL_CONNECTED)
	{
		logDebugf("[Network] Skipping settings pull - WiFi not connected (isConnected: %d, status: %d)\n",
				  WiFi.isConnected(), WiFi.status());
		return false;
	}
	if (!hasApiAuthToken())
	{
		logDebugf("[Settings] Pull on hold - waiting for event API token");
		return false;
	}

	const String &deviceId = getDeviceId();

	size_t order[kApiEndpointCount];
	size_t orderCount = 0;
	getHealthyEndpointIndices(order, kApiEndpointCount, orderCount, false);
	for (size_t i = 0; i < orderCount; ++i)
	{
		const size_t idx = order[i];
		ApiEndpointState &endpoint = apiEndpointStates[idx];
		if (endpoint.dead)
			continue;
		const uint16_t endpointPort = getUploadPort(idx);

		WiFiClient client;
		const unsigned long attemptStartMs = millis();

		// Log API endpoint attempt with endpoint URL and device ID
		String endpointUrl = String("http://") + String(endpoint.host) + ":" + String(endpointPort) + "/api/v1/settings/" + deviceId;
		logDebugf("[Network] Pulling settings from API: %s\n", deviceId.c_str());

		// Small delay before connection to avoid rate limiting (space out requests)
		esp_task_wdt_reset();
		delay(100);

		// Check timeout before connection
		constexpr unsigned long kMaxApiOperationTimeMs = 5000; // 5 seconds max for connect + send + response
		if ((millis() - attemptStartMs) >= kMaxApiOperationTimeMs)
		{
			logWarnf("[Event] Timeout exceeded before connection, skipping endpoint %zu\n", idx);
			continue;
		}

		if (!connectWiFiClientWithRetry(client, endpoint.host, endpointPort, "settings_pull", 1, 2000))
		{
			logDebugf("[Settings] Failed to connect to endpoint %zu for settings pull", idx);
			delayAfterEndpointFailure(idx);
			continue;
		}

		logDebugf("[Settings] Connected to endpoint %zu for settings pull", idx);

		String requestPath = "/api/v1/settings/" + deviceId;
		String requestLine = "GET " + requestPath + " HTTP/1.1";
		String headers = "Host: " + String(endpoint.host) + ":" + String(endpointPort) + "\r\n";
		headers += "User-Agent: " + String(getUserAgentString()) + "\r\n";
		headers += getApiAuthorizationHeader();
		headers += "Accept: application/json\r\n";
		headers += "Connection: close\r\n";

		client.print(requestLine + "\r\n");
		client.print(headers);
		client.print("\r\n");

		// Check timeout before waiting for response
		unsigned long timeRemaining = kMaxApiOperationTimeMs - (millis() - attemptStartMs);
		if (timeRemaining <= 0)
		{
			logWarnf("[Settings] Timeout exceeded before response wait, aborting endpoint %zu\n", idx);
			client.stop();
			continue;
		}

		// Limit response wait to remaining time (max 2 seconds)
		constexpr unsigned long kMaxResponseWaitMs = 2000;
		unsigned long responseTimeoutMs = (timeRemaining < kMaxResponseWaitMs) ? timeRemaining : kMaxResponseWaitMs;

		unsigned long responseTimer = millis();
		String response;
		uint32_t watchdogFeedCounter = 0;
		while ((millis() - responseTimer) < responseTimeoutMs)
		{
			// Check overall timeout
			if ((millis() - attemptStartMs) >= kMaxApiOperationTimeMs)
			{
				logWarnf("[Settings] Overall timeout exceeded during response wait, aborting endpoint %zu\n", idx);
				break;
			}

			// Feed watchdog periodically during response wait (every 10 iterations = ~100ms)
			if (++watchdogFeedCounter >= 10)
			{
				esp_task_wdt_reset();
				watchdogFeedCounter = 0;
			}

			while (client.available())
			{
				char c = static_cast<char>(client.read());
				response += c;
				responseTimer = millis();
			}

			if (!client.connected() && client.available() == 0)
			{
				break;
			}

			delay(10);
		}

		client.stop();

		bool attemptSuccess = true;
		if (response.isEmpty())
		{
			attemptSuccess = false;
			continue;
		}

		// Parse HTTP status and body
		int statusCode = 0;
		int firstSpace = response.indexOf(' ');
		if (firstSpace >= 0)
		{
			int secondSpace = response.indexOf(' ', firstSpace + 1);
			if (secondSpace > firstSpace)
			{
				statusCode = response.substring(firstSpace + 1, secondSpace).toInt();
			}
		}

		int bodyIndex = response.indexOf("\r\n\r\n");
		String body = bodyIndex >= 0 ? response.substring(bodyIndex + 4) : "";

		if (statusCode >= 200 && statusCode < 300 && body.length() > 0)
		{
			outSettingsJson = body;
			unsigned long responseTimeMs = millis() - attemptStartMs;
			network_recordEndpointRequest(idx, true, responseTimeMs);
			network_updateEndpointHealthScore(idx);
			return true;
		}

		unsigned long responseTimeMs = millis() - attemptStartMs;
		network_recordEndpointRequest(idx, false, responseTimeMs);
		network_updateEndpointHealthScore(idx);
	}

	// Unable to fetch settings from any endpoint
	logWarnf("[Network] Unable to fetch settings from server (all endpoints failed)\n");
	return false;
}

void network_invalidateApiEndpoints()
{
	apiEndpointsInitialized = false;
}

// Periodic retry mechanism for dead endpoints
// Retries dead endpoints every 1 minute when WiFi is connected
void network_retryDeadEndpoints()
{
	if (!isWiFiConnected())
	{
		return; // Only retry when WiFi is connected
	}

	ensureApiEndpoints();

	constexpr unsigned long kDeadEndpointRetryIntervalMs = 60000; // 1 minute
	unsigned long now = millis();

	for (size_t i = 0; i < kApiEndpointCount; ++i)
	{
		ApiEndpointState &endpoint = apiEndpointStates[i];

		// Only retry enabled endpoints that are marked dead
		if (!appSettings.upload.enabled[i] || !endpoint.dead || endpoint.host == nullptr || std::strlen(endpoint.host) == 0)
		{
			continue;
		}

		// Check if enough time has passed since marking as dead
		if (endpoint.markedDeadAtMs == 0 || (now - endpoint.markedDeadAtMs) < kDeadEndpointRetryIntervalMs)
		{
			continue;
		}

		// Reset dead status to allow retry
		endpoint.dead = false;
		endpoint.failureCount = 0; // Reset failure count to give it a fresh chance
		endpoint.markedDeadAtMs = 0;
	}
}

bool network_areAllEndpointsDead()
{
	ensureApiEndpoints();

	size_t enabledCount = 0;
	size_t deadCount = 0;

	for (size_t i = 0; i < kApiEndpointCount; ++i)
	{
		ApiEndpointState &endpoint = apiEndpointStates[i];
		// Only count enabled endpoints with valid hosts
		if (appSettings.upload.enabled[i] && endpoint.host != nullptr && std::strlen(endpoint.host) > 0)
		{
			enabledCount++;
			if (endpoint.dead)
			{
				deadCount++;
			}
		}
	}

	// All endpoints are dead if we have enabled endpoints and all of them are dead
	// Note: Logging is handled by callers (e.g., main.cpp with rate limiting)
	return (enabledCount > 0 && deadCount == enabledCount);
}

namespace
{
SemaphoreHandle_t stationMutex()
{
	static const SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
	return mutex;
}

// An in-progress attempt owns the station. A second task must stay responsive
// while the owner walks the saved profiles, which can take several watchdog periods.
struct ConnectToWiFiMutexGuard
{
	SemaphoreHandle_t mux;
	bool took;

	explicit ConnectToWiFiMutexGuard(SemaphoreHandle_t mutex)
		: mux(mutex), took(xSemaphoreTake(mutex, 0) == pdTRUE)
	{
	}

	~ConnectToWiFiMutexGuard()
	{
		if (took)
			xSemaphoreGive(mux);
	}
};
} // namespace

static bool startRecoveryAP()
{
	const auto mutex = stationMutex();
	if (!mutex)
		return false;

	ConnectToWiFiMutexGuard lock(mutex);
	if (!lock.took || WiFi.isConnected())
		return false;

	if (!enterpriseWiFiStop())
	{
		logWarnf("[WiFi] Could not clear Enterprise state for the recovery Access Point");
		return false;
	}

	logWarnf("[WiFi] Saved networks unavailable; opening the WiFi recovery Access Point");
	return boondock_server_startAPMode(true);
}

static bool connectToWiFiInternal(bool forceReconnect)
{
	const auto connectMux = stationMutex();
	if (connectMux == nullptr)
	{
		logErrorf("[WiFi] connectToWiFi: mutex create failed");
		return false;
	}
	ConnectToWiFiMutexGuard lock(connectMux);
	if (!lock.took)
	{
		if (forceReconnect)
			logDebugf("[WiFi] Reconnect deferred while another connection attempt is active");
		return false;
	}

	if (boondock_server_isAPModeActive() || (!forceReconnect && WiFi.isConnected()))
	{
		return false;
	}

	const bool supervised = esp_task_wdt_status(nullptr) == ESP_OK;
	if (supervised)
		esp_task_wdt_reset();

	if (forceReconnect)
	{
		WiFi.disconnect();
		if (!enterpriseWiFiStop())
		{
			logErrorf("[WiFi] Could not clear Enterprise WiFi state before reconnecting");
			return true;
		}
		WiFi.disconnect(true, true);
		delay(500);
		WiFi.mode(WIFI_OFF);
		delay(500);
		WiFi.mode(WIFI_STA);
		delay(500);
	}

	// Ensure WiFi is in station mode only (not AP or mixed mode)
	// This prevents mixed mode when credentials are configured
	WiFi.mode(WIFI_STA);
	network_reinitializeWiFi();

	EnterpriseWiFiProfile enterprise;
	const bool hasEnterprise = enterpriseWiFiLoad(enterprise);
	if (!hasEnterprise && enterpriseWiFiConfigured())
		logWarnf("[WiFi] Could not load the saved Enterprise profile");

	const int firstProfile = hasEnterprise ? -1 : 0;
	for (int idx = firstProfile; idx < static_cast<int>(kMaxWifiCredentials); ++idx)
	{
		const bool useEnterprise = idx < 0;
		const String ssid = useEnterprise ? enterprise.ssid : String(appSettings.wifi[idx].ssid);
		if (!useEnterprise && hasEnterprise && ssid == enterprise.ssid)
			continue;  // Keep the configured Enterprise SSID on 802.1X.
		if (!enterpriseWiFiStop())
		{
			logErrorf("[WiFi] Could not clear Enterprise WiFi state");
			return true;
		}
		if (ssid.isEmpty())
			continue;

		const unsigned long timeoutMs = useEnterprise ? 20000UL : appSettings.wifi[idx].connectTimeoutMs;
		const char *ssid_c = ssid.c_str();
		if (supervised)
			esp_task_wdt_reset();

		// Apply WiFi TX power setting before connection attempt
		uint8_t esp32TxPower = mapWifiTxPowerLevel(appSettings.wifiTxPower);
		esp_wifi_set_max_tx_power(esp32TxPower);

		logDebugf("[WiFi] Attempting connection to SSID: %s (timeout: %lums)",
				  ssid_c, timeoutMs);

		if (useEnterprise)
		{
			if (const char *error = enterpriseWiFiStart(enterprise))
			{
				logWarnf("[WiFi] %s", error);
				continue;
			}
		}
		else
		{
			WiFi.begin(ssid_c, appSettings.wifi[idx].password);
		}

		const unsigned long start = millis();
		unsigned long lastWdtFeedMs = start;
		constexpr unsigned long kWdtFeedIntervalMs = 10000UL;
		const auto connectedToProfile = [&ssid]() {
			return WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid;
		};
		while (!connectedToProfile() && (millis() - start) < timeoutMs)
		{
			const unsigned long now = millis();
			if (supervised && (now - lastWdtFeedMs) >= kWdtFeedIntervalMs)
			{
				esp_task_wdt_reset();
				lastWdtFeedMs = now;
			}
			delay(500);
		}

		if (supervised)
			esp_task_wdt_reset();

		if (connectedToProfile())
		{
			logDebugf("[WiFi] Successfully connected to SSID: %s (took %lums)",
					  ssid_c, millis() - start);
			synchronizeClockWithNtp();
			// Reset dead endpoints when WiFi reconnects
			for (size_t i = 0; i < kApiEndpointCount; ++i)
			{
				if (apiEndpointStates[i].dead)
				{
					apiEndpointStates[i].dead = false;
					apiEndpointStates[i].failureCount = 0;
					apiEndpointStates[i].markedDeadAtMs = 0;
				}
			}
			// Small delay to allow network stack to stabilize after connection
			delay(100);

			// Network reconnect tracking is handled in main.cpp maintenance task
			// Connection success message is logged by WiFi event handler (ARDUINO_EVENT_WIFI_STA_GOT_IP)

			return true;
		}

		logDebugf("[WiFi] Connection to SSID: %s failed (status: %d, elapsed: %lums)",
				  ssid_c, WiFi.status(), millis() - start);

		if (useEnterprise)
		{
			WiFi.disconnect();
			if (!enterpriseWiFiStop())
			{
				logErrorf("[WiFi] Could not clear Enterprise WiFi after a failed connection");
				return true;
			}
		}
		WiFi.disconnect(true, true);
	}

	logErrorf("[WiFi] Connection failed - no credentials succeeded");
	return true;
}

void connectToWiFi()
{
	connectToWiFiInternal(false);
}

void network_reinitializeWiFi()
{
	// Arduino retains callbacks across WiFi mode changes.
	static const auto eventId = WiFi.onEvent(handleWiFiEvent);
	(void)eventId;
}

void network_reconnectWiFi()
{
	if (boondock_server_isAPModeActive())
		return;

	if (networkHandler_isUploading())
	{
		logWarnf("[Network] WiFi reconnect deferred (upload in progress)\n");
		return;
	}

	if (!connectToWiFiInternal(true))
		return;

	if (esp_task_wdt_status(nullptr) == ESP_OK)
		esp_task_wdt_reset();

	// Wait a bit for connection to stabilize
	delay(1000);

	// Check connection status
	if (isWiFiConnected())
	{
		// Reset dead endpoints when WiFi reconnects
		network_invalidateApiEndpoints();
	}
	else
	{
		logWarnf("[Network] WiFi reconnection failed");
	}
}

#if EVENT_DEBUG_LOGS
// Event debug output goes straight to the terminal JSON path so it is not gated by log.serialInfo / serialEvent.
static void eventDebugPrintf(const char *format, ...)
{
	char buffer[256];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);

	StaticJsonDocument<384> terminalDoc;
	terminalDoc["tm"] = getFormattedTimeWithTimezone();
	terminalDoc["ty"] = "event";
	terminalDoc["ev"] = "event_debug";
	terminalDoc["ms"] = buffer;
	terminalDoc["mc"] = getDeviceId();
	terminalDoc["si"] = getSessionId();
	String terminalJson;
	serializeJson(terminalDoc, terminalJson);
	serialWriteJsonAtomic(terminalJson);
}
#define EVENT_DEBUG_LOGF(...) eventDebugPrintf(__VA_ARGS__)
#else
#define EVENT_DEBUG_LOGF(...) ((void)0)
#endif

// Queue event for async sending
void sendEvent(const String &type, const String &message, JsonObject *settings)
{
	const QueueHandle_t queue = ensureEventQueue();
	if (queue == nullptr)
	{
		return;
	}

	EventQueueEntry entry = {};
	xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
	if (uxQueueSpacesAvailable(queue) == 0 && xQueueReceive(queue, &entry, 0) == pdTRUE)
	{
#if defined(ECHO)
		g_eventDroppedQueueFull.fetch_add(1, std::memory_order_relaxed);
#endif
		entry = {};
	}
	xSemaphoreGive(eventQueueMutex);
	strncpy(entry.eventType, type.c_str(), sizeof(entry.eventType) - 1);
	entry.eventType[sizeof(entry.eventType) - 1] = '\0';

	strncpy(entry.eventMessage, message.c_str(), sizeof(entry.eventMessage) - 1);
	entry.eventMessage[sizeof(entry.eventMessage) - 1] = '\0';

	if (settings != nullptr)
	{
		String settingsStr;
		serializeJson(*settings, settingsStr);
		strncpy(entry.settingsJson, settingsStr.c_str(), sizeof(entry.settingsJson) - 1);
		entry.settingsJson[sizeof(entry.settingsJson) - 1] = '\0';
		entry.hasSettings = true;
	}
	else
	{
		entry.hasSettings = false;
		entry.settingsJson[0] = '\0';
	}

	xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
	entry.sequence = nextEventSequence++;
	const bool queued = xQueueSend(queue, &entry, 0) == pdTRUE;
	xSemaphoreGive(eventQueueMutex);
	if (!queued)
	{
#if defined(ECHO)
		g_eventDroppedQueueFull.fetch_add(1, std::memory_order_relaxed);
#endif
#if EVENT_DEBUG_LOGS
		EVENT_DEBUG_LOGF("[EventDebug] Queue full, dropped event: type=%s", entry.eventType);
#endif
	}
#if EVENT_DEBUG_LOGS
	else
	{
		EVENT_DEBUG_LOGF("[EventDebug] Queued event: type=%s (queued=%u)",
				 entry.eventType, static_cast<unsigned>(uxQueueMessagesWaiting(queue)));
	}
#endif
}

static void queueSettingsFromEventResponse(JsonObjectConst response)
{
	JsonVariantConst settings = response["settings"];
	if (settings.isNull())
		return;
	if (!settings.is<JsonObjectConst>())
	{
		return;
	}
	if (settings.as<JsonObjectConst>().size() == 0)
		return;
	if (measureJson(settings) > kMaxEventSettingsJsonBytes)
	{
		return;
	}
	String json;
	const size_t expectedLength = measureJson(settings);
	serializeJson(settings, json);
	if (json.length() == expectedLength)
		settings_queueEventUpdate(json);
}

static bool eventConnectionReady()
{
	const unsigned long connectedAt = wifiConnectedAtMs;
	return isWiFiConnected() &&
		   (connectedAt == 0 || millis() - connectedAt >= kEventSendDelayAfterWiFiConnectMs) &&
		   network_canUploadAudio();
}

// True means a complete HTTP request was written. An unsent event stays
// at the head for the next attempt or the next multipart audio upload.
static bool runEventSendForEntry(EventQueueEntry &entry)
{
	if (!eventConnectionReady()) return false;
#if EVENT_DEBUG_LOGS
	EVENT_DEBUG_LOGF("[EventDebug] Sending event: type=%s", entry.eventType);
#endif
	DynamicJsonDocument doc(2048);
	doc["event_type"] = entry.eventType;
	doc["mac_address"] = getDeviceId();
	DynamicJsonDocument messageDoc(1024);
	DeserializationError error = deserializeJson(messageDoc, entry.eventMessage);
	if (error == DeserializationError::Ok)
	{
		doc["event_data"] = messageDoc;
	}
	else
	{
		JsonObject eventData = doc.createNestedObject("event_data");
		eventData["message"] = entry.eventMessage;
	}
	if (entry.hasSettings && strlen(entry.settingsJson) > 0)
	{
		DynamicJsonDocument settingsDoc(1024);
		DeserializationError settingsError = deserializeJson(settingsDoc, entry.settingsJson);
		if (settingsError == DeserializationError::Ok)
		{
			doc["settings"] = settingsDoc;
		}
	}
	String jsonPayload;
	serializeJson(doc, jsonPayload);
	const unsigned long eventSendStartMs = millis();
	constexpr unsigned long kMaxEventSendTimeMs = 10000;
	bool written = false;
	bool sent = false;
	size_t eventOrder[kApiEndpointCount];
	size_t eventOrderCount = 0;
	getHealthyEndpointIndices(eventOrder, kApiEndpointCount, eventOrderCount);
	for (size_t ei = 0; ei < eventOrderCount && !written; ++ei)
	{
		size_t idx = eventOrder[ei];
		if ((millis() - eventSendStartMs) >= kMaxEventSendTimeMs)
		{
			esp_task_wdt_reset();
			break;
		}
		esp_task_wdt_reset();
		const ApiEndpointState &endpoint = apiEndpointStates[idx];
		if (!appSettings.upload.enabled[idx] || endpoint.dead || endpoint.host == nullptr || std::strlen(endpoint.host) == 0)
		{
			continue;
		}
		uint16_t endpointPort = getUploadPort(idx);
		if (endpointPort == 0)
		{
			continue;
		}

		WiFiClient &client = g_networkSharedWiFiClient;
		// Reuse shared object safely by closing prior connection first.
		client.stop();

		const unsigned long attemptStartMs = millis();
		constexpr unsigned long kMaxApiOperationTimeMs = 5000;
		logDebugf("[Network] Sending event to API endpoint: event_type=%s\n", entry.eventType);
		esp_task_wdt_reset();
		delay(100);
		if (!connectWiFiClientWithRetry(client, endpoint.host, endpointPort, "event", 1, 2000))
		{
			logDebugf("[Event] Failed to connect to endpoint %zu for event: %s",
					  idx, entry.eventType);
			delayAfterEndpointFailure(idx);
			continue;
		}
		logDebugf("[Event] Connected to endpoint %zu for event: %s",
				  idx, entry.eventType);
		String requestLine = "POST " + String(DEFAULT_EVENT_PATH) + " HTTP/1.1";
		String headers = "Host: " + String(endpoint.host) + ":" + String(endpointPort) + "\r\n";
		headers += "User-Agent: " + String(getUserAgentString()) + "\r\n";
		headers += getApiAuthorizationHeader();
		headers += "Accept: application/json\r\n";
		headers += "Content-Type: application/json\r\n";
		headers += "Content-Length: " + String(jsonPayload.length()) + "\r\n";
		headers += "Connection: close\r\n";
		if (client.print(requestLine + "\r\n") != requestLine.length() + 2 ||
			client.print(headers) != headers.length() || client.print("\r\n") != 2 ||
			client.print(jsonPayload) != jsonPayload.length())
		{
			client.stop();
			logLocalWarnf("[Event] Incomplete write for %s on endpoint %zu", entry.eventType, idx);
			continue;
		}
		written = true;
		const unsigned long elapsed = millis() - attemptStartMs;
		if (elapsed >= kMaxApiOperationTimeMs)
		{
			logLocalWarnf("[Event] Timeout exceeded before response wait, aborting endpoint %zu\n", idx);
			client.stop();
			continue;
		}
		const unsigned long timeRemaining = kMaxApiOperationTimeMs - elapsed;
		constexpr unsigned long kMaxResponseWaitMs = 2000;
		unsigned long responseTimeoutMs = (timeRemaining < kMaxResponseWaitMs) ? timeRemaining : kMaxResponseWaitMs;
		unsigned long responseTimer = millis();
		String response;
		uint32_t watchdogFeedCounter = 0;
		while ((millis() - responseTimer) < responseTimeoutMs)
		{
			if ((millis() - attemptStartMs) >= kMaxApiOperationTimeMs)
			{
				logWarnf("[Event] Overall timeout exceeded during response wait, aborting endpoint %zu\n", idx);
				break;
			}
			if (++watchdogFeedCounter >= 10)
			{
				esp_task_wdt_reset();
				watchdogFeedCounter = 0;
			}
			while (client.available())
			{
				char c = static_cast<char>(client.read());
				response += c;
				responseTimer = millis();
			}
			if (!client.connected() && client.available() == 0)
			{
				break;
			}
			delay(10);
		}
		client.stop();
		bool attemptSuccess = false;
		if (!response.isEmpty())
		{
			int statusCode = 0;
			int firstSpace = response.indexOf(' ');
			if (firstSpace >= 0)
			{
				int secondSpace = response.indexOf(' ', firstSpace + 1);
				if (secondSpace > firstSpace)
				{
					statusCode = response.substring(firstSpace + 1, secondSpace).toInt();
				}
			}
			int bodyIndex = response.indexOf("\r\n\r\n");
			String body = bodyIndex >= 0 ? response.substring(bodyIndex + 4) : "";
			body.trim();
			if (statusCode >= 200 && statusCode < 300)
			{
				if (!body.isEmpty())
				{
					DynamicJsonDocument responseDoc(8192);
					DeserializationError jsonError = deserializeJson(responseDoc, body);
					if (jsonError == DeserializationError::Ok)
					{
						const JsonObjectConst responseObj = responseDoc.as<JsonObjectConst>();
						const char *authToken = (responseObj["new_token"] | responseObj["token"]) | "";
						if (authToken[0] != '\0')
						{
							if (setApiAuthToken(authToken))
							{
								logLocalWarnf("[Event] API bearer token stored/refreshed");
							}
							else
							{
								logWarnf("[Event] API bearer token exceeds device limit; ignoring it");
							}
						}
						syncClockFromApiResponse(body);
						const char *message = responseDoc["message"] | "";
						bool hasSuccessMessage = (strstr(message, "Event received") != nullptr ||
												  strstr(message, "event received") != nullptr ||
												  strstr(message, "received") != nullptr);
						if (hasSuccessMessage)
						{
							queueSettingsFromEventResponse(responseDoc.as<JsonObjectConst>());
							attemptSuccess = true;
							sent = true;
							totalEventCount++;
							time(&lastEventEpoch);
							unsigned long responseTimeMs = millis() - attemptStartMs;
							network_recordEndpointRequest(idx, true, responseTimeMs);
							network_updateEndpointHealthScore(idx);
							logDebugf("[Network] Event confirmed by server: %s (status=%d, response_time=%lums)\n",
									  entry.eventType, statusCode, responseTimeMs);
							logDebugf("[Event] Event sent successfully: type=%s, endpoint=%zu, response_time=%lums",
									  entry.eventType, idx, responseTimeMs);
							break;
						}
						else
						{
							logWarnf("[Network] Event API returned status %d but unexpected message: %s\n",
									 statusCode, message);
						}
					}
					else
					{
						logWarnf("[Network] Event API returned status %d but invalid JSON: %s\n",
								 statusCode, jsonError.c_str());
					}
				}
				else
				{
					attemptSuccess = true;
					sent = true;
					totalEventCount++;
					time(&lastEventEpoch);
					unsigned long responseTimeMs = millis() - attemptStartMs;
					network_recordEndpointRequest(idx, true, responseTimeMs);
					network_updateEndpointHealthScore(idx);
					logWarnf("[Network] Event sent (status=%d, empty body, response_time=%lums)\n",
							  statusCode, responseTimeMs);
					break;
				}
			}
			else
			{
				logWarnf("[Network] Event API returned error status %d\n", statusCode);
			}
		}
		else
		{
			logWarnf("[Network] Event API returned empty response from %s:%u\n",
					 maskHostnameForLogging(endpoint.host), endpointPort);
		}
		if (!attemptSuccess)
		{
			unsigned long responseTimeMs = millis() - attemptStartMs;
			network_recordEndpointRequest(idx, false, responseTimeMs);
			network_updateEndpointHealthScore(idx);
		}
	}
	if (!sent && (deviceStartupMs == 0 || millis() - deviceStartupMs >= kEventSendFailureGracePeriodMs))
	{
		logLocalWarnf("[Event] %s: type=%s", written ? "Sent without confirmation" : "Request not sent", entry.eventType);
	}
#if EVENT_DEBUG_LOGS
	if (sent)
		EVENT_DEBUG_LOGF("[EventDebug] Sent event OK: type=%s (elapsed=%lums)",
						 entry.eventType, millis() - eventSendStartMs);
	else if (written)
		EVENT_DEBUG_LOGF("[EventDebug] Sent without confirmation: type=%s", entry.eventType);
#endif
	return written;
}

void network_drainEvents()
{
	const QueueHandle_t queue = eventQueue.load();
	if (queue == nullptr)
	{
		return;
	}
#if EVENT_DEBUG_LOGS
	size_t drainedCount = 0;
	const unsigned long drainStartMs = millis();
#endif
	// NetworkTask is the only consumer. Back off only the failed event.
	// An upload may remove it before the next standalone attempt.
	static uint32_t retryDelayMs = 0;
	static uint32_t failedAt = 0;
	static uint32_t failedSequence = 0;

	while (eventConnectionReady())
	{
		EventQueueEntry entry;
		xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
		const bool pending = xQueuePeek(queue, &entry, 0) == pdTRUE;
		xSemaphoreGive(eventQueueMutex);
		if (!pending) break;

		const uint32_t sequence = entry.sequence;
		if (sequence != failedSequence) retryDelayMs = 0;
		if (uint32_t(millis() - failedAt) < retryDelayMs) break;
		if (!runEventSendForEntry(entry))
		{
			retryDelayMs = retryDelayMs ? std::min<uint32_t>(retryDelayMs * 2, 30000) : 1000;
			failedSequence = sequence;
			failedAt = millis();
			EVENT_DEBUG_LOGF("[EventDebug] Unsent event: type=%s retry_ms=%lu", entry.eventType,
							 static_cast<unsigned long>(retryDelayMs));
			break;
		}
		retryDelayMs = 0;
		// A full queue can evict the original while the request is in flight.
		// Never consume its replacement. Reuse the large entry buffer.
		xSemaphoreTake(eventQueueMutex, portMAX_DELAY);
		if (xQueuePeek(queue, &entry, 0) == pdTRUE && entry.sequence == sequence)
			xQueueReceive(queue, &entry, 0);
		xSemaphoreGive(eventQueueMutex);
#if EVENT_DEBUG_LOGS
		++drainedCount;
#endif
		esp_task_wdt_reset();
		// A successful event can supply the token needed by a queued WAV.
		if (hasApiAuthToken() && (uploadQueue_getPendingCount() || psramQueue_getPendingCount())) break;
		vTaskDelay(pdMS_TO_TICKS(1));
	}
#if EVENT_DEBUG_LOGS
	if (drainedCount > 0)
	{
		EVENT_DEBUG_LOGF("[EventDebug] Drained %u event(s) in %lums (remaining=%u)",
				 static_cast<unsigned>(drainedCount),
				 millis() - drainStartMs,
				 static_cast<unsigned>(uxQueueMessagesWaiting(queue)));
	}
#endif
}

#if defined(ECHO)
void network_echoGetEventDropStats(unsigned long *droppedTooOld, unsigned long *droppedNoTime,
								   unsigned long *droppedQueueFull)
{
	if (droppedTooOld != nullptr)
	{
		*droppedTooOld = g_eventDroppedTooOld;
	}
	if (droppedNoTime != nullptr)
	{
		*droppedNoTime = g_eventDroppedNoTime;
	}
	if (droppedQueueFull != nullptr)
	{
		*droppedQueueFull = g_eventDroppedQueueFull.load(std::memory_order_relaxed);
	}
}

#endif

// Getter functions for upload and event statistics
time_t network_getLastUploadEpoch()
{
	return lastUploadEpoch;
}

unsigned long network_getTotalUploadCount()
{
	return totalUploadCount;
}

unsigned long network_getTotalUploadAttempts()
{
	return totalUploadAttempts;
}

float network_getOverallUploadSuccessRate()
{
	if (totalUploadAttempts == 0)
	{
		return -1.0f; // No attempts yet
	}
	return static_cast<float>(totalUploadCount) / static_cast<float>(totalUploadAttempts);
}

unsigned long network_getTotalEventCount()
{
	return totalEventCount;
}

time_t network_getLastEventEpoch()
{
	return lastEventEpoch;
}

// Network quality monitoring functions
void network_updateRssi()
{
	if (!WiFi.isConnected())
	{
		return;
	}

	int32_t rssi = WiFi.RSSI();
	unsigned long now = millis();

	if (g_networkQualityMetrics.rssiSampleCount == 0)
	{
		g_networkQualityMetrics.currentRssi = rssi;
		g_networkQualityMetrics.minRssi = rssi;
		g_networkQualityMetrics.maxRssi = rssi;
		g_networkQualityMetrics.averageRssi = static_cast<float>(rssi);
	}
	else
	{
		g_networkQualityMetrics.currentRssi = rssi;
		if (rssi < g_networkQualityMetrics.minRssi)
		{
			g_networkQualityMetrics.minRssi = rssi;
		}
		if (rssi > g_networkQualityMetrics.maxRssi)
		{
			g_networkQualityMetrics.maxRssi = rssi;
		}

		// Update running average
		float alpha = 0.1f; // Exponential moving average factor
		g_networkQualityMetrics.averageRssi =
			(1.0f - alpha) * g_networkQualityMetrics.averageRssi + alpha * static_cast<float>(rssi);
	}

	g_networkQualityMetrics.rssiSampleCount++;
	g_networkQualityMetrics.lastRssiUpdateMs = now;
}

void network_recordEndpointRequest(size_t endpointIndex, bool success, unsigned long responseTimeMs)
{
	if (endpointIndex >= kApiEndpointCount)
	{
		return;
	}

	EndpointHealthMetrics &metrics = g_endpointHealthMetrics[endpointIndex];
	metrics.totalRequests++;

	if (success)
	{
		metrics.successCount++;
		metrics.consecutiveFailures = 0;
		network_resetCircuitBreaker(endpointIndex);
		metrics.lastSuccessMs = millis();

		// Update response time statistics
		metrics.totalResponseTimeMs += responseTimeMs;
		if (metrics.totalRequests > 0)
		{
			metrics.averageResponseTimeMs = metrics.totalResponseTimeMs / metrics.successCount;
		}
		if (responseTimeMs < metrics.minResponseTimeMs)
		{
			metrics.minResponseTimeMs = responseTimeMs;
		}
		if (responseTimeMs > metrics.maxResponseTimeMs)
		{
			metrics.maxResponseTimeMs = responseTimeMs;
		}
	}
	else
	{
		metrics.failureCount++;
		if (metrics.consecutiveFailures < kCircuitBreakerFailureThreshold)
		{
			++metrics.consecutiveFailures;
		}
		metrics.lastFailureMs = millis();
		// Update network quality packet loss (not endpoint-specific)
		g_networkQualityMetrics.packetLossCount++;
	}

	g_networkQualityMetrics.totalPackets++;
	if (g_networkQualityMetrics.totalPackets > 0)
	{
		g_networkQualityMetrics.packetLossRate = static_cast<float>(g_networkQualityMetrics.packetLossCount) /
												 static_cast<float>(g_networkQualityMetrics.totalPackets);
	}

	// Update endpoint success rate
	if (metrics.totalRequests > 0)
	{
		metrics.successRate = static_cast<float>(metrics.successCount) /
							  static_cast<float>(metrics.totalRequests);
	}
}

void network_updateEndpointHealthScore(size_t endpointIndex)
{
	if (endpointIndex >= kApiEndpointCount)
	{
		return;
	}

	EndpointHealthMetrics &metrics = g_endpointHealthMetrics[endpointIndex];

	if (metrics.totalRequests == 0)
	{
		metrics.healthScore = 100.0f;
		return;
	}

	// Calculate health score based on multiple factors
	float successRate = static_cast<float>(metrics.successCount) /
						static_cast<float>(metrics.totalRequests);

	// Response time factor (penalize slow responses)
	float responseTimeFactor = 1.0f;
	if (metrics.averageResponseTimeMs > 5000) // > 5 seconds
	{
		responseTimeFactor = 0.5f;
	}
	else if (metrics.averageResponseTimeMs > 3000) // > 3 seconds
	{
		responseTimeFactor = 0.75f;
	}
	else if (metrics.averageResponseTimeMs > 1000) // > 1 second
	{
		responseTimeFactor = 0.9f;
	}

	// Packet loss factor (from network quality, not endpoint-specific)
	float packetLossFactor = 1.0f - g_networkQualityMetrics.packetLossRate;
	if (packetLossFactor < 0.0f)
	{
		packetLossFactor = 0.0f;
	}

	// Calculate composite health score
	metrics.healthScore = successRate * 100.0f * responseTimeFactor * packetLossFactor;

	// The historical score includes failures from other endpoints. Open the
	// breaker only after this endpoint has repeatedly failed.
	if (!metrics.circuitBreakerOpen && metrics.consecutiveFailures >= kCircuitBreakerFailureThreshold)
	{
		metrics.circuitBreakerOpen = true;
		metrics.circuitBreakerOpenMs = millis();
		logLocalWarnf("[Network] Circuit breaker opened for endpoint %s consecutive_failures=%lu health_score=%.1f",
				 maskHostnameForLogging(metrics.host),
				 static_cast<unsigned long>(metrics.consecutiveFailures), metrics.healthScore);
	}
}

bool network_isCircuitBreakerOpen(size_t endpointIndex)
{
	if (endpointIndex >= kApiEndpointCount)
	{
		return false;
	}

	EndpointHealthMetrics &metrics = g_endpointHealthMetrics[endpointIndex];

	// Auto-reset circuit breaker after timeout
	if (metrics.circuitBreakerOpen)
	{
		unsigned long now = millis();
		if ((now - metrics.circuitBreakerOpenMs) >= kCircuitBreakerResetTimeMs)
		{
			network_resetCircuitBreaker(endpointIndex);
			return false;
		}
	}

	return metrics.circuitBreakerOpen;
}

void network_resetCircuitBreaker(size_t endpointIndex)
{
	if (endpointIndex >= kApiEndpointCount)
	{
		return;
	}

	EndpointHealthMetrics &metrics = g_endpointHealthMetrics[endpointIndex];
	if (metrics.circuitBreakerOpen)
	{
		metrics.circuitBreakerOpen = false;
		metrics.circuitBreakerOpenMs = 0;
	}
}

uint32_t network_calculateAdaptiveBackoff(size_t endpointIndex, uint32_t baseBackoffMs)
{
	if (endpointIndex >= kApiEndpointCount)
	{
		return baseBackoffMs;
	}

	EndpointHealthMetrics &metrics = g_endpointHealthMetrics[endpointIndex];
	NetworkQualityMetrics &networkQuality = g_networkQualityMetrics;

	// Adjust backoff based on network quality (RSSI)
	float rssiFactor = 1.0f;
	if (networkQuality.averageRssi < -85) // Poor signal
	{
		rssiFactor = 2.0f; // Double backoff
	}
	else if (networkQuality.averageRssi < -75) // Fair signal
	{
		rssiFactor = 1.5f; // 1.5x backoff
	}

	// Adjust backoff based on endpoint health score
	float healthFactor = 1.0f;
	if (metrics.healthScore < 30.0f)
	{
		healthFactor = 3.0f; // Triple backoff for unhealthy endpoints
	}
	else if (metrics.healthScore < 50.0f)
	{
		healthFactor = 2.0f; // Double backoff
	}
	else if (metrics.healthScore < 70.0f)
	{
		healthFactor = 1.5f; // 1.5x backoff
	}

	uint32_t adaptiveBackoff = static_cast<uint32_t>(baseBackoffMs * rssiFactor * healthFactor);

	// Cap at reasonable maximum (60 seconds)
	constexpr uint32_t kMaxBackoffMs = 60000;
	if (adaptiveBackoff > kMaxBackoffMs)
	{
		adaptiveBackoff = kMaxBackoffMs;
	}

	return adaptiveBackoff;
}

// AP Mode Functions moved to boondock_server.cpp
