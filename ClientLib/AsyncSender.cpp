#include "pch.h"
#include "AsyncSender.h"
#include "../Common/CircularQueue.h"

#include <Windows.h>
#include <new>

static constexpr DWORD ASYNC_TIMEOUT = 5000;
static constexpr unsigned int MAX_IN_FLIGHT = 64;

static CircularQueue g_queue{};

static SRWLOCK g_asyncLock = SRWLOCK_INIT;

static HANDLE g_items = nullptr;
static HANDLE g_stop = nullptr;
static HANDLE g_thread = nullptr;

static bool g_accepting = false;
static bool g_peerConnected = false;
static std::uint64_t g_peerGeneration = 0;

static AsyncSendFunction g_send = nullptr;
static AsyncResultCallback g_resultCallback = nullptr;

// Poruke koje su skinute iz reda i cekaju rezultat.
struct AsyncPending
{
    QueueMessage message;
    ULONGLONG deadline;
    bool completed;
    AsyncPending* next;
};

static AsyncPending* g_inFlight = nullptr;
static unsigned int g_inFlightCount = 0;

// Statistika se vodi pod g_asyncLock.
// Nema pisanja u fajl tokom operacija reda.
static constexpr unsigned int MAX_QUEUE_EVENTS = 1024;

static AsyncQueueMetrics g_metrics{};
static AsyncQueueResizeEvent g_resizeEvents[MAX_QUEUE_EVENTS]{};
static ULONGLONG g_traceStart = 0;

// Poziva se iskljucivo dok je async brava zauzeta.
static void RecordQueueEvent(
    std::uint32_t previousCapacity,
    int type)
{
    if (g_metrics.eventCount >= MAX_QUEUE_EVENTS)
    {
        ++g_metrics.droppedEvents;
        return;
    }

    AsyncQueueResizeEvent& event =
        g_resizeEvents[g_metrics.eventCount++];

    event.timestampMs = GetTickCount64() - g_traceStart;
    event.oldCapacity = previousCapacity;
    event.newCapacity = g_queue.capacity;
    event.count = g_queue.count;
    event.queuedBytes = g_queue.queuedBytes;
    event.type = type;
}

static void RecordQueueChange(std::uint32_t oldCapacity)
{
    if (!g_metrics.enabled)
        return;

    if (g_queue.capacity > g_metrics.peakCapacity)
        g_metrics.peakCapacity = g_queue.capacity;

    if (g_queue.count > g_metrics.peakCount)
        g_metrics.peakCount = g_queue.count;

    if (g_queue.queuedBytes > g_metrics.peakBytes)
        g_metrics.peakBytes = g_queue.queuedBytes;

    if (g_queue.capacity > oldCapacity)
    {
        ++g_metrics.growCount;
        RecordQueueEvent(oldCapacity, 1);
    }
    else if (g_queue.capacity < oldCapacity)
    {
        ++g_metrics.shrinkCount;
        RecordQueueEvent(oldCapacity, -1);
    }
}

// FIFO operacije sa pracenjem promene kapaciteta.
static bool TrackedEnqueue(
    int serviceId,
    std::uint32_t requestId,
    const void* data,
    std::uint32_t dataSize)
{
    std::uint32_t oldCapacity = g_queue.capacity;

    bool result = CircularQueueEnqueue(
        &g_queue, serviceId, requestId, data, dataSize);

    RecordQueueChange(oldCapacity);

    return result;
}

static bool TrackedDequeue(QueueMessage* message)
{
    std::uint32_t oldCapacity = g_queue.capacity;

    bool result = CircularQueueDequeue(&g_queue, message);

    if (result)
        RecordQueueChange(oldCapacity);

    return result;
}

void ResetAsyncQueueMetrics()
{
    AcquireSRWLockExclusive(&g_asyncLock);

    g_metrics = {};

    g_metrics.enabled = true;
    g_metrics.initialCapacity = g_queue.capacity;
    g_metrics.peakCapacity = g_queue.capacity;
    g_metrics.peakCount = g_queue.count;
    g_metrics.peakBytes = g_queue.queuedBytes;

    g_traceStart = GetTickCount64();

    RecordQueueEvent(g_queue.capacity, 0);

    ReleaseSRWLockExclusive(&g_asyncLock);
}

