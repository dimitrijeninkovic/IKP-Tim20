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
#include "PendingTable.h"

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
    volatile LONG refs = 1;
    ClientContext* registryNext = nullptr;
    uint64_t registration = 0;
    // Only TPeerRecv builds and walks this pinned snapshot.
    ClientContext* notifyNext = nullptr;
    uint64_t notifyRegistration = 0;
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

    PeerConnection* peer = nullptr;
    uint64_t session = 0;
    PendingTable pending{};
    ClientContext* registered = nullptr;
    HashMap registry{};
    CRITICAL_SECTION registryLock{};   // CS_registry

    // Owned by TAccept until StopServer joins it. Handlers only set finished.
    ClientContext* clients = nullptr;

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

// Pinning keeps the socket alive. Recheck the registration under the send
// lock as well: the same socket may have been unregistered and reused.
static bool SendClientFrame(ClientContext* client, const ProtocolMessage& message,
                            uint64_t registration = 0)
{
    EnterCriticalSection(&client->sendLock);
    bool success = !registration || (client->registration == registration &&
                                     client->registeredId == message.serviceId);
    if (success && !ProtocolSend(client->socket, message))
    {
        shutdown(client->socket, SD_BOTH);
        success = false;
    }
    LeaveCriticalSection(&client->sendLock);
    return success;
}

// Salje ACK, ERROR ili obavestenje o stanju peer veze.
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

    return SendClientFrame(client, response);
}

static constexpr uint8_t TIMEOUT_STATUS = 6;
static constexpr uint8_t CONNECTION_LOST = 7;
static constexpr uint8_t SERVICE_NOT_FOUND = 8;
static constexpr uint8_t SERVICE_DISCONNECTED = 9;
static constexpr uint8_t INTERNAL_ERROR = 12;
static constexpr uint64_t REQUEST_TIMEOUT_MS = 5000;

static void ReleaseClient(ClientContext* client)
{
    if (InterlockedDecrement(&client->refs) == 0)
    {
        closesocket(client->socket);
        DeleteCriticalSection(&client->sendLock);
        delete client;
    }
}

static ClientContext* Lookup(ReplikatorServer* server, int32_t id)
{
    SOCKET socket = INVALID_SOCKET;
    if (!HashMapFind(&server->registry, id, &socket)) return nullptr;
    for (auto c = server->registered; c; c = c->registryNext)
        if (c->socket == socket) return c;
    return nullptr;
}

// Pin the destination before releasing registryLock. An unregister may
// otherwise finish and the OS may reuse its socket during the send.
static Pending* PinBatch(Pending* head)
{
    for (auto p = head; p; p = p->next)
        InterlockedIncrement(&p->client->refs);
    return head;
}

static void Finish(ReplikatorServer* server, Pending* list, uint8_t status,
                   bool clientGone = false, bool peerGone = false)
{
    while (list)
    {
        Pending* item = list;
        list = item->next;
        ProtocolMessage reply{};
        reply.serviceId = item->service;
        reply.requestId = item->request;
        reply.type = status ? MessageType::ERROR_RESPONSE : MessageType::ACK;
        reply.status = status;
        if (item->direction == Direction::ToPeer)
        {
            if (!clientGone)
                SendClientFrame(item->client, reply, item->registration);
        }
        else if (!peerGone)
            PeerSend(server->peer, reply, item->session);
        ReleaseClient(item->client);
        delete item;
    }
}

static bool SendPeerState(ClientContext* client, bool connected)
{
    return SendResult(client, connected ? MessageType::PEER_UP : MessageType::PEER_DOWN,
        client->registeredId, 0, connected ? REPL_STATUS_OK : CONNECTION_LOST);
}

// TPeerRecv serializes transitions. Never hold registryLock during socket I/O.
void OnPeerState(ReplikatorServer* server, uint64_t session)
{
    EnterCriticalSection(&server->registryLock);
    auto old = server->session;
    if (old == session)
    {
        LeaveCriticalSection(&server->registryLock);
        return;
    }
    server->session = session;
    auto snapshot = server->registered;
    for (auto c = snapshot; c; c = c->registryNext)
    {
        InterlockedIncrement(&c->refs);
        c->notifyNext = c->registryNext;
        c->notifyRegistration = c->registration;
    }
    Pending* lost = old ? PinBatch(server->pending.Extract(nullptr, old, 0)) : nullptr;
    LeaveCriticalSection(&server->registryLock);
    while (snapshot)
    {
        auto c = snapshot;
        snapshot = c->notifyNext;
        EnterCriticalSection(&c->sendLock);
        if (c->registeredId && c->registration == c->notifyRegistration)
            SendPeerState(c, session != 0);
        LeaveCriticalSection(&c->sendLock);
        ReleaseClient(c);
    }
    Finish(server, lost, CONNECTION_LOST, false, true);
}

