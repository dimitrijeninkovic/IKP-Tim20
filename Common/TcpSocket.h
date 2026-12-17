
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdint>

bool TcpInit();
void TcpCleanup();

SOCKET TcpListen(std::uint16_t port);
SOCKET TcpConnect(const char* ip, std::uint16_t port);

bool TcpSendAll(SOCKET s, const void* data, int size);
bool TcpRecvAll(SOCKET s, void* data, int size);
