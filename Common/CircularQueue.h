
#pragma once

#include <stdint.h>
#include <stddef.h>

#define INITIAL_QUEUE_CAPACITY 16
#define MAX_QUEUE_CAPACITY 4096
#define MAX_QUEUE_BYTES (16 * 1024 * 1024)

// Jedna poruka u kruznom redu
struct QueueMessage
{
    int32_t serviceId;
    uint32_t requestId;
    uint32_t dataSize;
    unsigned char* data;
};

// Struktura kruznog reda
struct CircularQueue
{
    QueueMessage* messages;

    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t capacity;

    size_t queuedBytes;
};

// Inicijalizacija reda
bool CircularQueueInit(CircularQueue* queue);

// Oslobadjanje memorije
void CircularQueueDestroy(CircularQueue* queue);


bool CircularQueueEnqueue(
    CircularQueue* queue,
    int32_t serviceId,
    uint32_t requestId,
    const void* data,
    uint32_t dataSize
);

bool CircularQueueDequeue(
    CircularQueue* queue,
    QueueMessage* outMessage
);

void CircularQueueFreeMessage(QueueMessage* message);

