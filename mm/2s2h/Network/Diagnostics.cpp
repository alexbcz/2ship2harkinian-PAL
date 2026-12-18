#include "Diagnostics.h"
#ifdef ENABLE_MULTIPLAYER
#include "Network.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <locale>
#include <sstream>

namespace CoopDiagnostics {
namespace {
constexpr const char* CounterNames[] = {
    "render_frames",
    "simulation_ticks",
    "player_ticks",
    "render_over_budget",
    "simulation_over_budget",
    "sent_presence",
    "sent_reliable",
    "received_presence",
    "received_reliable",
    "presence_generated",
    "presence_queued",
    "reliable_queued",
    "presence_applied",
    "bytes_sent",
    "bytes_received",
    "network_errors",
    "decode_errors",
    "remote_created",
    "remote_destroyed",
    "remote_spawn_failed",
    "remote_draw_calls",
    "actors_created",
    "actors_destroyed",
    "presence_coalesced",
    "presence_queue_discarded",
    "presence_evicted_for_reliable",
    "in_reliable_saturation",
    "out_reliable_saturation",
    "remote_frustum_tests",
    "remote_frustum_accepted",
    "remote_frustum_rejected",
    "remote_draws_skipped",
    "remote_frustum_projection_mismatches",
    "remote_frustum_fallback_projection_mismatch",
    "remote_frustum_fallback_projection_unavailable",
    "remote_frustum_fallback_pose",
    "remote_frustum_fallback_alternate_assets",
    "remote_frustum_fallback_custom_model",
};
constexpr const char* TimerNames[] = { "multiplayer",    "serialize",     "deserialize", "apply_presence",
                                       "refresh_actors", "remote_update", "remote_draw" };
static_assert(std::size(CounterNames) == CounterCount);
static_assert(std::size(TimerNames) == TimerCount);
std::string Utc(int64_t ms, bool filename = false) {
    const time_t seconds = static_cast<time_t>(ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &seconds);
#else
    gmtime_r(&seconds, &tm);
#endif
    std::ostringstream s;
    s << std::put_time(&tm, filename ? "%Y%m%dT%H%M%S" : "%Y-%m-%dT%H:%M:%S");
    s << (filename ? '-' : '.') << std::setw(3) << std::setfill('0') << ms % 1000 << 'Z';
    return s.str();
}
int64_t UtcMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::string CsvString(std::string_view value) {
    std::string result = "\"";
    for (char c : value) {
        result += c;
        if (c == '"')
            result += '"';
    }
    return result + '"';
}
void Max(std::atomic<uint64_t>& target, uint64_t value) {
    auto old = target.load(std::memory_order_relaxed);
    while (old < value && !target.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
}
} // namespace
uint64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void FrameStats::Add(double ms) {
    ++count;
    sumMs += ms;
    maxMs = std::max(maxMs, ms);
    ++bins[std::min(static_cast<size_t>(ms * 4), HistogramBins - 1)];
}
double FrameStats::Percentile(double fraction) const {
    if (!count)
        return 0;
    const auto rank = static_cast<uint64_t>(std::ceil(count * fraction));
    uint64_t n = 0;
    for (size_t i = 0; i < bins.size(); ++i) {
        n += bins[i];
        if (n >= rank)
            return i * 0.25;
    }
    return 0;
}
Collector& Collector::Instance() {
    static Collector instance;
    return instance;
}
Collector::~Collector() {
    Stop();
}
void Collector::SetEnabled(bool value) {
    if (value == Enabled())
        return;
    if (!value)
        Stop();
    enabled.store(false, std::memory_order_relaxed);
    epoch.fetch_add(1, std::memory_order_relaxed);
    if (value)
        Reset();
    enabled.store(value, std::memory_order_relaxed);
}
void Collector::Reset() {
    Stop();
    epoch.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < CounterCount; ++i)
        baseline[i] = previous[i] = counters[i].load(std::memory_order_relaxed);
    for (size_t i = 0; i < TimerCount; ++i) {
        baselineNs[i] = previousNs[i] = timerNs[i].load(std::memory_order_relaxed);
        baselineCalls[i] = previousCalls[i] = timerCalls[i].load(std::memory_order_relaxed);
    }
    for (size_t i = 0; i < 2; ++i) {
        queuePeak[i].store(queues[2 * i].depth.load() + queues[2 * i + 1].depth.load(), std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(failureMutex);
        networkFailure = {};
        disconnectReason = {};
    }
    frames = {};
    totalFrames = {};
    latest = {};
    summary = {};
    dropped = collectionNs = lastRender = lastSimulation = drawnThisTick = 0;
    startNs = sampleNs = NowNs();
}
void Collector::Duration(Timer timer, uint64_t ns) {
    if (!Enabled())
        return;
    const auto i = static_cast<size_t>(timer);
    timerNs[i].fetch_add(ns, std::memory_order_relaxed);
    timerCalls[i].fetch_add(1, std::memory_order_relaxed);
}
void Collector::ObserveQueue(Queue queue, uint64_t depth, uint64_t oldestNs) {
    // Keep occupancy current even while disabled (no clock reads). This allows
    // activation with packets already queued, whose age remains unavailable.
    const size_t i = static_cast<size_t>(queue);
    queues[i].oldest.store(oldestNs, std::memory_order_relaxed);
    queues[i].depth.store(depth, std::memory_order_relaxed);
    if (Enabled())
        Max(queuePeak[i / 2], depth + queues[i ^ 1].depth.load(std::memory_order_relaxed));
}
void Collector::ObserveNetworkFailure(std::string_view reason, bool disconnected) {
    if (!Enabled()) {
        return;
    }
    Add(Counter::NetworkErrors);
    std::lock_guard lock(failureMutex);
    const auto size = std::min(reason.size(), networkFailure.size() - 1);
    reason.copy(networkFailure.data(), size);
    networkFailure[size] = '\0';
    if (disconnected) {
        disconnectReason = networkFailure;
    }
}
void Collector::RenderFrame(double budgetMs) {
    if (!Enabled())
        return;
    const auto now = NowNs();
    Add(Counter::RenderFrames);
    if (lastRender) {
        double ms = (now - lastRender) / 1e6;
        frames.Add(ms);
        totalFrames.Add(ms);
        if (ms > budgetMs)
            Add(Counter::RenderOverBudget);
    }
    lastRender = now;
}
void Collector::SimulationTick(double budgetMs) {
    if (!Enabled())
        return;
    const auto now = NowNs();
    Add(Counter::SimulationTicks);
    if (lastSimulation && (now - lastSimulation) / 1e6 > budgetMs)
        Add(Counter::SimulationOverBudget);
    lastSimulation = now;
    drawnThisTick = 0;
}
void Collector::Tick(const World& world) {
    if (!Enabled())
        return;
    latest.world = world;
    latest.world.drawnActors = drawnThisTick;
    Capture(false);
}
void Collector::Capture(bool force) {
    const auto begin = NowNs();
    if (!force && begin - sampleNs < 1000000000ULL)
        return;
    if (begin == sampleNs)
        return;
    Sample next{};
    next.utcMs = UtcMs();
    next.elapsed = (begin - startNs) / 1e9;
    next.window = (begin - sampleNs) / 1e9;
    next.world = latest.world;
    summary.utcMs = next.utcMs;
    summary.elapsed = summary.window = next.elapsed;
    summary.world = next.world;
    for (size_t i = 0; i < CounterCount; ++i) {
        const auto value = counters[i].load(std::memory_order_relaxed);
        next.counters[i] = value - previous[i];
        previous[i] = value;
        summary.counters[i] = value - baseline[i];
    }
    for (size_t i = 0; i < TimerCount; ++i) {
        const auto ns = timerNs[i].load(std::memory_order_relaxed),
                   calls = timerCalls[i].load(std::memory_order_relaxed);
        next.timerNs[i] = ns - previousNs[i];
        previousNs[i] = ns;
        next.timerCalls[i] = calls - previousCalls[i];
        previousCalls[i] = calls;
        summary.timerNs[i] = ns - baselineNs[i];
        summary.timerCalls[i] = calls - baselineCalls[i];
    }
    for (size_t i = 0; i < 2; ++i) {
        uint64_t oldest = 0;
        bool unknown = false;
        for (size_t j = 2 * i; j < 2 * i + 2; ++j) {
            const auto depth = queues[j].depth.load(std::memory_order_relaxed);
            next.queueDepth[i] += depth;
            const auto stamp = queues[j].oldest.load(std::memory_order_relaxed);
            if (depth && !stamp)
                unknown = true;
            if (depth && stamp)
                oldest = oldest ? std::min(oldest, stamp) : stamp;
        }
        next.queueAgeMs[i] = unknown ? -1 : (oldest && oldest <= begin ? (begin - oldest) / 1e6 : 0);
        next.queuePeak[i] = queuePeak[i].load(std::memory_order_relaxed);
    }
    summary.queueDepth = next.queueDepth;
    summary.queuePeak = next.queuePeak;
    summary.queueAgeMs = next.queueAgeMs;
    {
        std::lock_guard lock(failureMutex);
        next.networkFailure = summary.networkFailure = networkFailure;
        next.disconnectReason = summary.disconnectReason = disconnectReason;
    }
    auto setFrames = [](Sample& s, const FrameStats& f) {
        s.frameIntervals = f.count;
        s.frameMean = f.count ? f.sumMs / f.count : 0;
        s.frameP50 = f.Percentile(.50);
        s.frameP95 = f.Percentile(.95);
        s.frameP99 = f.Percentile(.99);
        s.frameMax = f.maxMs;
    };
    setFrames(next, frames);
    setFrames(summary, totalFrames);
    frames = {};
    collectionNs += NowNs() - begin;
    next.collectionNs = summary.collectionNs = collectionNs;
    next.exportDropped = summary.exportDropped = dropped;
    latest = next;
    sampleNs = begin;
    if (recording)
        QueueRow(next);
}
bool Collector::Start(const std::string& directory, const std::string& buildVersion, const std::string& buildCommit) {
    if (recording)
        return false;
    SetEnabled(true);
    Reset();
    version = buildVersion;
    commit = buildCommit;
    try {
        std::filesystem::create_directories(directory);
        const auto stem = "coop-" + Utc(UtcMs(), true);
        auto target = std::filesystem::path(directory) / (stem + ".csv");
        for (unsigned suffix = 1; std::filesystem::exists(target); ++suffix)
            target = std::filesystem::path(directory) / (stem + "-" + std::to_string(suffix) + ".csv");
        path = target.string();
        output.open(target, std::ios::out);
        if (!output) {
            status = "Could not open CSV";
            return false;
        }
        output.imbue(std::locale::classic());
        output << "kind,utc,elapsed_s,window_s,version,commit,presence_hz,scene,room,members,same_scene,same_room,"
                  "eligible,remote_actors,total_actors,drawn_actors";
        output << ",messages_sent,messages_sent_per_s,messages_received,messages_received_per_s";
        for (const auto* name : CounterNames)
            output << ',' << name << ',' << name << "_per_s";
        for (const auto* name : TimerNames)
            output << ',' << name << "_ms," << name << "_calls," << name << "_mean_us";
        output << ",frame_intervals,frametime_mean_ms,frametime_p50_ms,frametime_p95_ms,frametime_p99_ms,frametime_max_"
                  "ms,in_depth,in_peak,in_oldest_ms,out_depth,out_peak,out_oldest_ms,export_dropped,collection_ns";
        output << ",queue_packet_limit,queue_storage_limit_bytes,queue_packet_storage_bytes,queue_capacity,"
                  "in_message_capacity,in_presence_limit,out_presence_limit,queue_reliable_reserve,"
                  "last_network_failure,last_disconnect_reason\n";
        writeIndex = 0;
        readIndex = 0;
        stopping = false;
        writeFailed = false;
        writer = std::thread(&Collector::Writer, this);
        recording = true;
        status = "Recording";
        return true;
    } catch (const std::exception&) {
        output.close();
        status = "Could not start CSV export";
        return false;
    }
}
void Collector::QueueRow(const Sample& sample) {
    auto write = writeIndex.load(std::memory_order_relaxed);
    if (write - readIndex.load(std::memory_order_acquire) == RowCapacity) {
        ++dropped;
        return;
    }
    rows[write % RowCapacity] = sample;
    writeIndex.store(write + 1, std::memory_order_release);
}
void Collector::Stop() {
    if (!recording)
        return;
    Capture(true);
    summary.exportDropped = dropped;
    recording = false;
    stopping.store(true, std::memory_order_release);
    if (writer.joinable())
        writer.join();
    output.close();
    status = writeFailed ? "CSV write failed (disk full or I/O error)" : "CSV saved";
}
std::string Collector::Status() const {
    return writeFailed ? "CSV write failed (disk full or I/O error)" : status;
}
void Collector::Writer() {
    for (;;) {
        const bool stop = stopping.load(std::memory_order_acquire);
        auto read = readIndex.load(std::memory_order_relaxed);
        const auto write = writeIndex.load(std::memory_order_acquire);
        while (read < write) {
            Write(rows[read % RowCapacity], "sample");
            readIndex.store(++read, std::memory_order_release);
        }
        if (stop && read == writeIndex.load(std::memory_order_acquire))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    Write(summary, "summary");
    output.flush();
    if (!output)
        writeFailed = true;
}
void Collector::Write(const Sample& s, const char* kind) {
    output << std::setprecision(10) << kind << ',' << Utc(s.utcMs) << ',' << s.elapsed << ',' << s.window << ','
           << CsvString(version) << ',' << CsvString(commit) << ",20," << s.world.scene << ',' << s.world.room << ','
           << s.world.members << ',' << s.world.sameScene << ',' << s.world.sameRoom << ',' << s.world.eligible << ','
           << s.world.remoteActors << ',' << s.world.totalActors << ',' << s.world.drawnActors;
    for (auto first : { Counter::SentPresence, Counter::ReceivedPresence }) {
        const auto i = static_cast<size_t>(first);
        const auto total = s.counters[i] + s.counters[i + 1];
        output << ',' << total << ',' << (s.window > 0 ? total / s.window : 0);
    }
    for (const auto value : s.counters)
        output << ',' << value << ',' << (s.window > 0 ? value / s.window : 0);
    for (size_t i = 0; i < TimerCount; ++i)
        output << ',' << s.timerNs[i] / 1e6 << ',' << s.timerCalls[i] << ','
               << (s.timerCalls[i] ? s.timerNs[i] / (1000.0 * s.timerCalls[i]) : 0);
    output << ',' << s.frameIntervals << ',' << s.frameMean << ',' << s.frameP50 << ',' << s.frameP95 << ','
           << s.frameP99 << ',' << s.frameMax;
    for (size_t i = 0; i < 2; ++i)
        output << ',' << s.queueDepth[i] << ',' << s.queuePeak[i] << ',' << s.queueAgeMs[i];
    output << ',' << s.exportDropped << ',' << s.collectionNs << ',' << CoopNetwork::PacketLimit << ','
           << CoopNetwork::StorageLimit << ',' << CoopNetwork::PacketStorage << ',' << CoopNetwork::Capacity << ','
           << CoopNetwork::IncomingCapacity << ',' << (CoopNetwork::IncomingCapacity - CoopNetwork::ReliableReserve)
           << ',' << (CoopNetwork::Capacity - CoopNetwork::ReliableReserve) << ',' << CoopNetwork::ReliableReserve
           << ',' << CsvString(s.networkFailure.data()) << ',' << CsvString(s.disconnectReason.data()) << '\n';
    if (!output)
        writeFailed = true;
}
} // namespace CoopDiagnostics
#endif
