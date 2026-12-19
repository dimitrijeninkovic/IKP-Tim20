#include <iostream>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <climits>

#include "../Common/Protocol.h"

#pragma comment(lib, "Ws2_32.lib")

// A peer transition can arrive while waiting for the unregister ACK.
static bool ReceiveResult(SOCKET socket, ProtocolMessage* response)
{
    while (ProtocolRecv(socket, response))
    {
        if (response->type != MessageType::PEER_DOWN &&
            response->type != MessageType::PEER_UP)
            return true;
        ProtocolFree(response);
    }
    return false;
}

int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        std::cout << "Pokretanje: Proces.exe <port> <serviceId>\n";
        return 1;
    }

    char* end = nullptr;
    errno = 0;
    unsigned long port = std::strtoul(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' || port == 0 || port > 65535)
        return 1;

    errno = 0;
    long id = std::strtol(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' || id <= 0 || id > INT32_MAX)
        return 1;
    int32_t serviceId = static_cast<int32_t>(id);

    if (!TcpInit())
        return 1;

    SOCKET socket = TcpConnect(
        "127.0.0.1", static_cast<uint16_t>(port));

    if (socket == INVALID_SOCKET)
    {
        std::cout << "Povezivanje nije uspelo.\n";
        TcpCleanup();
        return 1;
    }

    ProtocolMessage request{};
    request.type = MessageType::REGISTER;
    request.serviceId = serviceId;
    request.requestId = 1;

    ProtocolMessage response{};

    bool registered =
        ProtocolSend(socket, request) &&
        ReceiveResult(socket, &response) &&
        response.type == MessageType::ACK &&
        response.status == 0 &&
        response.serviceId == request.serviceId &&
        response.requestId == request.requestId &&
        response.dataSize == 0;

    ProtocolFree(&response);

    if (!registered)
    {
        std::cout << "Registracija nije uspela.\n";
        closesocket(socket);
        TcpCleanup();
        return 1;
    }

    std::cout << "Registrovan serviceId: "
              << serviceId << "\n";

    std::cout << "Pritisni ENTER za odjavu.\n";
    std::cin.get();

    request.type = MessageType::UNREGISTER;
    request.requestId = 2;

    bool unregistered =
        ProtocolSend(socket, request) &&
        ReceiveResult(socket, &response) &&
        response.type == MessageType::ACK &&
        response.status == 0 &&
        response.serviceId == request.serviceId &&
        response.requestId == request.requestId &&
        response.dataSize == 0;

    ProtocolFree(&response);

    std::cout << (unregistered
        ? "Odjava uspesna.\n"
        : "Odjava neuspesna.\n");

    shutdown(socket, SD_BOTH);
    closesocket(socket);
    TcpCleanup();

    return unregistered ? 0 : 1;
}
