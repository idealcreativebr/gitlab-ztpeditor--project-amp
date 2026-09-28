#ifndef PS2_GIF_ARBITER_H
#define PS2_GIF_ARBITER_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

enum class GifPathId : uint8_t
{
    Path1 = 1,
    Path2 = 2,
    Path3 = 3,
};

struct GifArbiterPacket
{
    GifPathId pathId;
    bool path2DirectHl = false;
    bool path3Image = false;
    std::vector<uint8_t> data;
};

class GifArbiter
{
public:
    using ProcessPacketFn = std::function<void(const uint8_t *, uint32_t)>;

    GifArbiter();
    explicit GifArbiter(ProcessPacketFn processFn);
    ~GifArbiter();
    GifArbiter(const GifArbiter &) = delete;
    GifArbiter &operator=(const GifArbiter &) = delete;

    void setProcessPacketFn(ProcessPacketFn fn) { m_processFn = std::move(fn); }

    void submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl = false);

    // Orders what was submitted since the last drain and hands it to the GS - inline, or, once
    // enableAsync has run, to the GIF thread: at once from any thread but the batching thread,
    // whose drains accumulate into one batch until flush() or the size cap.
    void drain();
    bool empty() const;

    // BATCHED HANDOFF (session 18). One handoff per XGKICK cost ~720 ns - a vector allocation per
    // packet, a sort, a mutex, a condition-variable notify and a cross-thread free - on ~170k
    // PATH1 packets a second in heavy scenes, 12% of the VIF1 worker. On the batching thread
    // (the VIF1 worker, which flushes at the end of its last queued job), packets are copied
    // into one pooled buffer instead, each drain's group still sorted exactly as before, and
    // the GIF thread processes the groups in drain order - the same sequence the GS saw.
    void setBatchingThread(std::thread::id id);
    void flush();

    // GS PROCESSING ON ITS OWN THREAD (session 17, PS2X_GIF_ASYNC, default on with the VIF1
    // worker). In heavy scenes the VIF1 worker is the frame's limit and ~24% of it was this: the GS
    // front end parsing each PATH1/PATH2 packet and recording draws, inside the XGKICK that ended
    // the VU1 program. drain() now queues its batch - in the same order it would have processed it
    // - and returns. Every queued batch counts in *pendingCounter (PS2Memory::m_vif1Pending), so
    // each point where the EE already waits for the VIF1 worker (vif1Sync) also waits for the GS
    // to catch up (waitIdle). The GIF thread may block on the main thread (GPU back-pressure), so
    // only the EE may wait on it - never the VIF1 worker, which never reads GS state.
    void enableAsync(std::atomic<uint32_t> *pendingCounter);
    void stopAsync();
    void waitIdle();
    bool onAsyncThread() const;

private:
    struct AsyncState;

    ProcessPacketFn m_processFn;
    std::vector<GifArbiterPacket> m_queue;
    std::unique_ptr<AsyncState> m_async;

    void processBatch(std::vector<GifArbiterPacket> &batch);
    static bool isImagePacket(const uint8_t *data, uint32_t sizeBytes);
    static bool before(GifPathId aPath, bool aDirectHl, bool aImage, GifPathId bPath, bool bDirectHl, bool bImage);
    static uint8_t pathPriority(GifPathId id);
};

#endif
