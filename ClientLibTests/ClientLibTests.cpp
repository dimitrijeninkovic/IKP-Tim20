#include <iostream>
#include <string>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <thread>
#include <sstream>
#include <new>

#include "../ClientLib/ClientLib.h"

using Clock = std::chrono::steady_clock;

static constexpr std::uint32_t BATCH_MAGIC = 0x494B5032;

struct BatchHeader
{
    std::uint32_t magic;
    std::uint32_t sequence;
    std::uint32_t total;
    std::uint32_t size;
};

static_assert(sizeof(BatchHeader) == 16);

static std::atomic<int> g_asyncOk{ 0 };
static std::atomic<int> g_asyncFailed{ 0 };
static std::atomic<int> g_asyncLost{ 0 };
static std::atomic<int> g_receiveDelayMs{ 0 };

static std::atomic<int> g_received{ 0 };
static std::atomic<int> g_invalid{ 0 };
static std::atomic<int> g_orderErrors{ 0 };

static std::atomic<std::uint32_t> g_expectedSequence{ 1 };

static std::atomic<bool> g_batchRunning{ false };

static int g_asyncAccepted = 0;

// Callback za primljene podatke.
void ReceiveData(void* data, int dataSize)
{
    int delay = g_receiveDelayMs.load();

    if (delay > 0)
    {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(delay));
    }

    if (dataSize >= static_cast<int>(sizeof(BatchHeader)))
    {
        BatchHeader header{};

        std::memcpy(&header, data, sizeof(header));

        if (header.magic == BATCH_MAGIC)
        {
            ++g_received;

            bool valid =
                header.size == static_cast<std::uint32_t>(dataSize) &&
                header.sequence > 0 &&
                header.sequence <= header.total;

            if (valid)
            {
                const unsigned char* bytes =
                    static_cast<const unsigned char*>(data);

                unsigned char expected =
                    static_cast<unsigned char>(
                        header.sequence % 251);

                for (int i = sizeof(BatchHeader); i < dataSize; i++)
                {
                    if (bytes[i] != expected)
                    {
                        valid = false;
                        break;
                    }
                }
            }

            if (!valid)
                ++g_invalid;

            if (header.sequence != g_expectedSequence.load())
                ++g_orderErrors;

            g_expectedSequence.store(header.sequence + 1);

            return;
        }
    }

    std::cout << "\n[RECEIVED] ";

    if (dataSize > 0)
    {
        std::cout.write(
            static_cast<const char*>(data),
            dataSize);
    }

    std::cout << "\n";
}

// Callback za asinhrone rezultate.
void OnAsyncResult(std::uint32_t requestId, int status)
{
    if (status == CLIENT_OK)
        ++g_asyncOk;
    else
    {
        if (status == CLIENT_CONNECTION_LOST)
            ++g_asyncLost;

        ++g_asyncFailed;
    }

    if (!g_batchRunning.load())
    {
        std::cout << "\n[ASYNC RESULT] Request "
            << requestId
            << ", status: "
            << status
            << "\n";
    }
}

void ShowStats()
{
    std::cout << "\n--- RECEIVER STATISTICS ---\n";
    std::cout << "Received: " << g_received.load() << "\n";
    std::cout << "Invalid payloads: " << g_invalid.load() << "\n";
    std::cout << "Order errors: " << g_orderErrors.load() << "\n";
}

void ResetStats()
{
    g_received.store(0);
    g_invalid.store(0);
    g_orderErrors.store(0);
    g_expectedSequence.store(1);

    std::cout << "Receiver statistics reset.\n";
}