static void ExpireRequests(ReplikatorServer* server)
{
    EnterCriticalSection(&server->registryLock);
    auto expired = PinBatch(server->pending.Extract(nullptr, 0, GetTickCount64()));
    LeaveCriticalSection(&server->registryLock);
    Finish(server, expired, TIMEOUT_STATUS);
}

// A client reply completes an inbound delivery. A peer reply completes
// an outbound request. Only the winner of the removal may send a result.
static void Complete(ReplikatorServer* server, ClientContext* sender,
                     const ProtocolMessage& m)
{
    if (m.dataSize) return;
    auto direction = sender ? Direction::ToClient : Direction::ToPeer;
    EnterCriticalSection(&server->registryLock);
    auto slot = server->pending.Find(direction, m.serviceId, m.requestId, true);
    Pending* item = nullptr;
    if (*slot && (!sender || (*slot)->client == sender))
        item = PinBatch(PendingTable::Take(slot));
    LeaveCriticalSection(&server->registryLock);
    if (!item) return;

    uint8_t status = m.status;
    if (m.type == MessageType::ERROR_RESPONSE && !status)
        status = REPL_STATUS_PROTOCOL_ERROR;
    if (GetTickCount64() >= item->deadline) status = TIMEOUT_STATUS;
    Finish(server, item, status);
}

static void Forward(ReplikatorServer* server, ClientContext* sender,
                    const ProtocolMessage& m)
{
    const auto direction = sender ? Direction::ToPeer : Direction::ToClient;
    EnterCriticalSection(&server->registryLock);
    auto client = Lookup(server, m.serviceId);
    auto session = server->session;
    const auto registration = client ? client->registration : 0;
    uint8_t error = 0;
    ProtocolMessage outgoing = m;
    if (sender && client != sender) error = REPL_STATUS_NOT_REGISTERED;
    else if (!client) error = SERVICE_NOT_FOUND;
    else if (!session) error = CONNECTION_LOST;
    else if (*server->pending.Find(direction, m.serviceId, m.requestId))
    {
        // A duplicate cannot have a second independent result for the same key.
        LeaveCriticalSection(&server->registryLock);
        return;
    }
    else
    {
        outgoing.requestId = server->pending.AllocateId(direction, m.serviceId, m.requestId);
        if (!server->pending.Insert({direction, m.serviceId, m.requestId,
                outgoing.requestId, client, session, GetTickCount64() + REQUEST_TIMEOUT_MS,
                registration}))
            error = INTERNAL_ERROR;
        else InterlockedIncrement(&client->refs);
    }
    LeaveCriticalSection(&server->registryLock);

    if (error)
    {
        if (sender)
            SendResult(sender, MessageType::ERROR_RESPONSE, m.serviceId, m.requestId, error);
        else
        {
            ProtocolMessage reply{};
            reply.type = MessageType::ERROR_RESPONSE;
            reply.serviceId = m.serviceId;
            reply.requestId = m.requestId;
            reply.status = error;
            PeerSend(server->peer, reply, session);
        }
        return;
    }

    if (sender)
    {
        if (!PeerSend(server->peer, outgoing, session))
        {
            // Disconnect may have already completed this request.
            EnterCriticalSection(&server->registryLock);
            auto slot = server->pending.Find(direction, m.serviceId, m.requestId);
            auto failed = *slot && (*slot)->session == session
                ? PinBatch(PendingTable::Take(slot)) : nullptr;
            LeaveCriticalSection(&server->registryLock);
            Finish(server, failed, CONNECTION_LOST);
        }
    }
    else
    {
        outgoing.type = MessageType::DELIVER;
        SendClientFrame(client, outgoing, registration);
    }
    ReleaseClient(client);
}

