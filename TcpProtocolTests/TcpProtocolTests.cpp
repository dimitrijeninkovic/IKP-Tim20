
#include <iostream>
#include <cstdint>
#include <cstring>
#include "../Common/Protocol.h"

#pragma comment(lib, "Ws2_32.lib")

struct ServerContext
{
    SOCKET listener = INVALID_SOCKET;
    bool success = false;
};

void SetSocketTimeout(SOCKET s)
{
    DWORD timeout = 5000;

    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&timeout),
        sizeof(timeout));

    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
        reinterpret_cast<const char*>(&timeout),
        sizeof(timeout));
}

bool ReceiveAndReply(SOCKET s, uint32_t id, uint32_t size)
{
    ProtocolMessage message{};

    if (!ProtocolRecv(s, &message))
        return false;

    bool valid =
        message.type == MessageType::DATA_SYNC &&
        message.serviceId == 5 &&
        message.requestId == id &&
        message.dataSize == size;

    if (valid)
    {
        for (uint32_t i = 0; i < size; i++)
        {
            if (message.data[i] !=
                static_cast<unsigned char>(i % 251))
            {
                valid = false;
                break;
            }
        }
    }

    ProtocolFree(&message);

    if (!valid)
        return false;

    ProtocolMessage ack{};
    ack.type = MessageType::ACK;
    ack.serviceId = 5;
    ack.requestId = id;

    return ProtocolSend(s, ack);
}

DWORD WINAPI ServerThread(LPVOID param)
{
    ServerContext* context =
        static_cast<ServerContext*>(param);

    SOCKET client = accept(
        context->listener, nullptr, nullptr);

    if (client == INVALID_SOCKET)
        return 1;

    SetSocketTimeout(client);

    context->success =
        ReceiveAndReply(client, 100, 4) &&
        ReceiveAndReply(client, 101, 65536) &&
        ReceiveAndReply(client, 102, 0);

    shutdown(client, SD_BOTH);
    closesocket(client);

    return context->success ? 0 : 1;
}

bool SendAndCheck(SOCKET s, uint32_t id, uint32_t size)
{
    unsigned char data[65536]{};

    for (uint32_t i = 0; i < size; i++)
        data[i] = static_cast<unsigned char>(i % 251);

    ProtocolMessage message{};
    message.type = MessageType::DATA_SYNC;
    message.serviceId = 5;
    message.requestId = id;
    message.dataSize = size;
    message.data = size > 0 ? data : nullptr;

    if (!ProtocolSend(s, message))
        return false;

    ProtocolMessage response{};

    if (!ProtocolRecv(s, &response))
        return false;

    bool valid =
        response.type == MessageType::ACK &&
        response.serviceId == 5 &&
        response.requestId == id;

    ProtocolFree(&response);

    return valid;
}

// Independent loopback connections keep malformed streams isolated.
struct LoopbackPair
{
    SOCKET sender = INVALID_SOCKET;
    SOCKET receiver = INVALID_SOCKET;

    LoopbackPair() = default;
    LoopbackPair(const LoopbackPair&) = delete;
    LoopbackPair& operator=(const LoopbackPair&) = delete;

    bool Open()
    {
        SOCKET listener = TcpListen(0);
        if (listener == INVALID_SOCKET)
            return false;

        sockaddr_in address{};
        int size = sizeof(address);
        if (getsockname(listener,
            reinterpret_cast<sockaddr*>(&address), &size) == 0)
        {
            sender = TcpConnect("127.0.0.1", ntohs(address.sin_port));
            if (sender != INVALID_SOCKET)
                receiver = accept(listener, nullptr, nullptr);
        }

        closesocket(listener);

        if (sender == INVALID_SOCKET || receiver == INVALID_SOCKET)
            return false;

        SetSocketTimeout(sender);
        SetSocketTimeout(receiver);
        return true;
    }

    ~LoopbackPair()
    {
        if (sender != INVALID_SOCKET)
            closesocket(sender);
        if (receiver != INVALID_SOCKET)
            closesocket(receiver);
    }
};

// Construct test input independently of the production encoder.
void PutWire32(unsigned char* out, uint32_t value)
{
    out[0] = static_cast<unsigned char>(value >> 24);
    out[1] = static_cast<unsigned char>(value >> 16);
    out[2] = static_cast<unsigned char>(value >> 8);
    out[3] = static_cast<unsigned char>(value);
}

