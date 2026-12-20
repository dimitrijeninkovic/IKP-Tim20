#include "PeerConnection.h"
#include <cstdio>
#include <cstring>

static constexpr DWORD IO_TIMEOUT_MS = 2000;
static constexpr ULONGLONG HEARTBEAT_MS = 5000;
static constexpr ULONGLONG PEER_TIMEOUT_MS = 15000;
static constexpr DWORD RECONNECT_MS = 5000;

static bool IsRunning(PeerConnection* peer)
{
    return InterlockedCompareExchange(
        &peer->running, 0, 0) != 0;
}

static bool SetTimeouts(SOCKET s)
{
    DWORD timeout = IO_TIMEOUT_MS;

    return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0 &&
           setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0;
}

static void RetryDelay(PeerConnection* peer)
{
    for (DWORD elapsed = 0;
         elapsed < RECONNECT_MS && IsRunning(peer);
         elapsed += 100)
    {
        Sleep(100);
    }
}

// TCP povezivanje sa ogranicenim vremenom cekanja
static SOCKET ConnectLimited(
    const char* ip, uint16_t port)
{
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

    u_long nonBlocking = 1;

    if (ioctlsocket(s, FIONBIO, &nonBlocking) != 0)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    int result = connect(
        s, reinterpret_cast<sockaddr*>(&address),
        sizeof(address));

    bool connected = result == 0;

    if (!connected && WSAGetLastError() == WSAEWOULDBLOCK)
    {
        fd_set writeSet;
        fd_set errorSet;

        FD_ZERO(&writeSet);
        FD_ZERO(&errorSet);

        FD_SET(s, &writeSet);
        FD_SET(s, &errorSet);

        timeval timeout{};
        timeout.tv_sec = 2;

        int ready = select(
            0, nullptr, &writeSet, &errorSet, &timeout);

        if (ready > 0 && FD_ISSET(s, &writeSet))
        {
            int socketError = 0;
            int optionLength = sizeof(socketError);

            if (getsockopt(s, SOL_SOCKET, SO_ERROR,
                reinterpret_cast<char*>(&socketError),
                &optionLength) == 0 && socketError == 0)
            {
                connected = true;
            }
        }
    }

    if (!connected)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    nonBlocking = 0;

    if (ioctlsocket(s, FIONBIO, &nonBlocking) != 0)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }

    return s;
}

// Pocetno rukovanje izmedju replikatora
static bool PeerHandshake(SOCKET s, bool connector)
{
    ProtocolMessage hello{};
    hello.type = MessageType::HELLO;

    if (connector)
    {
        hello.status = 0;

        if (!ProtocolSend(s, hello))
            return false;

        ProtocolMessage response{};

        if (!ProtocolRecv(s, &response))
            return false;

        bool valid =
            response.type == MessageType::HELLO &&
            response.status == 1 &&
            response.dataSize == 0;

        ProtocolFree(&response);
        return valid;
    }

    ProtocolMessage request{};

    if (!ProtocolRecv(s, &request))
        return false;

    bool valid =
        request.type == MessageType::HELLO &&
        request.status == 0 &&
        request.dataSize == 0;

    ProtocolFree(&request);

    if (!valid)
        return false;

    hello.status = 1;
    return ProtocolSend(s, hello);
}

// Zastita slanja cele poruke preko deljenog soketa
bool PeerSend(
    PeerConnection* peer,
    const ProtocolMessage& message, uint64_t expectedSession)
{
    if (peer == nullptr)
        return false;

    EnterCriticalSection(&peer->sendLock);

    bool success = peer->peerSocket != INVALID_SOCKET &&
        (!expectedSession || expectedSession == peer->generation);
    if (success && !ProtocolSend(peer->peerSocket, message))
    {
        shutdown(peer->peerSocket, SD_BOTH);
        success = false;
    }

    LeaveCriticalSection(&peer->sendLock);
    return success;
}

