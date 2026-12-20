#include "pch.h"
#include "ClientLib.h"
#include "../Common/Protocol.h"
#include "AsyncSender.h"
#include <Windows.h>

static constexpr DWORD REQUEST_TIMEOUT = 5000;

// Stanje klijentske konekcije.
static SOCKET g_socket = INVALID_SOCKET;
static HANDLE g_recvThread = nullptr;
static bool g_connected = false;
static bool g_peerKnown = false;
static bool g_peerConnected = false;
static std::uint64_t g_peerGeneration = 0;
static int g_serviceId = 0;
static std::uint32_t g_nextRequestId = 1;

static ReceiveCallback g_callback = nullptr;

static SRWLOCK g_stateLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_peerStateChanged = CONDITION_VARIABLE_INIT;
static SRWLOCK g_sendLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_sendAvailable = CONDITION_VARIABLE_INIT;
static bool g_sending = false;
static SRWLOCK g_lifecycleLock = SRWLOCK_INIT;

// Pomocna klasa za automatsko oslobadjanje brave.
class LockGuard
{
private:
    SRWLOCK* lock;
    bool shared;

public:
    LockGuard(SRWLOCK* value, bool useShared = false)
        : lock(value), shared(useShared)
    {
        if (shared)
            AcquireSRWLockShared(lock);
        else
            AcquireSRWLockExclusive(lock);
    }

    ~LockGuard()
    {
        if (shared)
            ReleaseSRWLockShared(lock);
        else
            ReleaseSRWLockExclusive(lock);
    }

    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
};

// Ceka pravo na slanje samo do roka zahteva. Brava stiti oznaku
// vlasnistva, ne drzi se tokom TCP operacija.
class SendGuard
{
private:
    bool acquired = false;

public:
    explicit SendGuard(ULONGLONG deadline)
    {
        LockGuard guard(&g_sendLock);
        while (g_sending)
        {
            ULONGLONG now = GetTickCount64();
            if (now >= deadline ||
                !SleepConditionVariableSRW(&g_sendAvailable,
                    &g_sendLock, static_cast<DWORD>(deadline - now), 0))
                return;
        }

        if (GetTickCount64() < deadline)
        {
            g_sending = true;
            acquired = true;
        }
    }

    ~SendGuard()
    {
        if (acquired)
        {
            LockGuard guard(&g_sendLock);
            g_sending = false;
            WakeAllConditionVariable(&g_sendAvailable);
        }
    }

    bool Acquired() const { return acquired; }

    SendGuard(const SendGuard&) = delete;
    SendGuard& operator=(const SendGuard&) = delete;
};

// Rucno implementirana lista zahteva koji cekaju odgovor.
struct PendingRequest
{
    int serviceId;
    std::uint32_t requestId;
    HANDLE event;
    ULONGLONG deadline;
    int status;
    bool completed;
    bool isData;
    PendingRequest* next;
};

static PendingRequest* g_pending = nullptr;

// Oznacava prekid veze i budi sve zahteve koji cekaju.
static void FailConnection()
{
    {
        LockGuard guard(&g_stateLock);

        g_connected = false;
        g_peerKnown = false;
        g_peerConnected = false;

        WakeAllConditionVariable(&g_peerStateChanged);

        for (PendingRequest* p = g_pending; p; p = p->next)
        {
            if (!p->completed)
            {
                p->status = CLIENT_CONNECTION_LOST;
                p->completed = true;
                SetEvent(p->event);
            }
        }
    }

    AsyncRequestStop();

    shutdown(g_socket, SD_BOTH);
}

// Spasava TCP poruke od preplitanja; isti rok obuhvata i cekanje
// na pravo slanja i slanje zaglavlja/podataka.
static int SendFrameChecked(
    const ProtocolMessage& message,
    bool requirePeer,
    std::uint64_t generation,
    ULONGLONG deadline)
{
    SendGuard sendGuard(deadline);
    if (!sendGuard.Acquired())
        return CLIENT_TIMEOUT;

    {
        LockGuard guard(&g_stateLock);

        if (!g_connected)
            return CLIENT_CONNECTION_LOST;

        if (requirePeer &&
            (!g_peerConnected || g_peerGeneration != generation))
            return CLIENT_CONNECTION_LOST;
    }

    if (GetTickCount64() >= deadline)
        return CLIENT_TIMEOUT;

    if (!ProtocolSendUntil(g_socket, message, deadline))
    {
        int result = GetTickCount64() >= deadline
            ? CLIENT_TIMEOUT : CLIENT_CONNECTION_LOST;

        // Deo TCP frejma je mozda vec poslat. Ne sme se nastaviti
        // sledecim frejmom na potencijalno ostecenom toku.
        FailConnection();
        return result;
    }

    return CLIENT_OK;
}

