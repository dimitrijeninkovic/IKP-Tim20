#pragma once

#include "ClientLib.h"
#include "../Common/Protocol.h"

using AsyncSendFunction = int (*)(
    const ProtocolMessage&, std::uint64_t, std::uint64_t);

bool AsyncStart(AsyncSendFunction sendFunction);

int AsyncEnqueue(
    int serviceId,
    std::uint32_t requestId,
    const void* data,
    std::uint32_t dataSize,
    std::uint64_t generation);

void AsyncSetPeerState(bool connected, std::uint64_t generation);

void AsyncHandleResponse(const ProtocolMessage& message);

void AsyncRequestStop();
void AsyncStopAndJoin();
void AsyncDestroy();