// Only TPeerRecv closes the socket. PeerStop can interrupt the blocking
// handshake, while PeerSend can only see a fully negotiated session.
static bool OpenSession(PeerConnection* peer, SOCKET s)
{
    EnterCriticalSection(&peer->sendLock);
    if (!IsRunning(peer))
    {
        LeaveCriticalSection(&peer->sendLock);
        return false;
    }
    peer->handshakeSocket = s;
    LeaveCriticalSection(&peer->sendLock);

    bool ready = SetTimeouts(s) && PeerHandshake(s, peer->connector);

    EnterCriticalSection(&peer->sendLock);
    peer->handshakeSocket = INVALID_SOCKET;
    ready = ready && IsRunning(peer);
    if (ready)
    {
        peer->peerSocket = s;
        ++peer->generation;
    }
    LeaveCriticalSection(&peer->sendLock);
    return ready;
}

static void PeerSession(PeerConnection* peer, SOCKET s)
{
    OnPeerState(peer->server, peer->generation);
    std::printf("[PEER] Veza uspostavljena.\n");

    ULONGLONG lastPing = GetTickCount64();
    ULONGLONG lastPong = lastPing;

    uint32_t pingId = 0;
    // Bounded outstanding requests; expiry prevents stale/replayed replies
    // from keeping a dead session alive. State is reset on reconnect.
    struct PendingPing { uint32_t id; ULONGLONG sent; bool active; };
    PendingPing pending[4]{};
    unsigned nextPing = 0;

    while (IsRunning(peer))
    {
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG deadline = lastPong + PEER_TIMEOUT_MS;

        if (now >= deadline)
            break;

        if (now - lastPing >= HEARTBEAT_MS)
        {
            ProtocolMessage ping{};
            ping.type = MessageType::HEARTBEAT;
            ping.status = 0;
            ping.requestId = ++pingId;

            if (!PeerSend(peer, ping))
                break;

            pending[nextPing] = { ping.requestId, now, true };
            nextPing = (nextPing + 1) % 4;
            lastPing = now;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(s, &readSet);

        const auto beforeWait = GetTickCount64();
        if (beforeWait >= deadline)
            break;
        const auto remaining = deadline - beforeWait;
        timeval timeout{};
        timeout.tv_usec = static_cast<long>(remaining < 200 ? remaining : 200) * 1000;

        int ready = select(
            0, &readSet, nullptr, nullptr, &timeout);

        if (ready == SOCKET_ERROR)
            break;

        if (ready == 0)
            continue;

        ProtocolMessage message{};

        if (!ProtocolRecvUntil(s, &message, deadline, IO_TIMEOUT_MS))
            break;

        const ULONGLONG received = GetTickCount64();
        if (received >= deadline)
        {
            ProtocolFree(&message);
            break;
        }

        bool valid = true;

        if (message.type == MessageType::HEARTBEAT && message.dataSize == 0)
        {
            if (message.status == 0)
            {
                ProtocolMessage pong{};
                pong.type = MessageType::HEARTBEAT;
                pong.status = 1;
                pong.requestId = message.requestId;

                valid = PeerSend(peer, pong);
            }
            else if (message.status == 1)
            {
                for (auto& ping : pending)
                {
                    if (ping.active && ping.id == message.requestId &&
                        received - ping.sent < PEER_TIMEOUT_MS)
                    {
                        ping.active = false;
                        lastPong = received;
                        std::printf("[PEER] Heartbeat OK.\n");
                        break;
                    }
                }
            }
            else
            {
                valid = false;
            }
        }
        else if (message.type == MessageType::DATA_SYNC ||
                 message.type == MessageType::DATA_ASYNC ||
                 message.type == MessageType::ACK ||
                 message.type == MessageType::ERROR_RESPONSE)
        {
            OnPeerFrame(peer->server, message);
        }
        else valid = false;

        ProtocolFree(&message);

        if (!valid)
            break;
    }

    if (IsRunning(peer) && GetTickCount64() - lastPong >= PEER_TIMEOUT_MS)
        std::printf("[PEER] Heartbeat timeout.\n");

    EnterCriticalSection(&peer->sendLock);
    peer->peerSocket = INVALID_SOCKET;
    shutdown(s, SD_BOTH);
    closesocket(s);

    LeaveCriticalSection(&peer->sendLock);

    OnPeerState(peer->server, 0);
    std::printf("[PEER] Veza prekinuta.\n");
}

// TPeerRecv - nit za peer komunikaciju
static DWORD WINAPI TPeerRecv(LPVOID param)
{
    PeerConnection* peer =
        static_cast<PeerConnection*>(param);

    while (IsRunning(peer))
    {
        SOCKET s = INVALID_SOCKET;

        if (peer->connector)
        {
            s = ConnectLimited(
                peer->peerIp, peer->peerPort);

            if (s == INVALID_SOCKET)
            {
                RetryDelay(peer);
                continue;
            }
        }
        else
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(peer->listenSocket, &readSet);

            timeval timeout{};
            timeout.tv_usec = 200000;

            int ready = select(
                0, &readSet, nullptr, nullptr, &timeout);

            if (ready == SOCKET_ERROR)
                break;

            if (ready == 0)
                continue;

            s = accept(
                peer->listenSocket, nullptr, nullptr);

            if (s == INVALID_SOCKET)
                continue;
        }

        if (!OpenSession(peer, s))
        {
            closesocket(s);
            if (!IsRunning(peer)) break;
            std::printf("[PEER] HELLO neuspesan.\n");

            if (peer->connector)
                RetryDelay(peer);

            continue;
        }

        PeerSession(peer, s);

        if (peer->connector && IsRunning(peer))
        {
            std::printf(
                "[PEER] Ponovni pokusaj povezivanja.\n");
            RetryDelay(peer);
        }
    }

    return 0;
}