// Automatsko slanje veceg broja poruka.
void RunBatch(int mode, int count, int dataSize)
{
    if (count <= 0 || count > 10000 ||
        dataSize < static_cast<int>(sizeof(BatchHeader)) ||
        dataSize > 65536)
    {
        std::cout << "Invalid batch arguments.\n";
        return;
    }

    if (g_asyncAccepted !=
        g_asyncOk.load() + g_asyncFailed.load())
    {
        std::cout << "Wait for previous async results.\n";
        return;
    }

    unsigned char* buffer =
        new (std::nothrow) unsigned char[dataSize];

    if (buffer == nullptr)
    {
        std::cout << "Allocation failed.\n";
        return;
    }

    int accepted = 0;
    int rejected = 0;
    int queueFull = 0;

    int initialOk = g_asyncOk.load();
    int initialFailed = g_asyncFailed.load();
    int initialLost = g_asyncLost.load();

    g_batchRunning.store(true);

    auto start = Clock::now();

    for (int i = 1; i <= count; i++)
    {
        BatchHeader header{};

        header.magic = BATCH_MAGIC;
        header.sequence = static_cast<std::uint32_t>(i);
        header.total = static_cast<std::uint32_t>(count);
        header.size = static_cast<std::uint32_t>(dataSize);

        std::memset(
            buffer,
            static_cast<unsigned char>(i % 251),
            dataSize);

        std::memcpy(buffer, &header, sizeof(header));

        int status;

        auto retryDeadline =
            Clock::now() + std::chrono::seconds(15);

        while (true)
        {
            status = SendData(
                5, buffer, dataSize, mode);

            if (mode != MODE_ASYNC ||
                status != CLIENT_QUEUE_FULL)
                break;

            ++queueFull;

            if (Clock::now() >= retryDeadline)
                break;

            std::this_thread::sleep_for(
                std::chrono::milliseconds(1));
        }

        if (mode == MODE_SYNC && status == CLIENT_OK)
        {
            ++accepted;
        }
        else if (mode == MODE_ASYNC &&
            status == CLIENT_OK_QUEUED)
        {
            ++accepted;
            ++g_asyncAccepted;
        }
        else
        {
            ++rejected;

            std::cout << "Send error: " << status << "\n";

            break;
        }
    }

    auto submissionEnd = Clock::now();

    delete[] buffer;

    int confirmed = accepted;
    int failed = 0;

    if (mode == MODE_ASYNC)
    {
        auto deadline =
            Clock::now() + std::chrono::seconds(60);

        while (Clock::now() < deadline)
        {
            int completed =
                g_asyncOk.load() - initialOk +
                g_asyncFailed.load() - initialFailed;

            if (completed >= accepted)
                break;

            std::this_thread::sleep_for(
                std::chrono::milliseconds(10));
        }

        confirmed = g_asyncOk.load() - initialOk;
        failed = g_asyncFailed.load() - initialFailed;
    }

    auto end = Clock::now();

    g_batchRunning.store(false);

    double submissionMs =
        std::chrono::duration<double, std::milli>(
            submissionEnd - start).count();

    double totalMs =
        std::chrono::duration<double, std::milli>(
            end - start).count();

    std::cout << "\n--- BATCH RESULTS ---\n";

    std::cout << "Mode: "
        << (mode == MODE_SYNC ? "SYNC" : "ASYNC")
        << "\n";

    std::cout << "Requested: " << count << "\n";
    std::cout << "Accepted: " << accepted << "\n";
    std::cout << "Confirmed: " << confirmed << "\n";
    std::cout << "Failed: " << failed << "\n";

    if (mode == MODE_ASYNC)
    {
        std::cout << "Connection lost: "
            << g_asyncLost.load() - initialLost << "\n";

        std::cout << "Outstanding: "
            << accepted - confirmed - failed << "\n";
    }
    std::cout << "Rejected: " << rejected << "\n";
    std::cout << "Queue full retries: " << queueFull << "\n";
    std::cout << "Submission time: " << submissionMs << " ms\n";
    std::cout << "Total time: " << totalMs << " ms\n";

    bool passed =
        accepted == count &&
        confirmed == count &&
        failed == 0 &&
        rejected == 0;

    std::cout << (passed ? "BATCH PASSED" : "BATCH FAILED")
        << "\n";
}

int main(int argc, char* argv[])
{
    if (argc != 2)
    {
        std::cout << "Usage: ClientLibTests.exe <port>\n";
        return 1;
    }

    int port = std::atoi(argv[1]);

    if (port <= 0 || port > 65535)
        return 1;

    SetReceiveCallback(ReceiveData);
    SetAsyncResultCallback(OnAsyncResult);

    if (!ClientLibConnect(
        "127.0.0.1",
        static_cast<std::uint16_t>(port)))
    {
        std::cout << "Connection failed.\n";
        return 1;
    }

    if (!RegisterService(5))
    {
        std::cout << "Registration failed.\n";

        ClientLibDisconnect();
        return 1;
    }

    std::cout << "Service 5 registered.\n";
    std::cout << "Commands:\n";
    std::cout << "  <message>\n";
    std::cout << "  async <message>\n";
    std::cout << "  batch sync <count> <size>\n";
    std::cout << "  batch async <count> <size>\n";
    std::cout << "  delay <milliseconds>\n";
    std::cout << "  stats\n";
    std::cout << "  reset\n";
    std::cout << "  exit\n";

    std::string message;

    while (std::getline(std::cin, message))
    {
        if (message == "exit")
            break;

        if (message.rfind("delay ", 0) == 0)
        {
            std::istringstream input(message.substr(6));

            int delay;

            if (!(input >> delay) || delay < 0 || delay > 1000)
            {
                std::cout << "Invalid delay.\n";
                continue;
            }

            g_receiveDelayMs.store(delay);

            std::cout << "Receive delay: "
                << delay << " ms\n";

            continue;
        }

        if (message == "stats")
        {
            ShowStats();
            continue;
        }

        if (message == "reset")
        {
            ResetStats();
            continue;
        }

        if (message.rfind("batch ", 0) == 0)
        {
            std::istringstream input(message);

            std::string command;
            std::string modeName;

            int count;
            int size;

            if (!(input >> command >> modeName >> count >> size) ||
                (modeName != "sync" && modeName != "async"))
            {
                std::cout << "Invalid batch command.\n";
                continue;
            }

            RunBatch(
                modeName == "async" ? MODE_ASYNC : MODE_SYNC,
                count,
                size);

            continue;
        }

        int mode = MODE_SYNC;

        if (message.rfind("async ", 0) == 0)
        {
            mode = MODE_ASYNC;
            message.erase(0, 6);
        }

        int status = SendData(
            5,
            message.data(),
            static_cast<int>(message.size()),
            mode);

        if (mode == MODE_ASYNC &&
            status == CLIENT_OK_QUEUED)
        {
            ++g_asyncAccepted;
        }

        std::cout << "SendData status: "
            << status << "\n";
    }

    ClientLibDisconnect();

    std::cout << "Disconnected.\n";

    return 0;
}