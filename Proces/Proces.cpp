#include <iostream>
#include <string>
#include <mutex>
#include <cstdint>
#include <climits>

#include "../ClientLib/ClientLib.h"

#pragma comment(lib, "Ws2_32.lib")

// Samo zastita ispisa; brava se ne drzi tokom poziva ClientLib.
static std::mutex g_outputLock;

static const char* StatusName(int status)
{
    switch (status)
    {
    case CLIENT_OK: return "OK";
    case CLIENT_OK_QUEUED: return "OK_QUEUED";
    case CLIENT_ALREADY_REGISTERED: return "ALREADY_REGISTERED";
    case CLIENT_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case CLIENT_MESSAGE_TOO_LARGE: return "MESSAGE_TOO_LARGE";
    case CLIENT_QUEUE_FULL: return "QUEUE_FULL";
    case CLIENT_TIMEOUT: return "TIMEOUT";
    case CLIENT_CONNECTION_LOST: return "CONNECTION_LOST";
    case CLIENT_SERVICE_NOT_FOUND: return "SERVICE_NOT_FOUND";
    case CLIENT_SERVICE_DISCONNECTED: return "SERVICE_DISCONNECTED";
    case CLIENT_PROTOCOL_ERROR: return "PROTOCOL_ERROR";
    case CLIENT_NOT_REGISTERED: return "NOT_REGISTERED";
    case CLIENT_INTERNAL_ERROR: return "INTERNAL_ERROR";
    default: return "UNKNOWN_STATUS";
    }
}

static void PrintStatus(int status)
{
    std::cout << "status=" << status << " (" << StatusName(status) << ")";
}

// Prijem tacno dataSize bajtova; podaci nisu C string.
// Kontrolni i binarni bajtovi se prikazuju kao \xHH.
static void ReceiveData(void* data, int dataSize)
{
    std::lock_guard<std::mutex> guard(g_outputLock);
    const auto* bytes = static_cast<const unsigned char*>(data);
    const char hex[] = "0123456789ABCDEF";

    std::cout << "[RECEIVED] " << dataSize << " bytes: ";
    for (int i = 0; i < dataSize; ++i)
    {
        unsigned char b = bytes[i];
        if (b >= 32 && b <= 126 && b != '\\')
            std::cout.put(static_cast<char>(b));
        else
            std::cout << "\\x" << hex[b >> 4] << hex[b & 15];
    }
    std::cout << std::endl;
}

// Zavrsetak ASYNC zahteva, nezavisno od rezultata upisa u red.
static void OnAsyncResult(std::uint32_t requestId, int status)
{
    std::lock_guard<std::mutex> guard(g_outputLock);
    std::cout << "[ASYNC RESULT] requestId=" << requestId << " ";
    PrintStatus(status);
    std::cout << std::endl;
}

static bool ParsePositive(const char* text, unsigned int limit,
    unsigned int* result)
{
    if (text == nullptr || *text == '\0')
        return false;

    unsigned int value = 0;
    for (; *text; ++text)
    {
        if (*text < '0' || *text > '9')
            return false;

        unsigned int digit = static_cast<unsigned int>(*text - '0');
        if (value > (limit - digit) / 10)
            return false;

        value = value * 10 + digit;
    }

    if (value == 0)
        return false;

    *result = value;
    return true;
}

static void ShowCommands()
{
    std::lock_guard<std::mutex> guard(g_outputLock);
    std::cout << "Komande:\n"
        << "  sync <poruka>  - ceka potvrdu prijema\n"
        << "  async <poruka> - upisuje poruku u red\n"
        << "  sync / async   - prazna poruka (0 bajtova)\n"
        << "  help           - prikaz komandi\n"
        << "  exit ili prazan red - odjava i gasenje\n"
        << "READY" << std::endl;
}

int main(int argc, char* argv[])
{
    if (argc != 3 && argc != 4)
    {
        std::cout << "Pokretanje: Proces.exe <port> <serviceId> [IPv4]\n";
        return 1;
    }

    unsigned int port = 0;
    unsigned int id = 0;
    if (!ParsePositive(argv[1], 65535, &port) ||
        !ParsePositive(argv[2], INT_MAX, &id))
    {
        std::cout << "Neispravan port ili serviceId.\n";
        return 1;
    }

    int serviceId = static_cast<int>(id);
    const char* ip = argc == 4 ? argv[3] : "127.0.0.1";

    SetReceiveCallback(ReceiveData);
    SetAsyncResultCallback(OnAsyncResult);

    if (!ClientLibConnect(ip, static_cast<std::uint16_t>(port)))
    {
        std::cout << "Povezivanje nije uspelo.\n";
        return 1;
    }

    if (!RegisterService(serviceId))
    {
        std::cout << "Registracija nije uspela." << std::endl;
        ClientLibDisconnect();
        return 1;
    }

    {
        std::lock_guard<std::mutex> guard(g_outputLock);
        std::cout << "Registrovan serviceId: " << serviceId << std::endl;
    }
    ShowCommands();

    std::string line;
    while (std::getline(std::cin, line))
    {
        // Zadrzana stara funkcija: ENTER bez teksta zavrsava proces.
        if (line.empty() || line == "exit")
            break;
        if (line == "help")
        {
            ShowCommands();
            continue;
        }

        int mode;
        std::string message;
        if (line == "sync" || line.rfind("sync ", 0) == 0)
        {
            mode = MODE_SYNC;
            if (line.size() > 4)
                message = line.substr(5);
        }
        else if (line == "async" || line.rfind("async ", 0) == 0)
        {
            mode = MODE_ASYNC;
            if (line.size() > 5)
                message = line.substr(6);
        }
        else
        {
            std::lock_guard<std::mutex> guard(g_outputLock);
            std::cout << "Nepoznata komanda. Ukucaj help." << std::endl;
            continue;
        }

        if (message.size() > 65536)
        {
            std::lock_guard<std::mutex> guard(g_outputLock);
            std::cout << "Poruka je prevelika (maksimum 65536 bajtova)." << std::endl;
            continue;
        }

        void* data = message.empty() ? nullptr : message.data();
        int size = static_cast<int>(message.size());

        // Slanje i cekanje se izvrsavaju bez brave za ispis.
        if (mode == MODE_SYNC)
        {
            int status = SendData(serviceId, data, size, mode);
            std::lock_guard<std::mutex> guard(g_outputLock);
            std::cout << "[SYNC RESULT] ";
            PrintStatus(status);
            std::cout << std::endl;
        }
        else
        {
            std::uint32_t requestId = 0;
            int status = SendDataTracked(serviceId, data, size, mode, &requestId);
            std::lock_guard<std::mutex> guard(g_outputLock);
            std::cout << "[ASYNC SUBMIT] requestId=" << requestId << " ";
            PrintStatus(status);
            std::cout << std::endl;
        }
    }

    // Zavrsetak radnih niti i pokusaj odjave obavlja ClientLib.
    ClientLibDisconnect();
    std::cout << "Veza zatvorena." << std::endl;
    return 0;
}
