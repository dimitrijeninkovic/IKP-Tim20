#pragma once
#include <cstdint>

struct ClientContext;
enum class Direction { ToPeer, ToClient };

struct Pending
{
    Direction direction;
    int32_t service;
    uint32_t request;
    uint32_t forwarded;
    ClientContext* client;
    uint64_t session;
    uint64_t deadline;
    Pending* next = nullptr;
};

// Protected by registryLock so lookup, ownership and insertion are atomic.
// The handler drains its entries before releasing the client.
struct PendingTable
{
    static constexpr unsigned Capacity = 1024;
    Pending* buckets[Capacity]{};

    // Monotone IDs per routing bucket prevent late replies from matching
    // a reused request after timeout, re-registration or peer reconnect.
    uint32_t lastId[2][Capacity]{};
    uint32_t AllocateId(Direction direction, int32_t service, uint32_t request);
    Pending** Find(Direction direction, int32_t service, uint32_t request,
                   bool byForwardedId = false);
    bool Insert(const Pending& item);
    Pending* Extract(ClientContext* client, uint64_t session, uint64_t now);
    static Pending* Take(Pending** slot);
};