void MakeWireHeader(unsigned char* out, uint32_t bodySize,
    unsigned char type, uint32_t serviceId, uint32_t requestId,
    uint32_t dataSize, unsigned char status)
{
    PutWire32(out, bodySize);
    out[4] = type;
    PutWire32(out + 5, serviceId);
    PutWire32(out + 9, requestId);
    PutWire32(out + 13, dataSize);
    out[17] = status;
}

bool TestWireEncoding()
{
    LoopbackPair pair;
    if (!pair.Open())
        return false;

    unsigned char payload[] = { 0x00, 0x7F, 0xFF };
    ProtocolMessage message{};
    message.type = MessageType::DATA_ASYNC;
    message.serviceId = 0x01020304;
    message.requestId = 0x89ABCDEF;
    message.dataSize = sizeof(payload);
    message.data = payload;

    const unsigned char expected[] = {
        0, 0, 0, 17, 3,
        1, 2, 3, 4,
        0x89, 0xAB, 0xCD, 0xEF,
        0, 0, 0, 3, 0,
        0x00, 0x7F, 0xFF
    };
    unsigned char actual[sizeof(expected)]{};

    if (!ProtocolSend(pair.sender, message) ||
        shutdown(pair.sender, SD_SEND) == SOCKET_ERROR ||
        !TcpRecvAll(pair.receiver, actual, sizeof(actual)))
        return false;

    char extra;
    return std::memcmp(actual, expected, sizeof(expected)) == 0 &&
        recv(pair.receiver, &extra, 1, 0) == 0;
}

bool TestWireStream()
{
    LoopbackPair pair;
    if (!pair.Open())
        return false;

    // Three messages in one TCP stream: chunked writes followed by
    // two complete frames in a single write (not TCP packet boundaries).
    unsigned char first[21]{};
    MakeWireHeader(first, 17, 2, 5, 101, 3, 0);
    first[18] = 0x00;
    first[19] = 0x80;
    first[20] = 0xFF;

    unsigned char next[36]{};
    MakeWireHeader(next, 14, 11, 5, 0, 0, 7);
    MakeWireHeader(next + 18, 14, 12, 5, 0, 0, 0);

    if (!TcpSendAll(pair.sender, first, 2) ||
        !TcpSendAll(pair.sender, first + 2, 15) ||
        !TcpSendAll(pair.sender, first + 17, 4) ||
        !TcpSendAll(pair.sender, next, sizeof(next)) ||
        shutdown(pair.sender, SD_SEND) == SOCKET_ERROR)
        return false;

    ProtocolMessage received{};
    if (!ProtocolRecv(pair.receiver, &received))
        return false;

    bool valid = received.type == MessageType::DATA_SYNC &&
        received.serviceId == 5 && received.requestId == 101 &&
        received.dataSize == 3 && received.status == 0 &&
        received.data != nullptr &&
        std::memcmp(received.data, first + 18, 3) == 0;

    ProtocolFree(&received);
    valid = valid && received.type == MessageType::REGISTER &&
        received.data == nullptr && received.dataSize == 0 &&
        received.serviceId == 0 && received.requestId == 0 &&
        received.status == 0;

    if (!valid)
        return false;

    for (int i = 0; i < 2; ++i)
    {
        if (!ProtocolRecv(pair.receiver, &received))
            return false;
        valid = received.type == (i == 0 ?
            MessageType::PEER_DOWN : MessageType::PEER_UP) &&
            received.serviceId == 5 && received.requestId == 0 &&
            received.dataSize == 0 && received.data == nullptr &&
            received.status == (i == 0 ? 7 : 0);
        ProtocolFree(&received);
        if (!valid)
            return false;
    }

    char extra;
    return recv(pair.receiver, &extra, 1, 0) == 0;
}

bool ExpectRejectedFrame(const unsigned char* data, int size)
{
    LoopbackPair pair;
    if (!pair.Open())
        return false;

    if (!TcpSendAll(pair.sender, data, size) ||
        shutdown(pair.sender, SD_SEND) == SOCKET_ERROR)
        return false;

    ProtocolMessage received{};
    received.type = MessageType::ACK;
    received.serviceId = 42;
    received.requestId = 123;
    received.status = 6;

    bool accepted = ProtocolRecv(pair.receiver, &received);
    bool unchanged = received.type == MessageType::ACK &&
        received.serviceId == 42 && received.requestId == 123 &&
        received.status == 6 && received.dataSize == 0 &&
        received.data == nullptr;
    ProtocolFree(&received);

    return !accepted && unchanged;
}

