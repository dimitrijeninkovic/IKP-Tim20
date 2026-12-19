#pragma once

#include <cstdint>

constexpr int MODE_SYNC = 1;
constexpr int MODE_ASYNC = 2;

enum ClientStatus
{
    CLIENT_OK = 0,
    CLIENT_OK_QUEUED = 1,
    CLIENT_ALREADY_REGISTERED = 2,
    CLIENT_INVALID_ARGUMENT = 3,
    CLIENT_MESSAGE_TOO_LARGE = 4,
    CLIENT_QUEUE_FULL = 5,
    CLIENT_TIMEOUT = 6,
    CLIENT_CONNECTION_LOST = 7,
    CLIENT_SERVICE_NOT_FOUND = 8,
    CLIENT_SERVICE_DISCONNECTED = 9,
    CLIENT_PROTOCOL_ERROR = 10,
    CLIENT_NOT_REGISTERED = 11,
    CLIENT_INTERNAL_ERROR = 12
};

using ReceiveCallback = void (*)(void*, int);

using AsyncResultCallback = void (*)(std::uint32_t, int);

void SetAsyncResultCallback(AsyncResultCallback callback);

bool ClientLibConnect(const char* ip, std::uint16_t port);

bool RegisterService(int serviceId);

void SetReceiveCallback(ReceiveCallback callback);

int SendData(int serviceId, void* data, int dataSize, int mode);

// Dijagnosticka varijanta: vraca ID prihvacenog ASYNC zahteva.
// Za SYNC ili neuspesan zahtev, requestId ostaje 0.
int SendDataTracked(int serviceId, void* data, int dataSize, int mode,
    std::uint32_t* requestId);

void ClientLibDisconnect();

// Dijagnosticki podaci asinhronog kruznog reda.
struct AsyncQueueMetrics
{
    bool enabled;

    std::uint32_t initialCapacity;
    std::uint32_t currentCapacity;
    std::uint32_t peakCapacity;

    std::uint32_t currentCount;
    std::uint32_t peakCount;

    std::uint64_t currentBytes;
    std::uint64_t peakBytes;

    std::uint32_t growCount;
    std::uint32_t shrinkCount;

    std::uint32_t eventCount;
    std::uint32_t droppedEvents;

    std::uint64_t elapsedMs;
};

struct AsyncQueueResizeEvent
{
    std::uint64_t timestampMs;

    std::uint32_t oldCapacity;
    std::uint32_t newCapacity;
    std::uint32_t count;

    std::uint64_t queuedBytes;

    int type;
};

void ResetAsyncQueueMetrics();
AsyncQueueMetrics GetAsyncQueueMetrics();

bool GetAsyncQueueResizeEvent(
    std::uint32_t index,
    AsyncQueueResizeEvent* event);
