
#include "pch.h"
#include "TcpSocket.h"
#include <Windows.h>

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

// FIONBIO mora biti ukljucen pre poziva. select ceka samo preostalo vreme.
bool TcpSendAllUntil(SOCKET s, const void* data, int size,
    std::uint64_t deadline)
{
    if (s == INVALID_SOCKET || size < 0 ||
        (size > 0 && data == nullptr))
        return false;

    const char* buffer = static_cast<const char*>(data);
    int sent = 0;

    while (sent < size)
    {
        std::uint64_t now = GetTickCount64();
        if (now >= deadline)
            return false;

        int result = send(s, buffer + sent, size - sent, 0);
        if (result > 0)
        {
            sent += result;
            continue;
        }

        if (result == 0 || WSAGetLastError() != WSAEWOULDBLOCK)
            return false;

        now = GetTickCount64();
        if (now >= deadline)
            return false;

        std::uint64_t remaining = deadline - now;
        // Kratak interval dozvoljava proveru stanja posle shutdown-a.
        if (remaining > 100)
            remaining = 100;

        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(s, &writable);
        timeval wait{};
        wait.tv_usec = static_cast<long>(remaining * 1000);

        if (select(0, nullptr, &writable, nullptr, &wait) == SOCKET_ERROR)
            return false;
    }

    return true;
}

bool TcpRecvAll(SOCKET s, void* data, int size,
    std::uint64_t deadline, unsigned idleTimeoutMs)
{
    if (s == INVALID_SOCKET || size < 0 ||
        (size > 0 && data == nullptr))
        return false;

    char* buffer = static_cast<char*>(data);
    int received = 0;

    while (received < size)
    {
        if (deadline)
        {
            const auto now = GetTickCount64();
            if (now >= deadline)
                return false;
            auto remaining = deadline - now;
            if (idleTimeoutMs && remaining > idleTimeoutMs)
                remaining = idleTimeoutMs;

            // There is only one reader per socket. A readable socket can
            // return available bytes, EOF or an error without waiting for
            // the rest of the requested bytes.
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(s, &readable);
            timeval wait{};
            wait.tv_sec = static_cast<long>(remaining / 1000);
            wait.tv_usec = static_cast<long>(remaining % 1000) * 1000;
            if (select(0, &readable, nullptr, nullptr, &wait) <= 0 ||
                GetTickCount64() >= deadline)
                return false;
        }

        int result = recv(s, buffer + received,
            size - received, 0);

        if (result == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
        {
            if (deadline)
                continue;
            // Klijent koristi neblokirajuci soket, ali prijem ostaje
            // blokirajuci po semantici. Periodicno proveri i shutdown.
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(s, &readable);
            timeval wait{};
            wait.tv_usec = 100000;
            if (select(0, &readable, nullptr, nullptr, &wait) == SOCKET_ERROR)
                return false;

            continue;
        }

        if (result <= 0)
            return false;

        received += result;
    }

    return !deadline || GetTickCount64() < deadline;
}
