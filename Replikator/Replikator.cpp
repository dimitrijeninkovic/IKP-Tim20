// Replikator.cpp - lokalni server replikatora.
//
// Prihvata lokalne procese (TAccept), za svaku vezu pokrece TClientHandler
// i vodi registracije serviceId -> SOCKET u hash mapi (CS_registry).

#include "../Common/Protocol.h"
#include "../Common/HashMap.h"
#include "PeerConnection.h"
#include <Windows.h>
#include <conio.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

// Statusi iz konacnog dizajna (sekcija 7). Kada se dodaju u Protocol.h,
// ove konstante treba ukloniti.
static constexpr std::uint8_t REPL_STATUS_OK = 0;
static constexpr std::uint8_t REPL_STATUS_ALREADY_REGISTERED = 2;
static constexpr std::uint8_t REPL_STATUS_INVALID_ARGUMENT = 3;
static constexpr std::uint8_t REPL_STATUS_PROTOCOL_ERROR = 10;
static constexpr std::uint8_t REPL_STATUS_NOT_REGISTERED = 11;

static constexpr int POLL_MS = 200;

struct ReplikatorServer;

// Stanje jedne lokalne klijentske veze.
struct ClientContext
{
    SOCKET socket = INVALID_SOCKET;
    HANDLE thread = nullptr;
    CRITICAL_SECTION sendLock{};       // CS_clientSend
    std::int32_t registeredId = 0;     // 0 = nije registrovan
    volatile LONG finished = 0;
    ReplikatorServer* server = nullptr;
    ClientContext* next = nullptr;
};

struct ReplikatorServer
{
    SOCKET listener = INVALID_SOCKET;
    HANDLE acceptThread = nullptr;

    HashMap registry{};
    CRITICAL_SECTION registryLock{};   // CS_registry

    ClientContext* clients = nullptr;
    CRITICAL_SECTION clientsLock{};

    volatile LONG running = 0;
};

static volatile LONG g_ctrlStop = 0;

static bool IsRunning(ReplikatorServer* server)
{
    return InterlockedCompareExchange(&server->running, 0, 0) != 0;
}

// Ceka da socket postane citljiv; vraca 1 (spreman), 0 (timeout), -1 (greska).
static int WaitReadable(SOCKET s, int timeoutMs)
{
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(s, &readSet);

    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;

    int ready = select(0, &readSet, nullptr, nullptr, &timeout);

    if (ready == SOCKET_ERROR)
        return -1;

    return ready > 0 ? 1 : 0;
}

// Salje ACK ili ERROR klijentu; ceo frame se salje pod CS_clientSend.
static bool SendResult(
    ClientContext* client,
    MessageType type,
    std::int32_t serviceId,
    std::uint32_t requestId,
    std::uint8_t status)
{
    ProtocolMessage response{};
    response.type = type;
    response.serviceId = serviceId;
    response.requestId = requestId;
    response.status = status;

    EnterCriticalSection(&client->sendLock);
    bool success = ProtocolSend(client->socket, response);
    LeaveCriticalSection(&client->sendLock);

    return success;
}

// Obrada REGISTER poruke. Jedna registracija po vezi i po serviceId.
static bool HandleRegister(ClientContext* client, const ProtocolMessage& message)
{
    ReplikatorServer* server = client->server;
    std::int32_t id = message.serviceId;

    if (id <= 0 || message.dataSize != 0)
    {
        return SendResult(client, MessageType::ERROR_RESPONSE,
            id, message.requestId, REPL_STATUS_INVALID_ARGUMENT);
    }

    if (client->registeredId != 0)
    {
        return SendResult(client, MessageType::ERROR_RESPONSE,
            id, message.requestId, REPL_STATUS_ALREADY_REGISTERED);
    }

    EnterCriticalSection(&server->registryLock);
    SOCKET existing = INVALID_SOCKET;
    bool duplicate = HashMapFind(&server->registry, id, &existing);
    bool inserted = !duplicate && HashMapInsert(&server->registry, id, client->socket);
    LeaveCriticalSection(&server->registryLock);

    if (!inserted)
    {
        std::printf("[REG] Odbijena registracija ID %d (%s).\n", id,
            duplicate ? "vec postoji" : "alokacija nije uspela");
        // No dedicated out-of-memory status exists in the current protocol.
        return SendResult(client, MessageType::ERROR_RESPONSE,
            id, message.requestId, duplicate ? REPL_STATUS_ALREADY_REGISTERED
                                            : REPL_STATUS_PROTOCOL_ERROR);
    }

    client->registeredId = id;
    std::printf("[REG] Registrovan servis ID %d.\n", id);

    return SendResult(client, MessageType::ACK,
        id, message.requestId, REPL_STATUS_OK);
}

// Uklanja registraciju ove veze iz hash mape (ako postoji).
static void RemoveRegistration(ClientContext* client)
{
    if (client->registeredId == 0)
        return;

    ReplikatorServer* server = client->server;
    SOCKET found = INVALID_SOCKET;

    EnterCriticalSection(&server->registryLock);

    if (HashMapFind(&server->registry, client->registeredId, &found) &&
        found == client->socket)
    {
        HashMapRemove(&server->registry, client->registeredId);
    }

    LeaveCriticalSection(&server->registryLock);

    std::printf("[REG] Odjavljen servis ID %d.\n", client->registeredId);
    client->registeredId = 0;
}

