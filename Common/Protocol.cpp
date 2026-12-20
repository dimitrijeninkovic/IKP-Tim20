
#include "pch.h"
#include "Protocol.h"
#include <cstdlib>
#include <cstring>

static constexpr std::uint32_t HEADER_BODY_SIZE = 14;

static void Write32(unsigned char* dest, std::uint32_t value)
{
    std::uint32_t networkValue = htonl(value);
    std::memcpy(dest, &networkValue, sizeof(networkValue));
}

static std::uint32_t Read32(const unsigned char* source)
{
    std::uint32_t networkValue = 0;
    std::memcpy(&networkValue, source, sizeof(networkValue));
    return ntohl(networkValue);
}

// Type 10 is reserved. State notifications never carry a payload.
static bool ValidFrame(std::uint8_t type, std::int32_t serviceId,
    std::uint32_t requestId, std::uint32_t dataSize, std::uint8_t status)
{
    if (type >= 1 && type <= 9) return true;
    if (serviceId <= 0 || requestId != 0 || dataSize != 0) return false;
    return (type == static_cast<std::uint8_t>(MessageType::PEER_DOWN) && status == 7) ||
           (type == static_cast<std::uint8_t>(MessageType::PEER_UP) && status == 0);
}

static bool SendPart(SOCKET s, const void* data, int size,
    std::uint64_t deadline)
{
    return deadline == 0
        ? TcpSendAll(s, data, size)
        : TcpSendAllUntil(s, data, size, deadline);
}

static bool SendImpl(SOCKET s, const ProtocolMessage& message,
    std::uint64_t deadline)
{
    std::uint8_t type = static_cast<std::uint8_t>(message.type);

    if (!ValidFrame(type, message.serviceId, message.requestId, message.dataSize, message.status))
        return false;

    if (message.dataSize > MAX_PROTOCOL_DATA_SIZE)
        return false;

    if (message.dataSize > 0 && message.data == nullptr)
        return false;

    // 4 B duzina + 14 B zaglavlje poruke
    unsigned char header[18]{};

    Write32(header, HEADER_BODY_SIZE + message.dataSize);
    header[4] = type;
    Write32(header + 5,
        static_cast<std::uint32_t>(message.serviceId));
    Write32(header + 9, message.requestId);
    Write32(header + 13, message.dataSize);
    header[17] = message.status;

    if (!SendPart(s, header, sizeof(header), deadline))
        return false;

    if (message.dataSize > 0)
    {
        if (!SendPart(s, message.data,
            static_cast<int>(message.dataSize), deadline))
            return false;
    }

    return true;
}

bool ProtocolSend(SOCKET s, const ProtocolMessage& message)
{
    return SendImpl(s, message, 0);
}

bool ProtocolSendUntil(SOCKET s, const ProtocolMessage& message,
    std::uint64_t deadline)
{
    return deadline != 0 && SendImpl(s, message, deadline);
}

bool ProtocolRecv(SOCKET s, ProtocolMessage* message)
{
    return ProtocolRecvUntil(s, message, 0, 0);
}

bool ProtocolRecvUntil(SOCKET s, ProtocolMessage* message,
    std::uint64_t deadline, unsigned idleTimeoutMs)
{
    if (message == nullptr)
        return false;

    unsigned char header[18]{};

    if (!TcpRecvAll(s, header, sizeof(std::uint32_t), deadline, idleTimeoutMs))
        return false;

    std::uint32_t bodySize = Read32(header);

    if (bodySize < HEADER_BODY_SIZE ||
        bodySize > HEADER_BODY_SIZE + MAX_PROTOCOL_DATA_SIZE)
        return false;

    if (!TcpRecvAll(s, header + 4, HEADER_BODY_SIZE, deadline, idleTimeoutMs))
        return false;

    std::uint32_t dataSize = Read32(header + 13);
    std::uint8_t type = header[4];

    if (!ValidFrame(type, static_cast<std::int32_t>(Read32(header + 5)),
        Read32(header + 9), dataSize, header[17]))
        return false;

    if (dataSize > MAX_PROTOCOL_DATA_SIZE ||
        bodySize != HEADER_BODY_SIZE + dataSize)
        return false;

    ProtocolMessage received{};
    received.type = static_cast<MessageType>(type);
    received.serviceId =
        static_cast<std::int32_t>(Read32(header + 5));
    received.requestId = Read32(header + 9);
    received.dataSize = dataSize;
    received.status = header[17];

    if (dataSize > 0)
    {
        received.data = static_cast<unsigned char*>(
            std::malloc(dataSize)
            );

        if (received.data == nullptr)
            return false;

        if (!TcpRecvAll(s, received.data,
            static_cast<int>(dataSize), deadline, idleTimeoutMs))
        {
            std::free(received.data);
            return false;
        }
    }

    *message = received;
    return true;
}

void ProtocolFree(ProtocolMessage* message)
{
    if (message == nullptr)
        return;

    std::free(message->data);
    *message = {};
}