bool PeerStart(
    PeerConnection* peer,
    bool connector,
    const char* peerIp,
    uint16_t peerPort)
{
    if (peer == nullptr || peerIp == nullptr ||
        peerPort == 0)
        return false;

    peer->connector = connector;
    peer->peerPort = peerPort;

    strncpy_s(
        peer->peerIp, sizeof(peer->peerIp),
        peerIp, _TRUNCATE);

    InitializeCriticalSection(&peer->sendLock);

    if (!connector)
    {
        peer->listenSocket = TcpListen(peerPort);

        if (peer->listenSocket == INVALID_SOCKET)
        {
            DeleteCriticalSection(&peer->sendLock);
            return false;
        }
    }

    InterlockedExchange(&peer->running, 1);

    peer->thread = CreateThread(
        nullptr, 0, TPeerRecv, peer, 0, nullptr);

    if (peer->thread == nullptr)
    {
        InterlockedExchange(&peer->running, 0);

        if (peer->listenSocket != INVALID_SOCKET)
        {
            closesocket(peer->listenSocket);
            peer->listenSocket = INVALID_SOCKET;
        }

        DeleteCriticalSection(&peer->sendLock);
        return false;
    }

    return true;
}

void PeerStop(PeerConnection* peer)
{
    if (peer == nullptr || peer->thread == nullptr)
        return;

    EnterCriticalSection(&peer->sendLock);
    InterlockedExchange(&peer->running, 0);

    if (peer->handshakeSocket != INVALID_SOCKET)
        shutdown(peer->handshakeSocket, SD_BOTH);
    if (peer->peerSocket != INVALID_SOCKET)
        shutdown(peer->peerSocket, SD_BOTH);

    LeaveCriticalSection(&peer->sendLock);

    WaitForSingleObject(peer->thread, INFINITE);
    CloseHandle(peer->thread);
    peer->thread = nullptr;

    if (peer->listenSocket != INVALID_SOCKET)
    {
        closesocket(peer->listenSocket);
        peer->listenSocket = INVALID_SOCKET;
    }

    DeleteCriticalSection(&peer->sendLock);
}
