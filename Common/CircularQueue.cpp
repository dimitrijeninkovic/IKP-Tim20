
#include "pch.h"
#include "CircularQueue.h"
#include <cstdlib>
#include <cstring>


static bool CircularQueueResize(CircularQueue* queue, uint32_t newCapacity)
{
    if (queue == nullptr || queue->messages == nullptr)
        return false;

    if (newCapacity < INITIAL_QUEUE_CAPACITY ||
        newCapacity > MAX_QUEUE_CAPACITY ||
        newCapacity < queue->count)
        return false;

    if (newCapacity == queue->capacity)
        return true;

    QueueMessage* newMessages = static_cast<QueueMessage*>(
        std::calloc(newCapacity, sizeof(QueueMessage))
        );

    if (newMessages == nullptr)
        return false;

    for (uint32_t i = 0; i < queue->count; i++)
    {
        uint32_t oldIndex = (queue->head + i) % queue->capacity;
        newMessages[i] = queue->messages[oldIndex];
    }

    std::free(queue->messages);

    queue->messages = newMessages;
    queue->capacity = newCapacity;
    queue->head = 0;
    queue->tail = queue->count % newCapacity;

    return true;
}

bool CircularQueueInit(CircularQueue* queue)
{
    if (queue == nullptr || queue->messages != nullptr)
        return false;

    QueueMessage* messages = static_cast<QueueMessage*>(
        std::calloc(INITIAL_QUEUE_CAPACITY, sizeof(QueueMessage))
        );

    if (messages == nullptr)
        return false;

    queue->messages = messages;
    queue->head = 0;
    queue->tail = 0;
    queue->count = 0;
    queue->capacity = INITIAL_QUEUE_CAPACITY;
    queue->queuedBytes = 0;

    return true;
}

void CircularQueueDestroy(CircularQueue* queue)
{
    if (queue == nullptr)
        return;

    if (queue->messages != nullptr && queue->capacity > 0)
    {
        for (uint32_t i = 0; i < queue->count; i++)
        {
            uint32_t index = (queue->head + i) % queue->capacity;
            std::free(queue->messages[index].data);
        }
    }

    std::free(queue->messages);

    queue->messages = nullptr;
    queue->head = 0;
    queue->tail = 0;
    queue->count = 0;
    queue->capacity = 0;
    queue->queuedBytes = 0;
}



bool CircularQueueEnqueue(
    CircularQueue* queue,
    int32_t serviceId,
    uint32_t requestId,
    const void* data,
    uint32_t dataSize)
{
    if (queue == nullptr || queue->messages == nullptr)
        return false;

    if (dataSize > 64u * 1024u)
        return false;

    if (dataSize > 0 && data == nullptr)
        return false;

    if (queue->queuedBytes > MAX_QUEUE_BYTES - dataSize)
        return false;

    if (queue->count == queue->capacity)
    {
        if (queue->capacity >= MAX_QUEUE_CAPACITY)
            return false;

        if (!CircularQueueResize(queue, queue->capacity * 2))
            return false;
    }

    unsigned char* copy = nullptr;

    if (dataSize > 0)
    {
        copy = static_cast<unsigned char*>(std::malloc(dataSize));

        if (copy == nullptr)
            return false;

        std::memcpy(copy, data, dataSize);
    }

    QueueMessage* message = &queue->messages[queue->tail];

    message->serviceId = serviceId;
    message->requestId = requestId;
    message->dataSize = dataSize;
    message->data = copy;

    queue->tail = (queue->tail + 1) % queue->capacity;
    queue->count++;
    queue->queuedBytes += dataSize;

    return true;
}



bool CircularQueueDequeue(
    CircularQueue* queue,
    QueueMessage* outMessage)
{
    if (queue == nullptr || outMessage == nullptr)
        return false;

    if (queue->messages == nullptr || queue->count == 0)
        return false;

    *outMessage = queue->messages[queue->head];

    queue->messages[queue->head] = {};

    queue->head = (queue->head + 1) % queue->capacity;
    queue->count--;
    queue->queuedBytes -= outMessage->dataSize;

    if (queue->count == 0)
    {
        queue->head = 0;
        queue->tail = 0;
    }

    if (queue->capacity > INITIAL_QUEUE_CAPACITY &&
        queue->count < queue->capacity / 4)
    {
        CircularQueueResize(queue, queue->capacity / 2);
    }

    return true;
}


void CircularQueueFreeMessage(QueueMessage* message)
{
    if (message == nullptr)
        return;

    std::free(message->data);
    *message = {};
}

