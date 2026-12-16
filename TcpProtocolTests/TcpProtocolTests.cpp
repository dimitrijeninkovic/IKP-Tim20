
#include <iostream>
#include <cstdint>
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
