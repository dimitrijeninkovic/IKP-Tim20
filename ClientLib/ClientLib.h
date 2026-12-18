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

void ClientLibDisconnect();