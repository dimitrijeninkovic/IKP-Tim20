#pragma once
#include <cstdint>

struct ClientContext;
enum class Direction { ToPeer, ToClient };

struct Pending
{
    Direction direction;
    int32_t service;
    uint32_t request;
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

    Pending** Find(Direction direction, int32_t service, uint32_t request);
    bool Insert(const Pending& item);
    Pending* Extract(ClientContext* client, uint64_t session, uint64_t now);
    static Pending* Take(Pending** slot);
};
