#include "pch.h"
#include "HashMap.h"
#include <cstdlib>

static size_t HashIndex(int32_t key, size_t capacity)
{
    uint32_t hash = static_cast<uint32_t>(key);
    hash *= 2654435761u;
    return static_cast<size_t>(hash) % capacity;
}

static bool HashMapResize(HashMap* map, size_t newCapacity)
{
    if (map == nullptr || map->buckets == nullptr ||
        newCapacity <= map->bucketCount)
        return false;

    HashMapNode** newBuckets =
        static_cast<HashMapNode**>(
            std::calloc(newCapacity, sizeof(HashMapNode*))
        );

    if (newBuckets == nullptr)
        return false;

    for (size_t i = 0; i < map->bucketCount; i++)
    {
        HashMapNode* current = map->buckets[i];

        while (current != nullptr)
        {
            HashMapNode* next = current->next;

            size_t index =
                HashIndex(current->serviceId, newCapacity);

            current->next = newBuckets[index];
            newBuckets[index] = current;

            current = next;
        }
    }

    std::free(map->buckets);
    map->buckets = newBuckets;
    map->bucketCount = newCapacity;

    return true;
}

bool HashMapInit(HashMap* map)
{
    if (map == nullptr || map->buckets != nullptr)
        return false;

    map->buckets = static_cast<HashMapNode**>(
        std::calloc(
            HASHMAP_INITIAL_CAPACITY,
            sizeof(HashMapNode*)
        )
    );

    if (map->buckets == nullptr)
        return false;

    map->bucketCount = HASHMAP_INITIAL_CAPACITY;
    map->count = 0;

    return true;
}

bool HashMapInsert(
    HashMap* map,
    int32_t serviceId,
    SOCKET socket)
{
    if (map == nullptr || map->buckets == nullptr ||
        socket == INVALID_SOCKET)
        return false;

    size_t index = HashIndex(serviceId, map->bucketCount);

    HashMapNode* current = map->buckets[index];

    while (current != nullptr)
    {
        if (current->serviceId == serviceId)
            return false;

        current = current->next;
    }

    HashMapNode* node =
        static_cast<HashMapNode*>(std::malloc(sizeof(HashMapNode)));

    if (node == nullptr)
        return false;

    // Povecavanje kada popunjenost predje 75%.
    if ((map->count + 1) * 4 > map->bucketCount * 3)
    {
        if (!HashMapResize(map, map->bucketCount * 2))
        {
            std::free(node);
            return false;
        }
    }

    index = HashIndex(serviceId, map->bucketCount);

    node->serviceId = serviceId;
    node->socket = socket;
    node->next = map->buckets[index];

    map->buckets[index] = node;
    map->count++;

    return true;
}

bool HashMapFind(
    const HashMap* map,
    int32_t serviceId,
    SOCKET* outSocket)
{
    if (map == nullptr || map->buckets == nullptr ||
        outSocket == nullptr)
        return false;

    size_t index = HashIndex(serviceId, map->bucketCount);
    HashMapNode* current = map->buckets[index];

    while (current != nullptr)
    {
        if (current->serviceId == serviceId)
        {
            *outSocket = current->socket;
            return true;
        }

        current = current->next;
    }

    return false;
}

bool HashMapRemove(HashMap* map, int32_t serviceId)
{
    if (map == nullptr || map->buckets == nullptr)
        return false;

    size_t index = HashIndex(serviceId, map->bucketCount);

    HashMapNode** current = &map->buckets[index];

    while (*current != nullptr)
    {
        if ((*current)->serviceId == serviceId)
        {
            HashMapNode* removed = *current;
            *current = removed->next;

            std::free(removed);
            map->count--;

            return true;
        }

        current = &((*current)->next);
    }

    return false;
}

void HashMapDestroy(HashMap* map)
{
    if (map == nullptr)
        return;

    if (map->buckets != nullptr)
    {
        for (size_t i = 0; i < map->bucketCount; i++)
        {
            HashMapNode* current = map->buckets[i];

            while (current != nullptr)
            {
                HashMapNode* next = current->next;
                std::free(current);
                current = next;
            }
        }

        std::free(map->buckets);
    }

    map->buckets = nullptr;
    map->bucketCount = 0;
    map->count = 0;
}
