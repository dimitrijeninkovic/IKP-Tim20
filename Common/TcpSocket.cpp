
#include "pch.h"
#include "TcpSocket.h"

#pragma comment(lib, "Ws2_32.lib")

bool TcpInit()
{
    WSADATA wsa{};
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

void TcpCleanup()
{
    WSACleanup();
}

SOCKET TcpListen(std::uint16_t port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (s == INVALID_SOCKET)
        return INVALID_SOCKET;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(s, reinterpret_cast<sockaddr*>(&address),
        sizeof(address)) == SOCKET_ERROR)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (listen(s, SOMAXCONN) == SOCKET_ERROR)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    return s;
}

SOCKET TcpConnect(const char* ip, std::uint16_t port)
{
    if (ip == nullptr)
        return INVALID_SOCKET;

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (s == INVALID_SOCKET)
        return INVALID_SOCKET;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);

    if (InetPtonA(AF_INET, ip, &address.sin_addr) != 1)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (connect(s, reinterpret_cast<sockaddr*>(&address),
        sizeof(address)) == SOCKET_ERROR)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    return s;
}

bool TcpSendAll(SOCKET s, const void* data, int size)
{
    if (s == INVALID_SOCKET || size < 0 ||
        (size > 0 && data == nullptr))
        return false;

    const char* buffer = static_cast<const char*>(data);
    int sent = 0;

    while (sent < size)
    {
        int result = send(s, buffer + sent, size - sent, 0);

        if (result == SOCKET_ERROR || result == 0)
            return false;

        sent += result;
    }

    return true;
}

bool TcpRecvAll(SOCKET s, void* data, int size)
{
    if (s == INVALID_SOCKET || size < 0 ||
        (size > 0 && data == nullptr))
        return false;

    char* buffer = static_cast<char*>(data);
    int received = 0;

    while (received < size)
    {
        int result = recv(s, buffer + received,
            size - received, 0);

        if (result <= 0)
            return false;

        received += result;
    }

    return true;
}