static bool SendFrame(const ProtocolMessage& message)
{
    return SendFrameChecked(message, false, 0,
        GetTickCount64() + REQUEST_TIMEOUT) == CLIENT_OK;
}

// Slanje samo ako zahtev pripada trenutnoj peer generaciji.
static int SendAsyncFrame(
    const ProtocolMessage& message,
    std::uint64_t generation,
    std::uint64_t deadline)
{
    return SendFrameChecked(message, true, generation, deadline);
}

// Pronadji zahtev kome pripada ACK ili ERROR.
static void CompleteRequest(const ProtocolMessage& message)
{
    LockGuard guard(&g_stateLock);

    for (PendingRequest* p = g_pending; p; p = p->next)
    {
        if (p->serviceId == message.serviceId &&
            p->requestId == message.requestId &&
            !p->completed)
        {
            int status = message.status;

            if (message.dataSize != 0 ||
                (message.type == MessageType::ACK &&
                    status != CLIENT_OK) ||
                (message.type == MessageType::ERROR_RESPONSE &&
                    (status < 2 || status > 12)))
            {
                status = CLIENT_PROTOCOL_ERROR;
            }

            if (GetTickCount64() >= p->deadline)
                status = CLIENT_TIMEOUT;

            p->status = status;
            p->completed = true;

            SetEvent(p->event);
            return;
        }
    }
}

// Obrada promene stanja veze izmedju replikatora.
static bool HandlePeerState(const ProtocolMessage& message)
{
    bool connected = message.type == MessageType::PEER_UP;
    std::uint64_t generation;

    {
        LockGuard guard(&g_stateLock);

        if (!g_connected || g_serviceId <= 0 ||
            message.serviceId != g_serviceId)
            return false;

        if (g_peerKnown && g_peerConnected == connected)
            return true;

        generation = ++g_peerGeneration;

        if (!connected)
        {
            g_peerConnected = false;

            // Budi sinhrone zahteve koji cekaju odgovor.
            for (PendingRequest* p = g_pending; p; p = p->next)
            {
                if (p->isData && !p->completed)
                {
                    p->status = CLIENT_CONNECTION_LOST;
                    p->completed = true;

                    SetEvent(p->event);
                }
            }
        }
    }

    // Async modul se azurira bez drzanja state brave.
    AsyncSetPeerState(connected, generation);

    {
        LockGuard guard(&g_stateLock);

        if (!g_connected)
            return false;

        g_peerKnown = true;
        g_peerConnected = connected;

        WakeAllConditionVariable(&g_peerStateChanged);
    }

    return true;
}

// Jedina nit koja cita podatke sa klijentskog soketa.
static DWORD WINAPI TClientRecv(LPVOID)
{
    while (true)
    {
        ProtocolMessage message{};

        if (!ProtocolRecv(g_socket, &message))
            break;

        bool valid = true;

        if (message.type == MessageType::DELIVER)
        {
            ReceiveCallback callback;
            int registeredId;

            {
                LockGuard guard(&g_stateLock);

                callback = g_callback;
                registeredId = g_serviceId;
            }

            int status = CLIENT_OK;

            if (message.serviceId != registeredId ||
                registeredId == 0)
            {
                status = CLIENT_NOT_REGISTERED;
            }
            else if (message.status != 0 ||
                message.requestId == 0)
            {
                status = CLIENT_PROTOCOL_ERROR;
            }
            else if (callback == nullptr)
            {
                status = CLIENT_INTERNAL_ERROR;
            }
            else
            {
                try
                {
                    callback(
                        message.data,
                        static_cast<int>(message.dataSize));
                }
                catch (...)
                {
                    status = CLIENT_INTERNAL_ERROR;
                }
            }

            // Potvrda se salje tek posle izvrsavanja callback-a.
            ProtocolMessage reply{};

            reply.type = status == CLIENT_OK
                ? MessageType::ACK
                : MessageType::ERROR_RESPONSE;

            reply.serviceId = message.serviceId;
            reply.requestId = message.requestId;
            reply.status = static_cast<std::uint8_t>(status);

            valid = SendFrame(reply);
        }
        else if (message.type == MessageType::PEER_UP ||
            message.type == MessageType::PEER_DOWN)
        {
            valid = HandlePeerState(message);
        }
        else if (message.type == MessageType::ACK ||
            message.type == MessageType::ERROR_RESPONSE)
        {
            CompleteRequest(message);

            AsyncHandleResponse(message);
        }
        else
        {
            valid = false;
        }

        ProtocolFree(&message);

        if (!valid)
            break;
    }

    FailConnection();

    return 0;
}