AsyncQueueMetrics GetAsyncQueueMetrics()
{
    AcquireSRWLockShared(&g_asyncLock);

    AsyncQueueMetrics result = g_metrics;

    result.currentCapacity = g_queue.capacity;
    result.currentCount = g_queue.count;
    result.currentBytes = g_queue.queuedBytes;

    if (result.enabled)
        result.elapsedMs = GetTickCount64() - g_traceStart;

    ReleaseSRWLockShared(&g_asyncLock);

    return result;
}

bool GetAsyncQueueResizeEvent(
    std::uint32_t index,
    AsyncQueueResizeEvent* event)
{
    if (event == nullptr)
        return false;

    AcquireSRWLockShared(&g_asyncLock);

    bool valid = index < g_metrics.eventCount;

    if (valid)
        *event = g_resizeEvents[index];

    ReleaseSRWLockShared(&g_asyncLock);

    return valid;
}

// Callback aplikacije postavlja se pre pokretanja konekcije.
void SetAsyncResultCallback(AsyncResultCallback callback)
{
    AcquireSRWLockExclusive(&g_asyncLock);

    if (g_thread == nullptr)
        g_resultCallback = callback;

    ReleaseSRWLockExclusive(&g_asyncLock);
}

// Obavestava aplikaciju bez zadrzavanja brave.
static void NotifyResult(std::uint32_t requestId, int status)
{
    AcquireSRWLockShared(&g_asyncLock);

    AsyncResultCallback callback = g_resultCallback;

    ReleaseSRWLockShared(&g_asyncLock);

    if (callback != nullptr)
    {
        try
        {
            callback(requestId, status);
        }
        catch (...)
        {
            // Izuzetak aplikacije ne sme ugasiti radnu nit.
        }
    }
}

// Ponistava zahteve pri prekidu peer veze bez gasenja async niti.
void AsyncSetPeerState(bool connected, std::uint64_t generation)
{
    std::uint32_t cancelled[MAX_QUEUE_CAPACITY + MAX_IN_FLIGHT];
    unsigned int count = 0;

    AcquireSRWLockExclusive(&g_asyncLock);

    if (!g_accepting)
    {
        ReleaseSRWLockExclusive(&g_asyncLock);
        return;
    }

    g_peerConnected = connected;
    g_peerGeneration = generation;

    if (!connected)
    {
        QueueMessage message{};

        // Odbacivanje svih poruka koje jos cekaju u redu.
        while (TrackedDequeue(&message))
        {
            cancelled[count++] = message.requestId;
            CircularQueueFreeMessage(&message);
        }

        // Uklanjanje preostalih signala za odbacene poruke.
        while (WaitForSingleObject(g_items, 0) == WAIT_OBJECT_0)
        {
        }

        // Zavrsavanje nepotvrdjenih zahteva samo jednom.
        for (AsyncPending* p = g_inFlight; p; p = p->next)
        {
            if (!p->completed)
            {
                p->completed = true;
                cancelled[count++] = p->message.requestId;
            }
        }
    }

    ReleaseSRWLockExclusive(&g_asyncLock);

    // Callback se nikada ne poziva dok je brava zauzeta.
    for (unsigned int i = 0; i < count; ++i)
    {
        NotifyResult(cancelled[i], CLIENT_CONNECTION_LOST);
    }
}

// Evidentira rezultat samo jednom.
static void CompleteAsync(
    int serviceId,
    std::uint32_t requestId,
    int status)
{
    bool notify = false;

    AcquireSRWLockExclusive(&g_asyncLock);

    for (AsyncPending* p = g_inFlight; p; p = p->next)
    {
        if (p->message.serviceId == serviceId &&
            p->message.requestId == requestId &&
            !p->completed)
        {
            if (GetTickCount64() >= p->deadline)
                status = CLIENT_TIMEOUT;

            p->completed = true;
            notify = true;
            break;
        }
    }

    ReleaseSRWLockExclusive(&g_asyncLock);

    if (notify)
        NotifyResult(requestId, status);
}