// Obrada UNREGISTER poruke.
static bool HandleUnregister(ClientContext* client, const ProtocolMessage& message)
{
    if (message.dataSize != 0)
    {
        return SendResult(client, MessageType::ERROR_RESPONSE,
            message.serviceId, message.requestId, REPL_STATUS_INVALID_ARGUMENT);
    }

    if (client->registeredId == 0 ||
        client->registeredId != message.serviceId)
    {
        return SendResult(client, MessageType::ERROR_RESPONSE,
            message.serviceId, message.requestId, REPL_STATUS_NOT_REGISTERED);
    }

    RemoveRegistration(client);

    return SendResult(client, MessageType::ACK,
        message.serviceId, message.requestId, REPL_STATUS_OK);
}

// TClientHandler - jedna nit po lokalnoj klijentskoj vezi.
static DWORD WINAPI TClientHandler(LPVOID param)
{
    ClientContext* client = static_cast<ClientContext*>(param);
    ReplikatorServer* server = client->server;

    while (IsRunning(server))
    {
        int ready = WaitReadable(client->socket, POLL_MS);

        if (ready < 0)
            break;

        if (ready == 0)
            continue;

        ProtocolMessage message{};

        if (!ProtocolRecv(client->socket, &message))
            break;

        bool ok = true;

        switch (message.type)
        {
        case MessageType::REGISTER:
            ok = HandleRegister(client, message);
            break;

        case MessageType::UNREGISTER:
            ok = HandleUnregister(client, message);
            break;

        default:
            // DATA_SYNC / DATA_ASYNC / ACK dolaze u sledecoj fazi.
            std::printf("[CLIENT] Nepodrzana poruka: %u\n",
                static_cast<unsigned>(message.type));
            ok = SendResult(client, MessageType::ERROR_RESPONSE,
                message.serviceId, message.requestId, REPL_STATUS_PROTOCOL_ERROR);
            break;
        }

        ProtocolFree(&message);

        if (!ok)
            break;
    }

    RemoveRegistration(client);
    shutdown(client->socket, SD_BOTH);

    InterlockedExchange(&client->finished, 1);
    return 0;
}

// Oslobadja zavrsenu vezu: ceka nit, zatvara socket i handle.
static void DestroyClient(ClientContext* client)
{
    WaitForSingleObject(client->thread, INFINITE);
    CloseHandle(client->thread);
    closesocket(client->socket);
    DeleteCriticalSection(&client->sendLock);
    delete client;
}

// Uklanja iz liste veze cije su niti zavrsile rad.
static void ReapFinishedClients(ReplikatorServer* server)
{
    EnterCriticalSection(&server->clientsLock);

    ClientContext** current = &server->clients;

    while (*current != nullptr)
    {
        ClientContext* client = *current;

        if (InterlockedCompareExchange(&client->finished, 0, 0) != 0)
        {
            *current = client->next;
            DestroyClient(client);
        }
        else
        {
            current = &client->next;
        }
    }

    LeaveCriticalSection(&server->clientsLock);
}

// TAccept - prihvata lokalne procese i za svaki pokrece TClientHandler.
static DWORD WINAPI TAccept(LPVOID param)
{
    ReplikatorServer* server = static_cast<ReplikatorServer*>(param);

    while (IsRunning(server))
    {
        ReapFinishedClients(server);

        int ready = WaitReadable(server->listener, POLL_MS);

        if (ready < 0)
            break;

        if (ready == 0)
            continue;

        SOCKET s = accept(server->listener, nullptr, nullptr);

        if (s == INVALID_SOCKET)
            continue;

        // Idle connections are polled above; a partial frame or blocked send
        // must not keep a handler (and server shutdown) waiting indefinitely.
        DWORD ioTimeout = 2000;
        if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&ioTimeout), sizeof(ioTimeout)) != 0 ||
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
                reinterpret_cast<const char*>(&ioTimeout), sizeof(ioTimeout)) != 0)
        {
            closesocket(s);
            continue;
        }

        ClientContext* client = new (std::nothrow) ClientContext{};

        if (client == nullptr)
        {
            closesocket(s);
            continue;
        }

        client->socket = s;
        client->server = server;
        InitializeCriticalSection(&client->sendLock);

        client->thread = CreateThread(
            nullptr, 0, TClientHandler, client, 0, nullptr);

        if (client->thread == nullptr)
        {
            DeleteCriticalSection(&client->sendLock);
            closesocket(s);
            delete client;
            continue;
        }

        EnterCriticalSection(&server->clientsLock);
        client->next = server->clients;
        server->clients = client;
        LeaveCriticalSection(&server->clientsLock);

        std::printf("[CLIENT] Nova lokalna veza.\n");
    }

    return 0;
}

