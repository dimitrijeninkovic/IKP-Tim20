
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

    std::cout << "ALL CIRCULAR QUEUE TESTS PASSED\n";

    return 0;
}
