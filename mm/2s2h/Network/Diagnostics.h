#ifndef NETWORK_DIAGNOSTICS_H
#define NETWORK_DIAGNOSTICS_H

#ifdef ENABLE_MULTIPLAYER

#include <array>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

// Standalone collector: no game, JSON, SDL or GUI dependencies. All controls,
// frame observations and sampling run on the game thread. Network producers
// use atomics for packet metrics and a short lock for failure diagnostics.
namespace CoopDiagnostics {
uint64_t NowNs();

enum class Counter : size_t {
    RenderFrames,
    SimulationTicks,
    PlayerTicks,
    RenderOverBudget,
    SimulationOverBudget,
    SentPresence,
    SentReliable,
    ReceivedPresence,
    ReceivedReliable,
    PresenceGenerated,
    PresenceQueued,
    ReliableQueued,
    PresenceApplied,
    BytesSent,
    BytesReceived,
    NetworkErrors,
    DecodeErrors,
    RemoteCreated,
    RemoteDestroyed,
    RemoteSpawnFailed,
    RemoteDrawCalls,
    ActorsCreated,
    ActorsDestroyed,
    PresenceCoalesced,
    PresenceQueueDiscarded,
    PresenceEvictedForReliable,
    IncomingReliableSaturation,
    OutgoingReliableSaturation,
    RemoteFrustumTests,
    RemoteFrustumAccepted,
    RemoteFrustumRejected,
    RemoteDrawsSkipped,
    RemoteFrustumProjectionMismatches,
    RemoteFrustumFallbackProjectionMismatch,
    RemoteFrustumFallbackProjectionUnavailable,
    RemoteFrustumFallbackPose,
    RemoteFrustumFallbackAlternateAssets,
    RemoteFrustumFallbackCustomModel,
    Count
};
enum class Timer : size_t {
    Multiplayer,
    Serialize,
    Deserialize,
    ApplyPresence,
    RefreshActors,
    RemoteUpdate,
    RemoteDraw,
    Count
};
enum class Queue : size_t { Incoming, IncomingBatch, Outgoing, OutgoingBatch, Count };
constexpr size_t CounterCount = static_cast<size_t>(Counter::Count);
constexpr size_t TimerCount = static_cast<size_t>(Timer::Count);
constexpr size_t HistogramBins = 4096;
using FailureText = std::array<char, 160>;

struct World {
    int scene = -1, room = -1;
    uint32_t members = 0, sameScene = 0, sameRoom = 0, eligible = 0;
    uint32_t remoteActors = 0, totalActors = 0, drawnActors = 0;
};
struct FrameStats {
    uint64_t count = 0;
    double sumMs = 0, maxMs = 0;
    std::array<uint64_t, HistogramBins> bins{};
    void Add(double ms);
    double Percentile(double fraction) const;
};
struct Sample {
    int64_t utcMs = 0;
    double elapsed = 0, window = 0;
    std::array<uint64_t, CounterCount> counters{};
    std::array<uint64_t, TimerCount> timerNs{}, timerCalls{};
    double frameMean = 0, frameP50 = 0, frameP95 = 0, frameP99 = 0, frameMax = 0;
    uint64_t frameIntervals = 0;
    std::array<uint64_t, 2> queueDepth{}, queuePeak{};
    std::array<double, 2> queueAgeMs{ -1, -1 };
    World world{};
    uint64_t exportDropped = 0, collectionNs = 0;
    FailureText networkFailure{}, disconnectReason{};
};

class Collector {
  public:
    static Collector& Instance();
    ~Collector();
    bool Enabled() const {
        return enabled.load(std::memory_order_relaxed);
    }
    void SetEnabled(bool value);
    // Reset starts a new epoch. During a benchmark it first closes the old CSV.
    void Reset();
    bool Start(const std::string& directory, const std::string& version, const std::string& commit);
    void Stop();
    bool Benchmarking() const {
        return recording;
    }
    const std::string& Path() const {
        return path;
    }
    std::string Status() const;
    const Sample& Latest() const {
        return latest;
    }
    void Add(Counter counter, uint64_t amount = 1) {
        if (Enabled())
            counters[static_cast<size_t>(counter)].fetch_add(amount, std::memory_order_relaxed);
    }
    void Duration(Timer timer, uint64_t ns);
    void ObserveQueue(Queue queue, uint64_t depth, uint64_t oldestNs);
    void ObserveNetworkFailure(std::string_view reason, bool disconnected);
    void RenderFrame(double budgetMs);
    void SimulationTick(double budgetMs);
    void DrawnActor() {
        if (Enabled())
            ++drawnThisTick;
    }
    // Called at the end of each game-state tick, even when disconnected.
    void Tick(const World& world);
    bool SampleDue() const {
        return Enabled() && NowNs() - sampleNs >= 1000000000ULL;
    }
    uint64_t Epoch() const {
        return epoch.load(std::memory_order_relaxed);
    }

  private:
    void Capture(bool force);
    void Write(const Sample& sample, const char* kind);
    void Writer();
    void QueueRow(const Sample& sample);
    std::atomic<bool> enabled{ false };
    std::atomic<uint64_t> epoch{ 0 };
    std::array<std::atomic<uint64_t>, CounterCount> counters{};
    std::array<std::atomic<uint64_t>, TimerCount> timerNs{}, timerCalls{};
    struct QueueState {
        std::atomic<uint64_t> depth{ 0 }, oldest{ 0 };
    };
    std::array<QueueState, 4> queues{};
    std::array<std::atomic<uint64_t>, 2> queuePeak{};
    std::mutex failureMutex;
    FailureText networkFailure{}, disconnectReason{};
    std::array<uint64_t, CounterCount> previous{}, baseline{};
    std::array<uint64_t, TimerCount> previousNs{}, previousCalls{}, baselineNs{}, baselineCalls{};
    FrameStats frames{}, totalFrames{};
    uint64_t startNs = 0, sampleNs = 0, lastRender = 0, lastSimulation = 0;
    uint32_t drawnThisTick = 0;
    Sample latest{}, summary{};
    bool recording = false;
    std::string path, version, commit, status;
    std::ofstream output;
    std::thread writer;
    static constexpr size_t RowCapacity = 128;
    std::array<Sample, RowCapacity> rows{};
    std::atomic<uint64_t> writeIndex{ 0 }, readIndex{ 0 };
    std::atomic<bool> stopping{ false }, writeFailed{ false };
    uint64_t dropped = 0, collectionNs = 0;
};

// Timers opened across a disable/reset are discarded, not attributed to the
// next session. Disabled scopes never read the clock.
class Scope {
  public:
    explicit Scope(Timer timer) : collector(Collector::Instance()), timer(timer) {
        if (collector.Enabled()) {
            epoch = collector.Epoch();
            start = NowNs();
        }
    }
    ~Scope() {
        if (start && collector.Enabled() && epoch == collector.Epoch())
            collector.Duration(timer, NowNs() - start);
    }

  private:
    Collector& collector;
    Timer timer;
    uint64_t start = 0, epoch = 0;
};
} // namespace CoopDiagnostics
#endif
#endif
