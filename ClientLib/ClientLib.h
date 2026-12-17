#pragma once

#include <cstdint>

// Uspostavlja TCP vezu sa lokalnim replikatorom.
bool ClientLibConnect(const char* ip, std::uint16_t port);

// Registruje proces pod zadatim ID-jem.
bool RegisterService(int serviceId);

// Odjavljuje proces i zatvara konekciju.
void ClientLibDisconnect();