// Salje zahtev i ceka odgovarajucu potvrdu.
static int SendAndWait(
    ProtocolMessage& message,
    std::uint64_t expectedGeneration = 0)
{
    PendingRequest pending{};
    std::uint64_t generation = 0;

    pending.isData = message.type == MessageType::DATA_SYNC;

    pending.event = CreateEvent(
        nullptr, FALSE, FALSE, nullptr);

    if (pending.event == nullptr)
        return CLIENT_INTERNAL_ERROR;

    {
        LockGuard guard(&g_stateLock);

        if (!g_connected)
        {
            CloseHandle(pending.event);
            return CLIENT_CONNECTION_LOST;
        }

        if (pending.isData &&
            (!g_peerConnected || g_peerGeneration != expectedGeneration))
        {
            CloseHandle(pending.event);
            return CLIENT_CONNECTION_LOST;
        }

        generation = g_peerGeneration;

        // Ne dozvoljavamo ponovno koriscenje ID-ja unutar veze.
        if (g_nextRequestId == 0)
        {
            CloseHandle(pending.event);
            return CLIENT_INTERNAL_ERROR;
        }

        message.requestId = g_nextRequestId++;

        pending.serviceId = message.serviceId;
        pending.requestId = message.requestId;
        pending.deadline = GetTickCount64() + REQUEST_TIMEOUT;
        pending.status = CLIENT_TIMEOUT;
        pending.completed = false;

        pending.next = g_pending;
        g_pending = &pending;
    }

    DWORD waitResult = WAIT_TIMEOUT;

    int sendStatus = SendFrameChecked(
        message, pending.isData, generation, pending.deadline);

    if (sendStatus == CLIENT_OK)
    {
        ULONGLONG now = GetTickCount64();

        DWORD remaining = now < pending.deadline
            ? static_cast<DWORD>(pending.deadline - now)
            : 0;

        waitResult = WaitForSingleObject(
            pending.event, remaining);
    }

    int result;

    {
        LockGuard guard(&g_stateLock);

        if (sendStatus == CLIENT_TIMEOUT)
            result = CLIENT_TIMEOUT;
        else if (pending.completed)
            result = pending.status;
        else if (waitResult == WAIT_FAILED)
            result = CLIENT_INTERNAL_ERROR;
        else if (sendStatus != CLIENT_OK || !g_connected)
            result = CLIENT_CONNECTION_LOST;
        else
            result = CLIENT_TIMEOUT;

        // Uklanjanje zavrsenog zahteva iz liste.
        PendingRequest** current = &g_pending;

        while (*current && *current != &pending)
            current = &(*current)->next;

        if (*current == &pending)
            *current = pending.next;
    }

    CloseHandle(pending.event);

    return result;
}

