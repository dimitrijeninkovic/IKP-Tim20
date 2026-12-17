#include "PendingTable.h"
#include <new>

Pending** PendingTable::Find(Direction direction, int32_t service, uint32_t request)
{
    unsigned hash = static_cast<unsigned>(service) * 2654435761u ^ request;
    Pending** slot = &buckets[hash % Capacity];
    while (*slot && ((*slot)->service != service || (*slot)->request != request ||
                     (*slot)->direction != direction))
        slot = &(*slot)->next;
    return slot;
}

bool PendingTable::Insert(const Pending& item)
{
    Pending** slot = Find(item.direction, item.service, item.request);
    if (*slot) return false;
    *slot = new (std::nothrow) Pending(item);
    return *slot != nullptr;
}

Pending* PendingTable::Take(Pending** slot)
{
    Pending* item = *slot;
    *slot = item->next;
    item->next = nullptr;
    return item;
}

// Detach a batch before notifying anyone. Zero disables a selector.
Pending* PendingTable::Extract(ClientContext* client, uint64_t session, uint64_t now)
{
    Pending* result = nullptr;
    for (auto& bucket : buckets)
    {
        Pending** slot = &bucket;
        while (*slot)
        {
            Pending* item = *slot;
            if (item->client == client || item->session == session || item->deadline <= now)
            {
                Take(slot);
                item->next = result;
                result = item;
            }
            else slot = &item->next;
        }
    }
    return result;
}
