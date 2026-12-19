
#include <iostream>
#include <cstdint>
#include <cstring>
#include "../Common/CircularQueue.h"

#define CHECK(condition)                                      \
    do {                                                      \
        if (!(condition)) {                                   \
            std::cerr << "FAILED: " << #condition             \
                      << " at line " << __LINE__ << "\n";      \
            return 1;                                         \
        }                                                     \
    } while (0)

int main()
{
    CircularQueue queue{};

    CHECK(CircularQueueInit(&queue));
    CHECK(queue.capacity == 16);
    CHECK(queue.count == 0);

    // Ubacivanje 4096 poruka i automatsko prosirivanje
    for (uint32_t i = 0; i < 4096; i++)
    {
        uint32_t value = i;

        CHECK(CircularQueueEnqueue(
            &queue, 5, i, &value, sizeof(value)
        ));
    }

    CHECK(queue.count == 4096);
    CHECK(queue.capacity == 4096);

    // Red je dostigao maksimalni kapacitet
    uint32_t extra = 9999;
    CHECK(!CircularQueueEnqueue(
        &queue, 5, 9999, &extra, sizeof(extra)
    ));

    // FIFO redosled i automatsko smanjivanje
    for (uint32_t i = 0; i < 4096; i++)
    {
        QueueMessage message{};

        CHECK(CircularQueueDequeue(&queue, &message));
        CHECK(message.requestId == i);
        CHECK(message.serviceId == 5);

        uint32_t received = 0;
        std::memcpy(&received, message.data, sizeof(received));

        CHECK(received == i);

        CircularQueueFreeMessage(&message);
    }

    CHECK(queue.count == 0);
    CHECK(queue.capacity == INITIAL_QUEUE_CAPACITY);
    CHECK(queue.queuedBytes == 0);

    // Provera kopiranja podataka
    unsigned char original[3] = { 1, 2, 3 };

    CHECK(CircularQueueEnqueue(
        &queue, 8, 100, original, sizeof(original)
    ));

    original[0] = 99;

    QueueMessage receivedMessage{};
    CHECK(CircularQueueDequeue(&queue, &receivedMessage));
    CHECK(receivedMessage.data[0] == 1);

    CircularQueueFreeMessage(&receivedMessage);

    // Neispravni parametri
    CHECK(!CircularQueueEnqueue(
        &queue, 5, 1, nullptr, 10
    ));

    unsigned char value = 1;
    CHECK(!CircularQueueEnqueue(
        &queue, 5, 1, &value, 65537
    ));

    CHECK(!CircularQueueDequeue(&queue, &receivedMessage));

    CircularQueueDestroy(&queue);

    CHECK(queue.messages == nullptr);
    CHECK(queue.capacity == 0);

    // Prelom indeksa na kraju niza: rast dok je head razlicit od 0.
    CHECK(CircularQueueInit(&queue));
    CHECK(!CircularQueueInit(&queue));

    for (uint32_t i = 0; i < 16; ++i)
        CHECK(CircularQueueEnqueue(&queue, 5, i, &i, sizeof(i)));

    for (uint32_t i = 0; i < 8; ++i)
    {
        CHECK(CircularQueueDequeue(&queue, &receivedMessage));
        CHECK(receivedMessage.requestId == i);
        CircularQueueFreeMessage(&receivedMessage);
    }

    for (uint32_t i = 16; i < 24; ++i)
        CHECK(CircularQueueEnqueue(&queue, 5, i, &i, sizeof(i)));

    CHECK(queue.capacity == 16 && queue.count == 16);
    CHECK(queue.head == 8 && queue.tail == 8);
    uint32_t last = 24;
    CHECK(CircularQueueEnqueue(&queue, 5, last, &last, sizeof(last)));
    CHECK(queue.capacity == 32 && queue.count == 17);

    for (uint32_t i = 8; i <= 24; ++i)
    {
        CHECK(CircularQueueDequeue(&queue, &receivedMessage));
        CHECK(receivedMessage.requestId == i);
        CHECK(receivedMessage.serviceId == 5);
        CHECK(receivedMessage.dataSize == sizeof(i));
        uint32_t actual = 0;
        std::memcpy(&actual, receivedMessage.data, sizeof(actual));
        CHECK(actual == i);
        CircularQueueFreeMessage(&receivedMessage);

        if (i == 16)
            CHECK(queue.count == 8 && queue.capacity == 32);
        if (i == 17)
            CHECK(queue.count == 7 && queue.capacity == 16);
    }
    CHECK(queue.count == 0 && queue.queuedBytes == 0);
    std::cout << "PASS: wraparound, FIFO and strict shrink threshold\n";

    // Limit bajtova nezavisan od limita broja poruka.
    unsigned char large[65536]{};
    const uint32_t fullBlocks = MAX_QUEUE_BYTES / sizeof(large);
    for (uint32_t i = 0; i < fullBlocks - 1; ++i)
        CHECK(CircularQueueEnqueue(&queue, 5, i, large, sizeof(large)));

    CHECK(CircularQueueEnqueue(&queue, 5, fullBlocks - 1,
        large, sizeof(large) - 1));
    CHECK(queue.queuedBytes == MAX_QUEUE_BYTES - 1);
    CHECK(CircularQueueEnqueue(&queue, 5, fullBlocks, &value, 1));
    CHECK(queue.queuedBytes == MAX_QUEUE_BYTES);
    CHECK(queue.count < queue.capacity);

    const uint32_t countBefore = queue.count;
    const uint32_t capacityBefore = queue.capacity;
    CHECK(!CircularQueueEnqueue(&queue, 5, 9999, &value, 1));
    CHECK(queue.count == countBefore && queue.capacity == capacityBefore);
    CHECK(queue.queuedBytes == MAX_QUEUE_BYTES);

    CHECK(CircularQueueDequeue(&queue, &receivedMessage));
    CHECK(receivedMessage.dataSize == sizeof(large));
    CircularQueueFreeMessage(&receivedMessage);
    CHECK(queue.queuedBytes == MAX_QUEUE_BYTES - sizeof(large));
    CHECK(CircularQueueEnqueue(&queue, 5, 10000, large, sizeof(large)));
    CHECK(queue.queuedBytes == MAX_QUEUE_BYTES);
    std::cout << "PASS: 16 MiB queue byte limit and recovery\n";

    // Oslobadjanje i ponovna inicijalizacija nepraznog reda.
    CircularQueueDestroy(&queue);
    CHECK(queue.messages == nullptr && queue.capacity == 0);
    CHECK(queue.count == 0 && queue.queuedBytes == 0);
    CHECK(queue.head == 0 && queue.tail == 0);
    CircularQueueDestroy(&queue);
    CHECK(CircularQueueInit(&queue));

    // Dozvoljena prazna poruka ne zahteva alokaciju payload-a.
    CHECK(CircularQueueEnqueue(&queue, 5, 1, nullptr, 0));
    CHECK(queue.count == 1 && queue.queuedBytes == 0);
    CHECK(CircularQueueDequeue(&queue, &receivedMessage));
    CHECK(receivedMessage.requestId == 1);
    CHECK(receivedMessage.dataSize == 0 && receivedMessage.data == nullptr);
    CircularQueueFreeMessage(&receivedMessage);
    CHECK(queue.count == 0 && queue.queuedBytes == 0);
    CircularQueueDestroy(&queue);
    std::cout << "PASS: destroy, reinit and zero-size payload\n";

    std::cout << "ALL CIRCULAR QUEUE TESTS PASSED\n";

    return 0;
}