// Obradjuje ACK ili ERROR iz prijemne niti.
void AsyncHandleResponse(const ProtocolMessage& message)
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

    CompleteAsync(
        message.serviceId,
        message.requestId,
        status);
}

// Oslobadja zavrsene, istekle ili otkazane zahteve.
static void ReapPending(bool stopping)
{
    while (true)
    {
        AsyncPending* removed = nullptr;
        bool notify = false;
        int status = CLIENT_TIMEOUT;

        AcquireSRWLockExclusive(&g_asyncLock);

        AsyncPending** current = &g_inFlight;

        while (*current)
        {
            AsyncPending* p = *current;

            if (p->completed ||
                stopping ||
                GetTickCount64() >= p->deadline)
            {
                *current = p->next;

                removed = p;
                notify = !p->completed;

                if (stopping)
                    status = CLIENT_CONNECTION_LOST;

                --g_inFlightCount;

                break;
            }

            current = &p->next;
        }

        ReleaseSRWLockExclusive(&g_asyncLock);

        if (removed == nullptr)
            break;

        if (notify)
        {
            NotifyResult(
                removed->message.requestId,
                status);
        }

        CircularQueueFreeMessage(&removed->message);

        delete removed;
    }
}

// Prazni poruke koje jos nisu poslate.
static void FlushQueue()
{
    while (true)
    {
        QueueMessage message{};

        AcquireSRWLockExclusive(&g_asyncLock);

        bool found = TrackedDequeue(&message);

        ReleaseSRWLockExclusive(&g_asyncLock);

        if (!found)
            break;

        NotifyResult(
            message.requestId,
            CLIENT_CONNECTION_LOST);

        CircularQueueFreeMessage(&message);
    }
}

// Radna nit za asinhrono slanje.
static DWORD WINAPI TAsyncSend(LPVOID)
{
    HANDLE events[2] = { g_stop, g_items };

    while (true)
    {
        ReapPending(false);

        if (WaitForSingleObject(g_stop, 0) ==
            WAIT_OBJECT_0)
            break;

        AcquireSRWLockShared(&g_asyncLock);

        bool full = g_inFlightCount >= MAX_IN_FLIGHT;

        ReleaseSRWLockShared(&g_asyncLock);

        if (full)
        {
            WaitForSingleObject(g_stop, 10);
            continue;
        }

        DWORD result = WaitForMultipleObjects(
            2, events, FALSE, 100);

        if (result == WAIT_OBJECT_0)
            break;

        if (result == WAIT_TIMEOUT)
            continue;

        if (result != WAIT_OBJECT_0 + 1)
        {
            AsyncRequestStop();
            break;
        }

        QueueMessage queued{};
        AsyncPending* pending = new (std::nothrow) AsyncPending{};
        std::uint64_t generation = 0;

        AcquireSRWLockExclusive(&g_asyncLock);

        bool found = g_accepting && g_peerConnected &&
            TrackedDequeue(&queued);

        if (found && pending != nullptr)
        {
            generation = g_peerGeneration;

            pending->message = queued;
            pending->deadline = GetTickCount64() + ASYNC_TIMEOUT;
            pending->next = g_inFlight;

            g_inFlight = pending;
            ++g_inFlightCount;
        }

        ReleaseSRWLockExclusive(&g_asyncLock);

        if (!found)
        {
            delete pending;
            continue;
        }

        if (pending == nullptr)
        {
            NotifyResult(queued.requestId, CLIENT_INTERNAL_ERROR);
            CircularQueueFreeMessage(&queued);
            continue;
        }

        ProtocolMessage request{};

        request.type = MessageType::DATA_ASYNC;
        request.serviceId = queued.serviceId;
        request.requestId = queued.requestId;
        request.dataSize = queued.dataSize;
        request.data = queued.data;

        int sendStatus = g_send(request, generation, pending->deadline);
        if (sendStatus != CLIENT_OK)
        {
            CompleteAsync(
                queued.serviceId,
                queued.requestId,
                sendStatus);
        }
    }

    FlushQueue();
    ReapPending(true);

    return 0;
}