void OnPeerFrame(ReplikatorServer* server, const ProtocolMessage& m)
{
    if (m.type == MessageType::DATA_SYNC || m.type == MessageType::DATA_ASYNC)
        Forward(server, nullptr, m);
    else Complete(server, nullptr, m);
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

    // Hold the recursive send lock from publication through ACK + initial
    // state. A transition either precedes the snapshot or follows both frames.
    EnterCriticalSection(&client->sendLock);
    EnterCriticalSection(&server->registryLock);
    bool connected = server->session != 0;
    SOCKET existing = INVALID_SOCKET;
    bool duplicate = HashMapFind(&server->registry, id, &existing);
    bool inserted = !duplicate && HashMapInsert(&server->registry, id, client->socket);
    if (inserted)
    {
        client->registeredId = id;
        ++client->registration;
        client->registryNext = server->registered;
        server->registered = client;
    }
    LeaveCriticalSection(&server->registryLock);

    if (!inserted)
    {
        LeaveCriticalSection(&client->sendLock);
        std::printf("[REG] Odbijena registracija ID %d (%s).\n", id,
            duplicate ? "vec postoji" : "alokacija nije uspela");
        // No dedicated out-of-memory status exists in the current protocol.
        return SendResult(client, MessageType::ERROR_RESPONSE,
            id, message.requestId, duplicate ? REPL_STATUS_ALREADY_REGISTERED
                                            : INTERNAL_ERROR);
    }

    std::printf("[REG] Registrovan servis ID %d.\n", id);

    bool ok = SendResult(client, MessageType::ACK, id, message.requestId, REPL_STATUS_OK)
        && SendPeerState(client, connected);
    LeaveCriticalSection(&client->sendLock);
    return ok;
}

// Uklanja registraciju ove veze iz hash mape (ako postoji).
static void RemoveRegistration(ClientContext* client)
{
    if (client->registeredId == 0)
        return;

    ReplikatorServer* server = client->server;
    SOCKET found = INVALID_SOCKET;
    EnterCriticalSection(&client->sendLock);

    EnterCriticalSection(&server->registryLock);

    if (HashMapFind(&server->registry, client->registeredId, &found) &&
        found == client->socket)
    {
        HashMapRemove(&server->registry, client->registeredId);
    }

    auto link = &server->registered;
    while (*link && *link != client) link = &(*link)->registryNext;
    if (*link) *link = client->registryNext;
    auto lost = PinBatch(server->pending.Extract(client, 0, 0));
    LeaveCriticalSection(&server->registryLock);


    std::printf("[REG] Odjavljen servis ID %d.\n", client->registeredId);
    client->registeredId = 0;
    LeaveCriticalSection(&client->sendLock);
    Finish(server, lost, SERVICE_DISCONNECTED, true);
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

        case MessageType::DATA_ASYNC:
        case MessageType::DATA_SYNC:
            Forward(server, client, message);
            break;
        case MessageType::ACK:
        case MessageType::ERROR_RESPONSE:
            Complete(server, client, message);
            break;
        default:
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
    ReleaseClient(client);
}

// Uklanja iz liste veze cije su niti zavrsile rad.
static void ReapFinishedClients(ReplikatorServer* server)
{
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

        client->next = server->clients;
        server->clients = client;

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

    // TAccept has exited. Wake every handler before waiting for any of them.
    ClientContext* clients = server->clients;
    server->clients = nullptr;
    for (auto client = clients; client; client = client->next)
        shutdown(client->socket, SD_BOTH);
    while (clients)
    {
        ClientContext* client = clients;
        clients = client->next;
        DestroyClient(client);
    }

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

    server.listener = TcpListen(static_cast<std::uint16_t>(port));

    if (server.listener == INVALID_SOCKET)
    {
        std::printf("Port %lu nije dostupan.\n", port);

        DeleteCriticalSection(&server.registryLock);
        HashMapDestroy(&server.registry);
        TcpCleanup();
        return 1;
    }

    PeerConnection peer{};
    peer.server = &server;
    server.peer = &peer;

    const char* peerAddress =
        connector ? argv[3] : "127.0.0.1";

    if (peerEnabled && !PeerStart(&peer, connector, peerAddress, 6001))
    {
        std::printf("Pokretanje peer veze nije uspelo.\n");

        closesocket(server.listener);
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
        DeleteCriticalSection(&server.registryLock);
        HashMapDestroy(&server.registry);
        TcpCleanup();
        return 1;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::printf("Replikator slusa na portu %lu\n", port);
    std::printf("Pritisni Q za gasenje.\n");

    while (!QuitRequested())
    {
        ExpireRequests(&server);
        Sleep(50);
    }

    std::printf("Gasenje replikatora...\n");

    StopServer(&server);
    if (peerEnabled) PeerStop(&peer);

    DeleteCriticalSection(&server.registryLock);
    HashMapDestroy(&server.registry);
    TcpCleanup();

    std::printf("Replikator ugasen.\n");
    return 0;
}
