#include <iostream>
#include <string>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <thread>
#include <sstream>
#include <new>
#include <fstream>
#include <algorithm>
#include <mutex>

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
static std::atomic<int> g_asyncStatuses[13]{};
static std::atomic<std::int64_t> g_lastResultNs{ 0 };

static std::int64_t TimeNs(Clock::time_point time)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        time.time_since_epoch()).count();
}
static std::atomic<int> g_receiveDelayMs{ 0 };

static std::atomic<int> g_received{ 0 };
static std::atomic<int> g_invalid{ 0 };
static std::atomic<int> g_orderErrors{ 0 };

static std::atomic<std::uint32_t> g_expectedSequence{ 1 };

static std::atomic<bool> g_batchRunning{ false };

static int g_asyncAccepted = 0;

// Dijagnostika vremena od pocetka prihvacenog poziva do potvrde.
// Fiksni nizovi, bez alokacija u callback-u. Najvise 10000 poruka.
static constexpr int MAX_LATENCY_SAMPLES = 10000;

struct LatencyStart
{
    std::uint32_t id;
    std::int64_t timeNs;
};

struct LatencyResult
{
    std::uint32_t id;
    std::int64_t timeNs;
    int status;
};

static LatencyStart g_latencyStarts[MAX_LATENCY_SAMPLES];
static LatencyResult g_latencyResults[MAX_LATENCY_SAMPLES];
static double g_latencyMs[MAX_LATENCY_SAMPLES];
static std::mutex g_latencyMutex;
static bool g_collectLatency = false;
static int g_latencyResultCount = 0;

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
    if (status >= 0 && status <= 12)
        ++g_asyncStatuses[status];

    std::int64_t now = TimeNs(Clock::now());

    {
        std::lock_guard<std::mutex> guard(g_latencyMutex);

        if (g_collectLatency && g_latencyResultCount < MAX_LATENCY_SAMPLES)
            g_latencyResults[g_latencyResultCount++] =
                { requestId, now, status };
    }

    std::int64_t previous = g_lastResultNs.load();

    while (now > previous &&
        !g_lastResultNs.compare_exchange_weak(previous, now))
    {
    }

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

