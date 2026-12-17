#include "pch.h"
#include "ClientLib.h"
#include "../Common/Protocol.h"

#include <cstdint>

// Stanje jedne klijentske konekcije.
static SOCKET g_socket = INVALID_SOCKET;
static bool g_wsaStarted = false;
static int g_serviceId = 0;
static std::uint32_t g_nextRequestId = 1;

// Povezivanje sa replikatorom.
bool ClientLibConnect(const char* ip, std::uint16_t port)
{
    if (ip == nullptr || port == 0 ||
        g_socket != INVALID_SOCKET)
        return false;

    if (!TcpInit())
        return false;

    g_wsaStarted = true;

    g_socket = TcpConnect(ip, port);

    if (g_socket == INVALID_SOCKET)
    {
        TcpCleanup();
        g_wsaStarted = false;
        return false;
    }

    // Ogranicavamo blokiranje pri slanju i prijemu.
    DWORD timeout = 5000;

    bool configured =
        setsockopt(g_socket, SOL_SOCKET, SO_RCVTIMEO,
            reinterpret_cast<const char*>(&timeout),
            sizeof(timeout)) == 0 &&
        setsockopt(g_socket, SOL_SOCKET, SO_SNDTIMEO,
            reinterpret_cast<const char*>(&timeout),
            sizeof(timeout)) == 0;

    if (!configured)
    {
        ClientLibDisconnect();
        return false;
    }

    return true;
}

// Registracija procesa kod lokalnog replikatora.
bool RegisterService(int serviceId)
{
    if (serviceId <= 0 ||
        g_socket == INVALID_SOCKET ||
        g_serviceId != 0)
        return false;

    ProtocolMessage request{};
    request.type = MessageType::REGISTER;
    request.serviceId = serviceId;
    request.requestId = g_nextRequestId++;

    if (!ProtocolSend(g_socket, request))
        return false;

    ProtocolMessage response{};

    if (!ProtocolRecv(g_socket, &response))
        return false;

    bool success =
        response.type == MessageType::ACK &&
        response.status == 0 &&
        response.serviceId == serviceId &&
        response.requestId == request.requestId &&
        response.dataSize == 0;

    ProtocolFree(&response);

    if (success)
        g_serviceId = serviceId;

    return success;
}

// Odjava i zatvaranje konekcije.
void ClientLibDisconnect()
{
    if (g_socket != INVALID_SOCKET)
    {
        if (g_serviceId != 0)
        {
            ProtocolMessage request{};
            request.type = MessageType::UNREGISTER;
            request.serviceId = g_serviceId;
            request.requestId = g_nextRequestId++;

            if (ProtocolSend(g_socket, request))
            {
                ProtocolMessage response{};

                if (ProtocolRecv(g_socket, &response))
                    ProtocolFree(&response);
            }
        }

        shutdown(g_socket, SD_BOTH);
        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
    }

    g_serviceId = 0;

    if (g_wsaStarted)
    {
        TcpCleanup();
        g_wsaStarted = false;
    }
}