// Uspostavlja TCP vezu i pokrece radne niti.
bool ClientLibConnect(const char* ip, std::uint16_t port)
{
    LockGuard lifecycle(&g_lifecycleLock);

    if (ip == nullptr || port == 0 ||
        g_socket != INVALID_SOCKET)
        return false;

    if (!TcpInit())
        return false;

    g_socket = TcpConnect(ip, port);

    if (g_socket == INVALID_SOCKET)
    {
        TcpCleanup();
        return false;
    }

    // Samo klijentski soket: slanje ne sme blokirati duze od roka.
    // TcpRecvAll koristi select da i dalje ceka dolazne podatke.
    u_long nonBlocking = 1;
    if (ioctlsocket(g_socket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
        TcpCleanup();
        return false;
    }

    {
        LockGuard guard(&g_stateLock);

        g_connected = true;
        g_peerKnown = false;
        g_peerConnected = false;
        g_peerGeneration = 0;
        g_serviceId = 0;
        g_nextRequestId = 1;
    }

    // Pokretanje niti za asinhrono slanje.
    if (!AsyncStart(SendAsyncFrame))
    {
        FailConnection();
        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
        TcpCleanup();

        return false;
    }

    // Pokretanje niti za prijem poruka.
    g_recvThread = CreateThread(
        nullptr, 0, TClientRecv, nullptr, 0, nullptr);

    if (g_recvThread == nullptr)
    {
        FailConnection();
        AsyncDestroy();

        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
        TcpCleanup();

        return false;
    }

    return true;
}

// Postavlja funkciju koju pozivamo pri prijemu podataka.
void SetReceiveCallback(ReceiveCallback callback)
{
    LockGuard guard(&g_stateLock);

    g_callback = callback;
}

// Registruje servis i ceka odgovor replikatora.
bool RegisterService(int serviceId)
{
    LockGuard lifecycle(&g_lifecycleLock);

    {
        LockGuard guard(&g_stateLock);

        if (serviceId <= 0 || !g_connected ||
            g_serviceId != 0)
            return false;

        g_serviceId = serviceId;
    }

    ProtocolMessage request{};

    request.type = MessageType::REGISTER;
    request.serviceId = serviceId;

    int result = SendAndWait(request);

    if (result != CLIENT_OK)
    {
        {
            LockGuard guard(&g_stateLock);
            g_serviceId = 0;
        }

        if (result == CLIENT_TIMEOUT ||
            result == CLIENT_PROTOCOL_ERROR ||
            result == CLIENT_INTERNAL_ERROR)
            FailConnection();

        return false;
    }

    // Registracija je zavrsena tek kada stigne pocetno stanje peer veze.
    bool ready = false;

    {
        LockGuard guard(&g_stateLock);

        ULONGLONG deadline = GetTickCount64() + REQUEST_TIMEOUT;

        while (g_connected && !g_peerKnown)
        {
            ULONGLONG now = GetTickCount64();

            if (now >= deadline)
                break;

            if (!SleepConditionVariableSRW(
                &g_peerStateChanged,
                &g_stateLock,
                static_cast<DWORD>(deadline - now),
                0))
                break;
        }

        ready = g_connected && g_peerKnown;
    }

    if (!ready)
        FailConnection();

    return ready;
}

// Sinhrono i asinhrono slanje podataka udaljenom procesu.
int SendData(int serviceId, void* data, int dataSize, int mode)
{
    return SendDataTracked(serviceId, data, dataSize, mode, nullptr);
}

int SendDataTracked(int serviceId, void* data, int dataSize, int mode,
    std::uint32_t* acceptedRequestId)
{
    if (acceptedRequestId != nullptr)
        *acceptedRequestId = 0;

    LockGuard lifecycle(&g_lifecycleLock, true);

    if (serviceId <= 0 || dataSize < 0 ||
        (dataSize > 0 && data == nullptr))
        return CLIENT_INVALID_ARGUMENT;

    if (static_cast<std::uint32_t>(dataSize) >
        MAX_PROTOCOL_DATA_SIZE)
        return CLIENT_MESSAGE_TOO_LARGE;

    if (mode != MODE_SYNC && mode != MODE_ASYNC)
        return CLIENT_INVALID_ARGUMENT;

    std::uint32_t requestId = 0;
    std::uint64_t generation = 0;

    {
        LockGuard guard(&g_stateLock);

        if (!g_connected)
            return CLIENT_CONNECTION_LOST;

        if (g_serviceId != serviceId)
            return CLIENT_NOT_REGISTERED;

        if (!g_peerConnected)
            return CLIENT_CONNECTION_LOST;

        generation = g_peerGeneration;

        if (mode == MODE_ASYNC)
        {
            if (g_nextRequestId == 0)
                return CLIENT_INTERNAL_ERROR;

            requestId = g_nextRequestId++;
        }
    }

    // Asinhrona poruka se kopira u kruzni red.
    if (mode == MODE_ASYNC)
    {
        int result = AsyncEnqueue(
            serviceId,
            requestId,
            data,
            static_cast<std::uint32_t>(dataSize),
            generation);

        if (result == CLIENT_OK_QUEUED && acceptedRequestId != nullptr)
            *acceptedRequestId = requestId;

        return result;
    }

    // Sinhrona poruka se odmah salje i ceka odgovor.
    ProtocolMessage request{};

    request.type = MessageType::DATA_SYNC;
    request.serviceId = serviceId;
    request.dataSize = static_cast<std::uint32_t>(dataSize);
    request.data = static_cast<unsigned char*>(data);

    return SendAndWait(request, generation);
}

// Odjava i uredno gasenje radnih niti.
void ClientLibDisconnect()
{
    LockGuard lifecycle(&g_lifecycleLock);

    if (g_socket == INVALID_SOCKET)
        return;

    // Zaustavljanje asinhronog slanja.
    AsyncStopAndJoin();

    int serviceId;

    {
        LockGuard guard(&g_stateLock);

        serviceId = g_connected ? g_serviceId : 0;
    }

    if (serviceId != 0)
    {
        ProtocolMessage request{};

        request.type = MessageType::UNREGISTER;
        request.serviceId = serviceId;

        SendAndWait(request);
    }

    FailConnection();

    if (g_recvThread != nullptr)
    {
        WaitForSingleObject(g_recvThread, INFINITE);
        CloseHandle(g_recvThread);
        g_recvThread = nullptr;
    }

    AsyncDestroy();

    closesocket(g_socket);
    g_socket = INVALID_SOCKET;

    {
        LockGuard guard(&g_stateLock);
        g_serviceId = 0;
    }

    TcpCleanup();
}