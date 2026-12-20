#include "../Replikator/PendingTable.h"
#include <cstdio>
#include <cstdlib>

// The table uses client identity only. No threads or sockets are needed here.
struct ClientContext {};
static ClientContext alice, bob;
using enum Direction;

static void Check(bool condition, const char* expression, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL at line %d: %s\n", line, expression);
        std::exit(EXIT_FAILURE);
    }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

static unsigned Dispose(Pending* list)
{
    unsigned count = 0;
    while (list)
    {
        Pending* item = PendingTable::Take(&list);
        CHECK(item->next == nullptr);
        delete item;
        ++count;
    }
    return count;
}

static void CheckEmpty(PendingTable& table)
{
    for (auto bucket : table.buckets)
        CHECK(bucket == nullptr);
}

static void TestKeysAndCollisions()
{
    PendingTable table;
    constexpr int32_t other = 5 + PendingTable::Capacity;
    CHECK(table.Insert({ToPeer, 5, 10, 20, &alice, 1, 100}));
    CHECK(!table.Insert({ToPeer, 5, 10, 21, &bob, 1, 101}));
    CHECK(!table.Insert({ToPeer, 5, 11, 20, &bob, 1, 101}));
    CHECK(table.Insert({ToClient, 5, 10, 20, &bob, 1, 102}));
    CHECK(table.Insert({ToPeer, other, 10, 20, &bob, 1, 103}));
    CHECK(table.Insert({ToPeer, 5, 20, 30, &alice, 1, 104}));
    CHECK((*table.Find(ToPeer, 5, 20))->forwarded == 30);
    CHECK((*table.Find(ToPeer, 5, 20, true))->request == 10);
    CHECK(*table.Find(ToPeer, 5, 10, true) == nullptr);
    Pending* ack = PendingTable::Take(table.Find(ToClient, 5, 20, true));
    CHECK(ack && !ack->next && ack->client == &bob && ack->deadline == 102);
    delete ack;
    CHECK(PendingTable::Take(table.Find(ToClient, 5, 20, true)) == nullptr);
    CHECK((*table.Find(ToPeer, other, 10))->deadline == 103);
    CHECK((*table.Find(ToPeer, 5, 10))->client == &alice);
    CHECK(Dispose(table.Extract(nullptr, 1, 0)) == 3);
    CheckEmpty(table);
}

static void TestIdReuseAndWrap()
{
    PendingTable table;
    CHECK(table.AllocateId(ToPeer, 7, 1) == 1);
    CHECK(table.Insert({ToPeer, 7, 1, 1, &alice, 1, 100}));
    CHECK(table.AllocateId(ToClient, 7, 1) == 1);
    CHECK(table.AllocateId(ToPeer, 7, UINT32_MAX) == UINT32_MAX);
    CHECK(table.AllocateId(ToPeer, 7, 0) == 2); // skip zero and a live ID
    CHECK(Dispose(table.Extract(nullptr, 1, 0)) == 1);
    const uint32_t next = table.AllocateId(ToPeer, 7, 1);
    CHECK(next == 3);
    CHECK(table.Insert({ToPeer, 7, 1, next, &bob, 2, 200}));
    CHECK(*table.Find(ToPeer, 7, 1, true) == nullptr); // late ACK
    CHECK(Dispose(table.Extract(&bob, 0, 0)) == 1);
    CheckEmpty(table);
}

static void TestSelectiveCleanup()
{
    PendingTable table;
    CHECK(table.Insert({ToPeer, 4, 1, 1, &alice, 1, 200}));
    CHECK(table.Insert({ToClient, 4, 1, 1, &alice, 2, 201}));
    CHECK(table.Insert({ToPeer, 4, 2, 2, &bob, 1, 202}));
    CHECK(table.Insert({ToClient, 4, 2, 2, &bob, 2, 203}));
    CHECK(!table.Extract(nullptr, 0, 199));
    CHECK(Dispose(table.Extract(nullptr, 0, 200)) == 1);
    CHECK(!*table.Find(ToPeer, 4, 1));
    CHECK(Dispose(table.Extract(&alice, 0, 0)) == 1);
    CHECK(!*table.Find(ToClient, 4, 1));
    CHECK(Dispose(table.Extract(nullptr, 1, 0)) == 1);
    CHECK(!*table.Find(ToPeer, 4, 2));
    CHECK((*table.Find(ToClient, 4, 2))->client == &bob);
    CHECK(Dispose(table.Extract(&bob, 2, 203)) == 1);
    CHECK(!table.Extract(&bob, 2, 203));
    CheckEmpty(table);
}

static void TestDisabledSelectors()
{
    PendingTable table;
    CHECK(table.Insert({ToClient, 9, 1, 1, nullptr, 0, 0}));
    CHECK(!table.Extract(nullptr, 0, 0));
    CHECK(Dispose(table.Extract(nullptr, 0, 1)) == 1);
    CheckEmpty(table);
}

static void TestBatch()
{
    PendingTable table;
    for (int i = 1; i <= 10000; ++i)
    {
        const uint32_t id = table.AllocateId(ToPeer, i, 1);
        CHECK(table.Insert({ToPeer, i, 1, id, i % 2 ? &alice : &bob, 3, 300}));
    }
    CHECK(Dispose(table.Extract(&alice, 0, 0)) == 5000);
    for (int i = 2; i <= 10000; i += 2)
        CHECK((*table.Find(ToPeer, i, 1))->client == &bob);
    CHECK(Dispose(table.Extract(nullptr, 3, 0)) == 5000);
    CheckEmpty(table);
}

int main()
{
    TestKeysAndCollisions();
    TestIdReuseAndWrap();
    TestSelectiveCleanup();
    TestDisabledSelectors();
    TestBatch();
    std::puts("PASS: PendingTable (5 groups, including 10000 concurrent entries)");
}