// Proverava javni API posle povezivanja oba servisa (bez promene biblioteke).
static void RunApiBoundaries()
{
    if (g_asyncAccepted != g_asyncOk.load() + g_asyncFailed.load())
    {
        std::cout << "API BOUNDARIES FAILED: pending requests\n";
        std::cout << "API BOUNDARIES FAILED\n";
        return;
    }

    bool passed = true;
    auto expect = [&passed](const char* name, int actual, int expected)
    {
        if (actual != expected)
        {
            passed = false;
            std::cout << "API check failed: " << name
                << ", expected " << expected << ", got " << actual << "\n";
        }
    };

    unsigned char data[65537]{};
    expect("invalid registration", RegisterService(0), false);
    expect("duplicate registration", RegisterService(5), false);

    for (int mode = MODE_SYNC; mode <= MODE_ASYNC; ++mode)
    {
        expect("invalid service ID", SendData(0, data, 1, mode),
            CLIENT_INVALID_ARGUMENT);
        expect("negative size", SendData(5, data, -1, mode),
            CLIENT_INVALID_ARGUMENT);
        expect("null payload", SendData(5, nullptr, 1, mode),
            CLIENT_INVALID_ARGUMENT);
        expect("oversize payload", SendData(5, data, static_cast<int>(sizeof(data)), mode),
            CLIENT_MESSAGE_TOO_LARGE);
        expect("unregistered service ID", SendData(6, data, 1, mode),
            CLIENT_NOT_REGISTERED);
    }

    std::uint32_t id = 123;
    expect("invalid mode", SendDataTracked(5, data, 1, 0, &id),
        CLIENT_INVALID_ARGUMENT);
    expect("rejected request ID cleared", id == 0, true);

    id = 123;
    expect("zero SYNC payload", SendDataTracked(5, nullptr, 0, MODE_SYNC, &id),
        CLIENT_OK);
    expect("SYNC request ID cleared", id == 0, true);

    const int initialOk = g_asyncOk.load();
    const int initialFailed = g_asyncFailed.load();
    g_batchRunning.store(true);
    {
        std::lock_guard<std::mutex> guard(g_latencyMutex);
        g_latencyResultCount = 0;
        g_collectLatency = true;
    }

    id = 0;
    const int status = SendDataTracked(5, nullptr, 0, MODE_ASYNC, &id);
    expect("zero ASYNC payload", status, CLIENT_OK_QUEUED);
    expect("accepted ASYNC request ID", id != 0, true);

    if (status == CLIENT_OK_QUEUED)
    {
        ++g_asyncAccepted;
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (Clock::now() < deadline &&
            g_asyncOk.load() + g_asyncFailed.load() == initialOk + initialFailed)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    expect("ASYNC confirmations", g_asyncOk.load() - initialOk, 1);
    expect("ASYNC failures", g_asyncFailed.load() - initialFailed, 0);
    {
        std::lock_guard<std::mutex> guard(g_latencyMutex);
        g_collectLatency = false;
        expect("ASYNC result count", g_latencyResultCount, 1);
        if (g_latencyResultCount == 1)
        {
            expect("ASYNC matching request ID", g_latencyResults[0].id == id, true);
            expect("ASYNC callback result", g_latencyResults[0].status, CLIENT_OK);
        }
    }
    std::cout << (passed ? "API BOUNDARIES PASSED" : "API BOUNDARIES FAILED")
        << std::endl;
    g_batchRunning.store(false);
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

    double sumCallMs = 0.0;
    double maxCallMs = 0.0;

    int measuredCalls = 0;
    int lastSendError = 0;
    int latencyCount = 0;

    {
        std::lock_guard<std::mutex> guard(g_latencyMutex);
        g_latencyResultCount = 0;
        g_collectLatency = mode == MODE_ASYNC;
    }

    int initialOk = g_asyncOk.load();
    int initialFailed = g_asyncFailed.load();
    int initialLost = g_asyncLost.load();

    int initialStatuses[13]{};

    for (int i = 0; i <= 12; ++i)
        initialStatuses[i] = g_asyncStatuses[i].load();

    g_lastResultNs.store(0);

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
            auto callStart = Clock::now();

            std::uint32_t requestId = 0;

            status = SendDataTracked(
                5, buffer, dataSize, mode, &requestId);

            auto callEnd = Clock::now();

            double callMs =
                std::chrono::duration<double, std::milli>(
                    callEnd - callStart).count();

            if ((mode == MODE_SYNC && status == CLIENT_OK) ||
                (mode == MODE_ASYNC && status == CLIENT_OK_QUEUED))
            {
                sumCallMs += callMs;
                ++measuredCalls;

                if (mode == MODE_SYNC)
                    g_latencyMs[latencyCount++] = callMs;
                else
                    g_latencyStarts[latencyCount++] =
                        { requestId, TimeNs(callStart) };

                if (callMs > maxCallMs)
                    maxCallMs = callMs;
            }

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
            lastSendError = status;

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

    int resultCount = 0;

    {
        std::lock_guard<std::mutex> guard(g_latencyMutex);
        g_collectLatency = false;
        resultCount = g_latencyResultCount;
    }

    int latencyMeasured = latencyCount;

    if (mode == MODE_ASYNC)
    {
        // Potvrda moze stici i pre nego sto se SendData vrati.
        // Zato rezultate i pocetna vremena povezujemo tek sada, po ID-u.
        std::sort(g_latencyResults, g_latencyResults + resultCount,
            [](const LatencyResult& a, const LatencyResult& b)
            {
                return a.id < b.id;
            });

        latencyMeasured = 0;
        int j = 0;

        for (int i = 0; i < latencyCount; ++i)
        {
            const LatencyStart& sample = g_latencyStarts[i];

            while (j < resultCount && g_latencyResults[j].id < sample.id)
                ++j;

            if (j < resultCount && g_latencyResults[j].id == sample.id &&
                g_latencyResults[j].status == CLIENT_OK &&
                g_latencyResults[j].timeNs >= sample.timeNs)
            {
                g_latencyMs[latencyMeasured++] =
                    (g_latencyResults[j].timeNs - sample.timeNs) / 1000000.0;
            }
        }
    }

    double averageConfirmationMs = 0.0;
    double p95ConfirmationMs = 0.0;
    double maxConfirmationMs = 0.0;

    if (latencyMeasured > 0)
    {
        for (int i = 0; i < latencyMeasured; ++i)
            averageConfirmationMs += g_latencyMs[i];

        averageConfirmationMs /= latencyMeasured;

        std::sort(g_latencyMs, g_latencyMs + latencyMeasured);
        p95ConfirmationMs = g_latencyMs[(95 * latencyMeasured + 99) / 100 - 1];
        maxConfirmationMs = g_latencyMs[latencyMeasured - 1];
    }

    double submissionMs =
        std::chrono::duration<double, std::milli>(
            submissionEnd - start).count();

    double totalMs =
        std::chrono::duration<double, std::milli>(
            end - start).count();

    // U async rezimu koristi stvarno vreme poslednjeg rezultata,
    // umesto dodatnog kasnjenja polling petlje.
    if (mode == MODE_ASYNC && accepted > 0 &&
        confirmed + failed == accepted)
    {
        std::int64_t last = g_lastResultNs.load();
        std::int64_t submitted = TimeNs(submissionEnd);

        if (last < submitted)
            last = submitted;

        totalMs = static_cast<double>(
            last - TimeNs(start)) / 1000000.0;
    }

    double averageCallMs = measuredCalls > 0
        ? sumCallMs / measuredCalls : 0.0;

    double messagesPerSecond = totalMs > 0
        ? confirmed * 1000.0 / totalMs : 0.0;

    double throughputMiB = messagesPerSecond *
        dataSize / (1024.0 * 1024.0);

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

    std::cout << "Payload size: " << dataSize << " bytes\n";
    std::cout << "Average SendData: " << averageCallMs << " ms\n";
    std::cout << "Maximum SendData: " << maxCallMs << " ms\n";
    std::cout << "Messages/sec: " << messagesPerSecond << "\n";
    std::cout << "Throughput: " << throughputMiB << " MiB/s\n";
    std::cout << "Confirmation latency samples: " << latencyMeasured << "\n";
    std::cout << "Average confirmation latency: " << averageConfirmationMs << " ms\n";
    std::cout << "P95 confirmation latency: " << p95ConfirmationMs << " ms\n";
    std::cout << "Maximum confirmation latency: " << maxConfirmationMs << " ms\n";
    std::cout << "Not submitted: "
        << count - accepted - rejected << "\n";

    if (lastSendError != 0)
        std::cout << "Last send error: " << lastSendError << "\n";

    if (mode == MODE_ASYNC)
    {
        for (int i = 2; i <= 12; ++i)
        {
            int errors = g_asyncStatuses[i].load() - initialStatuses[i];

            if (errors > 0)
            {
                std::cout << "Async status " << i
                    << ": " << errors << "\n";
            }
        }
    }

    std::cout << (passed ? "BATCH PASSED" : "BATCH FAILED")
        << "\n";

    const char* latencyFile = "replication_latency.csv";

    std::ifstream latencyCheck(latencyFile, std::ios::binary | std::ios::ate);
    bool latencyHeader = !latencyCheck ||
        latencyCheck.tellg() == std::streampos(0);
    latencyCheck.close();

    std::ofstream latencyCsv(latencyFile, std::ios::app);

    if (latencyCsv)
    {
        if (latencyHeader)
            latencyCsv << "mode,payload_bytes,requested,confirmed,measured,"
                << "average_confirmation_ms,p95_confirmation_ms,"
                << "max_confirmation_ms,passed\n";

        latencyCsv << (mode == MODE_SYNC ? "SYNC" : "ASYNC") << ','
            << dataSize << ',' << count << ',' << confirmed << ','
            << latencyMeasured << ',' << averageConfirmationMs << ','
            << p95ConfirmationMs << ',' << maxConfirmationMs << ','
            << (passed && latencyMeasured == confirmed ? 1 : 0) << '\n';

        std::cout << "Latency saved to " << latencyFile << "\n";
    }

    if (latencyMeasured != confirmed)
        std::cout << "WARNING: confirmation latency sample count mismatch.\n";

    const char* csvName = "replication_benchmarks.csv";

    std::ifstream check(csvName, std::ios::binary | std::ios::ate);
    bool writeHeader = !check || check.tellg() == std::streampos(0);
    check.close();

    std::ofstream csv(csvName, std::ios::app);

    if (csv)
    {
        if (writeHeader)
        {
            csv << "mode,payload_bytes,requested,accepted,confirmed,"
                << "failed,rejected,queue_full_retries,submission_ms,"
                << "total_ms,average_call_ms,max_call_ms,"
                << "messages_per_second,throughput_mib_s,passed\n";
        }

        csv << (mode == MODE_SYNC ? "SYNC" : "ASYNC") << ','
            << dataSize << ','
            << count << ','
            << accepted << ','
            << confirmed << ','
            << failed << ','
            << rejected << ','
            << queueFull << ','
            << submissionMs << ','
            << totalMs << ','
            << averageCallMs << ','
            << maxCallMs << ','
            << messagesPerSecond << ','
            << throughputMiB << ','
            << (passed ? 1 : 0) << '\n';

        std::cout << "Results saved to " << csvName << "\n";
    }
    else
    {
        std::cout << "Could not save benchmark results.\n";
    }
}

// Prikaz i izvoz statistike kruznog reda.
void ShowQueueMetrics()
{
    AsyncQueueMetrics metrics = GetAsyncQueueMetrics();

    if (!metrics.enabled)
    {
        std::cout << "Use 'queue reset' before the test.\n";
        return;
    }

    std::cout << "\n--- QUEUE STATISTICS ---\n";
    std::cout << "Initial capacity: " << metrics.initialCapacity << "\n";
    std::cout << "Current capacity: " << metrics.currentCapacity << "\n";
    std::cout << "Peak capacity: " << metrics.peakCapacity << "\n";
    std::cout << "Current count: " << metrics.currentCount << "\n";
    std::cout << "Peak count: " << metrics.peakCount << "\n";
    std::cout << "Current queued bytes: " << metrics.currentBytes << "\n";
    std::cout << "Peak queued bytes: " << metrics.peakBytes << "\n";
    std::cout << "Grow operations: " << metrics.growCount << "\n";
    std::cout << "Shrink operations: " << metrics.shrinkCount << "\n";
    std::cout << "Dropped events: " << metrics.droppedEvents << "\n";

    std::ofstream csv("queue_resize_events.csv");

    if (csv)
    {
        csv << "timestamp_ms,event,old_capacity,new_capacity,count,queued_bytes\n";

        for (std::uint32_t i = 0; i < metrics.eventCount; ++i)
        {
            AsyncQueueResizeEvent event{};

            if (!GetAsyncQueueResizeEvent(i, &event))
                break;

            const char* name = event.type == 1 ? "GROW" :
                event.type == -1 ? "SHRINK" : "START";

            csv << event.timestampMs << ','
                << name << ','
                << event.oldCapacity << ','
                << event.newCapacity << ','
                << event.count << ','
                << event.queuedBytes << '\n';
        }

        csv << metrics.elapsedMs << ",END,"
            << metrics.currentCapacity << ','
            << metrics.currentCapacity << ','
            << metrics.currentCount << ','
            << metrics.currentBytes << '\n';

        std::cout << "Results saved to queue_resize_events.csv\n";
    }
    else
    {
        std::cout << "Could not save queue results.\n";
    }

    bool passed =
        metrics.growCount > 0 &&
        metrics.shrinkCount > 0 &&
        metrics.currentCapacity == metrics.initialCapacity &&
        metrics.currentCount == 0 &&
        metrics.currentBytes == 0 &&
        metrics.droppedEvents == 0;

    std::cout << (passed ? "QUEUE STRESS PASSED" : "QUEUE STRESS NOT PASSED")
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
    std::cout << "  api boundaries\n";
    std::cout << "  queue reset\n";
    std::cout << "  queue stats\n";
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

        if (message == "api boundaries")
        {
            RunApiBoundaries();
            continue;
        }

        if (message == "queue reset")
        {
            ResetAsyncQueueMetrics();

            std::cout << "Queue statistics reset.\n";
            continue;
        }

        if (message == "queue stats")
        {
            ShowQueueMetrics();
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