bool TestInvalidSend()
{
    LoopbackPair pair;
    if (!pair.Open())
        return false;

    unsigned char payload[MAX_PROTOCOL_DATA_SIZE + 1]{};
    ProtocolMessage invalid{};
    invalid.type = static_cast<MessageType>(10);
    invalid.serviceId = 5;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.type = static_cast<MessageType>(255);
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.type = MessageType::DATA_SYNC;
    invalid.dataSize = 1;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.data = payload;
    invalid.dataSize = MAX_PROTOCOL_DATA_SIZE + 1;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid = {};
    invalid.type = MessageType::PEER_DOWN;
    invalid.serviceId = 5;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.status = 7;
    invalid.requestId = 1;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.requestId = 0;
    invalid.serviceId = 0;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid.serviceId = 5;
    invalid.data = payload;
    invalid.dataSize = 1;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    invalid = {};
    invalid.type = MessageType::PEER_UP;
    invalid.serviceId = 5;
    invalid.status = 7;
    if (ProtocolSend(pair.sender, invalid))
        return false;

    // Rejected messages must not write even part of a header.
    ProtocolMessage good{};
    good.type = MessageType::ACK;
    good.serviceId = 5;
    good.requestId = 123;
    unsigned char expected[18]{};
    MakeWireHeader(expected, 14, 5, 5, 123, 0, 0);
    unsigned char actual[18]{};
    if (!ProtocolSend(pair.sender, good) ||
        shutdown(pair.sender, SD_SEND) == SOCKET_ERROR ||
        !TcpRecvAll(pair.receiver, actual, sizeof(actual)))
        return false;

    char extra;
    return std::memcmp(actual, expected, sizeof(actual)) == 0 &&
        recv(pair.receiver, &extra, 1, 0) == 0;
}

// Mali baferi i primalac koji ne cita izazivaju TCP backpressure.
bool TestSendDeadline()
{
    LoopbackPair pair;
    if (!pair.Open())
        return false;

    int bufferSize = 1024;
    u_long nonBlocking = 1;
    if (setsockopt(pair.sender, SOL_SOCKET, SO_SNDBUF,
            reinterpret_cast<const char*>(&bufferSize), sizeof(bufferSize)) ||
        setsockopt(pair.receiver, SOL_SOCKET, SO_RCVBUF,
            reinterpret_cast<const char*>(&bufferSize), sizeof(bufferSize)) ||
        ioctlsocket(pair.sender, FIONBIO, &nonBlocking) == SOCKET_ERROR)
        return false;

    unsigned char data[MAX_PROTOCOL_DATA_SIZE]{};
    ProtocolMessage message{};
    message.type = MessageType::DATA_SYNC;
    message.serviceId = 5;
    message.requestId = 1;
    message.dataSize = static_cast<std::uint32_t>(sizeof(data));
    message.data = data;

    ULONGLONG start = GetTickCount64();
    ULONGLONG deadline = start + 1000;
    // U svim pozivima je isti rok. Ne citamo ni jedan bajt sa primaoca.
    for (int i = 0; i < 256; ++i)
    {
        if (!ProtocolSendUntil(pair.sender, message, deadline))
        {
            ULONGLONG elapsed = GetTickCount64() - start;
            std::cout << "Send deadline elapsed: " << elapsed << " ms\n";
            return elapsed >= 950 && elapsed <= 1500;
        }
    }

    return false; // Nije izazvan backpressure: test nije dokaz.
}

void RecordCase(const char* name, bool passed, int& failures)
{
    std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << "\n";
    if (!passed)
        ++failures;
}

