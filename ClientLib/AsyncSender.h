#pragma once

#include "ClientLib.h"
#include "../Common/Protocol.h"

using AsyncSendFunction = bool (*)(const ProtocolMessage&);

bool AsyncStart(AsyncSendFunction sendFunction);

int AsyncEnqueue(
    int serviceId,
    std::uint32_t requestId,
    const void* data,
    std::uint32_t dataSize);

void AsyncHandleResponse(const ProtocolMessage& message);

void AsyncRequestStop();
void AsyncStopAndJoin();
void AsyncDestroy();