// Zaustavlja TAccept i sve TClientHandler niti, zatvara sokete.
static void StopServer(ReplikatorServer* server)
{
    InterlockedExchange(&server->running, 0);

    if (server->acceptThread != nullptr)
    {
        WaitForSingleObject(server->acceptThread, INFINITE);
        CloseHandle(server->acceptThread);
        server->acceptThread = nullptr;
    }

    EnterCriticalSection(&server->clientsLock);

    while (server->clients != nullptr)
    {
        ClientContext* client = server->clients;
        server->clients = client->next;

        shutdown(client->socket, SD_BOTH);
        DestroyClient(client);
    }

    LeaveCriticalSection(&server->clientsLock);

    if (server->listener != INVALID_SOCKET)
    {
        closesocket(server->listener);
        server->listener = INVALID_SOCKET;
    }
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD)
{
    InterlockedExchange(&g_ctrlStop, 1);
    return TRUE;
}

// Proverava da li je korisnik trazio gasenje (Q ili Ctrl+C).
static bool QuitRequested()
{
    if (InterlockedCompareExchange(&g_ctrlStop, 0, 0) != 0)
        return true;

    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;

    if (GetConsoleMode(input, &mode))
    {
        while (_kbhit())
        {
            int c = _getch();

            if (c == 'q' || c == 'Q')
                return true;
        }

        return false;
    }

    // Ulaz preusmeren (npr. pipe u testovima).
    DWORD available = 0;

    if (PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) &&
        available > 0)
    {
        char c = 0;
        DWORD read = 0;

        if (ReadFile(input, &c, 1, &read, nullptr) && read == 1 &&
            (c == 'q' || c == 'Q'))
            return true;
    }

    return false;
}

int main(int argc, char* argv[])
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc < 2 || argc > 4)
    {
        std::printf(
            "Pokretanje:\n"
            "Replikator.exe <port> (samo lokalna registracija)\n"
            "Replikator.exe 5001 listen\n"
            "Replikator.exe 5002 connect 127.0.0.1\n"
        );
        return 1;
    }

    bool connector = false;
    bool peerEnabled = argc > 2;

    if (!peerEnabled)
    {
        connector = false;
    }
    else if (std::strcmp(argv[2], "listen") == 0 && argc == 3)
    {
        connector = false;
    }
    else if (std::strcmp(argv[2], "connect") == 0 && argc == 4)
    {
        connector = true;
    }
    else
    {
        std::printf("Neispravni argumenti.\n");
        return 1;
    }

    char* end = nullptr;
    unsigned long port = std::strtoul(argv[1], &end, 10);

    if (end == argv[1] || *end != '\0' ||
        port == 0 || port > 65535)
    {
        std::printf("Neispravan port.\n");
        return 1;
    }

    if (!TcpInit())
    {
        std::printf("WSAStartup nije uspeo.\n");
        return 1;
    }

    ReplikatorServer server{};

    if (!HashMapInit(&server.registry))
    {
        std::printf("Inicijalizacija hash mape nije uspela.\n");
        TcpCleanup();
        return 1;
    }

    InitializeCriticalSection(&server.registryLock);
    InitializeCriticalSection(&server.clientsLock);

    server.listener = TcpListen(static_cast<std::uint16_t>(port));

    if (server.listener == INVALID_SOCKET)
    {
        std::printf("Port %lu nije dostupan.\n", port);

        DeleteCriticalSection(&server.clientsLock);
        DeleteCriticalSection(&server.registryLock);
        HashMapDestroy(&server.registry);
        TcpCleanup();
        return 1;
    }

    PeerConnection peer{};

    const char* peerAddress =
        connector ? argv[3] : "127.0.0.1";

    if (peerEnabled && !PeerStart(&peer, connector, peerAddress, 6001))
    {
        std::printf("Pokretanje peer veze nije uspelo.\n");

        closesocket(server.listener);
        DeleteCriticalSection(&server.clientsLock);
        DeleteCriticalSection(&server.registryLock);
        HashMapDestroy(&server.registry);
        TcpCleanup();

        return 1;
    }

    InterlockedExchange(&server.running, 1);

    server.acceptThread = CreateThread(
        nullptr, 0, TAccept, &server, 0, nullptr);

    if (server.acceptThread == nullptr)
    {
        std::printf("Pokretanje TAccept niti nije uspelo.\n");

        if (peerEnabled) PeerStop(&peer);
        closesocket(server.listener);
        DeleteCriticalSection(&server.clientsLock);
        DeleteCriticalSection(&server.registryLock);
        HashMapDestroy(&server.registry);
        TcpCleanup();
        return 1;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::printf("Replikator slusa na portu %lu\n", port);
    std::printf("Pritisni Q za gasenje.\n");

    while (!QuitRequested())
        Sleep(100);

    std::printf("Gasenje replikatora...\n");

    StopServer(&server);
    if (peerEnabled) PeerStop(&peer);

    DeleteCriticalSection(&server.clientsLock);
    DeleteCriticalSection(&server.registryLock);
    HashMapDestroy(&server.registry);
    TcpCleanup();

    std::printf("Replikator ugasen.\n");
    return 0;
}
