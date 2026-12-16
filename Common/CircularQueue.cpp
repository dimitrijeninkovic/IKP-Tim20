
#include "pch.h"
#include "CircularQueue.h"
#include <cstdlib>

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