bool RunEdgeTests()
{
    int failures = 0;
    RecordCase("TCP send absolute deadline under backpressure", TestSendDeadline(), failures);
    RecordCase("Exact wire encoding", TestWireEncoding(), failures);
    RecordCase("Chunked writes, consecutive frames and peer states",
        TestWireStream(), failures);
    RecordCase("Invalid send leaves stream unchanged",
        TestInvalidSend(), failures);

    unsigned char frame[21]{};
    MakeWireHeader(frame, 17, 2, 5, 100, 3, 0);

    RecordCase("EOF before length", ExpectRejectedFrame(nullptr, 0), failures);
    RecordCase("Truncated length", ExpectRejectedFrame(frame, 2), failures);
    RecordCase("Truncated header", ExpectRejectedFrame(frame, 17), failures);
    RecordCase("Truncated payload", ExpectRejectedFrame(frame, 20), failures);

    const uint32_t lengths[] = { 0, 13, 65551, 0xFFFFFFFF };
    const char* lengthNames[] = {
        "Zero body length", "Body shorter than header",
        "Body exceeds maximum", "Extreme body length"
    };
    for (int i = 0; i < 4; ++i)
    {
        PutWire32(frame, lengths[i]);
        RecordCase(lengthNames[i], ExpectRejectedFrame(frame, 4), failures);
    }

    MakeWireHeader(frame, 15, 2, 5, 100, 0, 0);
    RecordCase("Inconsistent body and payload lengths",
        ExpectRejectedFrame(frame, 19), failures);

    MakeWireHeader(frame, 14, 2, 5, 100,
        MAX_PROTOCOL_DATA_SIZE + 1, 0);
    RecordCase("Payload size exceeds maximum",
        ExpectRejectedFrame(frame, 18), failures);

    MakeWireHeader(frame, 14, 10, 5, 0, 0, 0);
    RecordCase("Reserved message type", ExpectRejectedFrame(frame, 18), failures);
    MakeWireHeader(frame, 14, 255, 5, 0, 0, 0);
    RecordCase("Unknown message type", ExpectRejectedFrame(frame, 18), failures);

    MakeWireHeader(frame, 14, 11, 5, 0, 0, 0);
    RecordCase("Invalid PEER_DOWN status", ExpectRejectedFrame(frame, 18), failures);
    MakeWireHeader(frame, 14, 12, 5, 0, 0, 7);
    RecordCase("Invalid PEER_UP status", ExpectRejectedFrame(frame, 18), failures);
    MakeWireHeader(frame, 14, 11, 0, 0, 0, 7);
    RecordCase("Invalid peer service ID", ExpectRejectedFrame(frame, 18), failures);
    MakeWireHeader(frame, 14, 12, 5, 1, 0, 0);
    RecordCase("Invalid peer request ID", ExpectRejectedFrame(frame, 18), failures);
    MakeWireHeader(frame, 15, 11, 5, 0, 1, 7);
    RecordCase("Unexpected peer payload", ExpectRejectedFrame(frame, 19), failures);

    std::cout << "Edge test failures: " << failures << "\n";
    return failures == 0;
}

int main()
{
    if (!TcpInit())
    {
        std::cout << "WSAStartup failed\n";
        return 1;
    }

    SOCKET listener = TcpListen(0);

    if (listener == INVALID_SOCKET)
    {
        TcpCleanup();
        return 1;
    }

    sockaddr_in address{};
    int addressSize = sizeof(address);

    if (getsockname(listener,
        reinterpret_cast<sockaddr*>(&address),
        &addressSize) == SOCKET_ERROR)
    {
        closesocket(listener);
        TcpCleanup();
        return 1;
    }

    uint16_t port = ntohs(address.sin_port);

    ServerContext context{};
    context.listener = listener;

    HANDLE thread = CreateThread(
        nullptr, 0, ServerThread,
        &context, 0, nullptr);

    if (thread == nullptr)
    {
        closesocket(listener);
        TcpCleanup();
        return 1;
    }

    SOCKET client = TcpConnect("127.0.0.1", port);
    bool success = false;

    if (client != INVALID_SOCKET)
    {
        SetSocketTimeout(client);

        success =
            SendAndCheck(client, 100, 4) &&
            SendAndCheck(client, 101, 65536) &&
            SendAndCheck(client, 102, 0);

        shutdown(client, SD_BOTH);
        closesocket(client);
    }
    else
    {
        closesocket(listener);
    }

    DWORD waitResult =
        WaitForSingleObject(thread, 10000);

    bool passed =
        waitResult == WAIT_OBJECT_0 &&
        success && context.success;

    CloseHandle(thread);

    if (client != INVALID_SOCKET)
        closesocket(listener);

    std::cout << (passed ? "[PASS] " : "[FAIL] ")
        << "Original 4, 65536 and 0 byte round trips\n";

    if (passed)
        passed = RunEdgeTests();

    TcpCleanup();

    if (passed)
    {
        std::cout
            << "ALL TCP PROTOCOL TESTS PASSED\n";
        return 0;
    }

    std::cout << "TCP PROTOCOL TEST FAILED\n";
    return 1;
}
