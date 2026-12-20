
#pragma once

#include "TcpSocket.h"
#include <cstdint>

constexpr std::uint32_t MAX_PROTOCOL_DATA_SIZE = 65536;

enum class MessageType : std::uint8_t
{
    REGISTER = 1,
    DATA_SYNC = 2,
    DATA_ASYNC = 3,
    DELIVER = 4,
    ACK = 5,
    ERROR_RESPONSE = 6,
    HELLO = 7,
    HEARTBEAT = 8,
    UNREGISTER = 9,
    PEER_DOWN = 11,
    PEER_UP = 12
};

struct ProtocolMessage
{
    MessageType type = MessageType::REGISTER;
    std::int32_t serviceId = 0;
    std::uint32_t requestId = 0;
    std::uint32_t dataSize = 0;
    std::uint8_t status = 0;
    unsigned char* data = nullptr;
};

bool ProtocolSend(SOCKET s, const ProtocolMessage& message);
// Klijent: zahtevani su neblokirajuci soket i apsolutni rok.
bool ProtocolSendUntil(SOCKET s, const ProtocolMessage& message,
    std::uint64_t deadline);
bool ProtocolRecv(SOCKET s, ProtocolMessage* message);
// A single absolute deadline applies to the prefix, header and payload.
bool ProtocolRecvUntil(SOCKET s, ProtocolMessage* message,
    std::uint64_t deadline, unsigned idleTimeoutMs);
void ProtocolFree(ProtocolMessage* message);