// Inicijalizuje red, semafor, stop event i radnu nit.
bool AsyncStart(AsyncSendFunction sendFunction)
{
    if (sendFunction == nullptr)
        return false;

    AcquireSRWLockExclusive(&g_asyncLock);

    if (g_thread != nullptr ||
        !CircularQueueInit(&g_queue))
    {
        ReleaseSRWLockExclusive(&g_asyncLock);
        return false;
    }

    g_metrics = {};
    g_traceStart = 0;

    g_items = CreateSemaphore(
        nullptr, 0, MAX_QUEUE_CAPACITY + 1, nullptr);

    g_stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);

    if (g_items != nullptr && g_stop != nullptr)
    {
        g_send = sendFunction;
        g_accepting = true;
        g_peerConnected = false;
        g_peerGeneration = 0;

        g_thread = CreateThread(
            nullptr, 0, TAsyncSend, nullptr, 0, nullptr);
    }

    bool success = g_thread != nullptr;

    if (!success)
    {
        g_accepting = false;

        if (g_items != nullptr)
            CloseHandle(g_items);

        if (g_stop != nullptr)
            CloseHandle(g_stop);

        g_items = nullptr;
        g_stop = nullptr;
        g_send = nullptr;

        CircularQueueDestroy(&g_queue);
    }

    ReleaseSRWLockExclusive(&g_asyncLock);

    return success;
}

// Kopira podatke u kruzni red i odmah vraca rezultat.
int AsyncEnqueue(
    int serviceId,
    std::uint32_t requestId,
    const void* data,
    std::uint32_t dataSize,
    std::uint64_t generation)
{
    AcquireSRWLockExclusive(&g_asyncLock);

    int result;

    if (!g_accepting || !g_peerConnected ||
        generation != g_peerGeneration)
    {
        result = CLIENT_CONNECTION_LOST;
    }
    else if (g_resultCallback == nullptr)
    {
        result = CLIENT_INVALID_ARGUMENT;
    }
    else if (g_queue.count >= MAX_QUEUE_CAPACITY ||
        g_queue.queuedBytes + dataSize > MAX_QUEUE_BYTES)
    {
        result = CLIENT_QUEUE_FULL;
    }
    else if (!TrackedEnqueue(serviceId, requestId, data, dataSize))
    {
        result = CLIENT_INTERNAL_ERROR;
    }
    else
    {
        if (!ReleaseSemaphore(g_items, 1, nullptr))
        {
            g_accepting = false;
            SetEvent(g_stop);
        }

        result = CLIENT_OK_QUEUED;
    }

    ReleaseSRWLockExclusive(&g_asyncLock);

    return result;
}

// Zaustavlja prihvatanje novih poruka.
void AsyncRequestStop()
{
    AcquireSRWLockExclusive(&g_asyncLock);

    g_accepting = false;
    g_peerConnected = false;

    if (g_stop != nullptr)
        SetEvent(g_stop);

    ReleaseSRWLockExclusive(&g_asyncLock);
}

// Ceka da se async nit uredno zavrsi.
void AsyncStopAndJoin()
{
    AsyncRequestStop();

    if (g_thread != nullptr)
        WaitForSingleObject(g_thread, INFINITE);
}

// Oslobadja sve resurse asinhronog modula.
void AsyncDestroy()
{
    AsyncStopAndJoin();

    AcquireSRWLockExclusive(&g_asyncLock);

    if (g_thread != nullptr)
        CloseHandle(g_thread);

    if (g_items != nullptr)
        CloseHandle(g_items);

    if (g_stop != nullptr)
        CloseHandle(g_stop);

    g_thread = nullptr;
    g_items = nullptr;
    g_stop = nullptr;
    g_send = nullptr;

    CircularQueueDestroy(&g_queue);

    ReleaseSRWLockExclusive(&g_asyncLock);
}