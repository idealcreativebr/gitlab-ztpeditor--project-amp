#include "runtime/gs/ps2_gif_arbiter.h"
#include "ThreadNaming.h"
#include "runtime/ps2_host_settings.h" // hostPlaceHotThread
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

namespace
{
    // Batching thread only: a batch is handed on once it holds this many bytes even if the VIF1
    // worker still has jobs queued, so the GIF thread is never starved behind a long run of jobs.
    // PS2X_GIF_BATCH_KB (default 64; 0 = hand on every drain, the session-17 behaviour).
    size_t batchCapBytes()
    {
        static const size_t s_cap = []() -> size_t
        {
            const char *value = std::getenv("PS2X_GIF_BATCH_KB");
            if (value == nullptr || *value == 0)
                return 64u * 1024u;
            return static_cast<size_t>(std::strtoul(value, nullptr, 10)) * 1024u;
        }();
        return s_cap;
    }
}

struct GifArbiter::AsyncState
{
    // One packet of a batch: its bytes live in Batch::bytes at [offset, offset + size).
    struct Record
    {
        uint32_t offset = 0;
        uint32_t size = 0;
        GifPathId pathId = GifPathId::Path1;
        bool path2DirectHl = false;
        bool path3Image = false;
    };
    struct Batch
    {
        std::vector<uint8_t> bytes;
        std::vector<Record> records;
    };

    std::thread thread;
    std::thread::id threadId;
    std::thread::id batchingThread;
    std::mutex mutex;
    std::condition_variable workCv;
    std::condition_variable idleCv;
    std::deque<Batch> batches;
    std::vector<Batch> spare; // processed batches, capacity kept for reuse
    std::atomic<uint32_t> *pending = nullptr;
    bool busy = false;
    bool stop = false;

    // Producer side, touched only by the thread that submits (one at a time, as m_queue always was).
    Batch building;
    size_t groupStart = 0; // records before this index have been drained (sorted and ordered)
};

GifArbiter::GifArbiter() = default;

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

GifArbiter::~GifArbiter()
{
    stopAsync();
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    return flg == 2u;
}

bool GifArbiter::before(GifPathId aPath, bool aDirectHl, bool aImage, GifPathId bPath, bool bDirectHl, bool bImage)
{
    // DIRECTHL cannot preempt PATH3 IMAGE transfers.
    if (aDirectHl != bDirectHl || aImage != bImage)
    {
        if (aImage && bDirectHl)
            return true;
        if (aDirectHl && bImage)
            return false;
    }
    return pathPriority(aPath) < pathPriority(bPath);
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    const bool directHl = (pathId == GifPathId::Path2) && path2DirectHl;
    const bool image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    if (AsyncState *async = m_async.get())
    {
        AsyncState::Batch &b = async->building;
        AsyncState::Record rec;
        rec.offset = static_cast<uint32_t>(b.bytes.size());
        rec.size = sizeBytes;
        rec.pathId = pathId;
        rec.path2DirectHl = directHl;
        rec.path3Image = image;
        b.bytes.insert(b.bytes.end(), data, data + sizeBytes);
        b.records.push_back(rec);
        return;
    }

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = directHl;
    pkt.path3Image = image;
    pkt.data.resize(sizeBytes);
    std::memcpy(pkt.data.data(), data, sizeBytes);
    m_queue.push_back(std::move(pkt));
}

void GifArbiter::processBatch(std::vector<GifArbiterPacket> &batch)
{
    for (auto &pkt : batch)
    {
        if (!pkt.data.empty())
        {
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
        }
    }
}

bool GifArbiter::empty() const
{
    if (const AsyncState *async = m_async.get())
        return m_queue.empty() && async->groupStart == async->building.records.size();
    return m_queue.empty();
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    if (AsyncState *async = m_async.get())
    {
        std::vector<AsyncState::Record> &records = async->building.records;
        if (records.size() - async->groupStart > 1u)
        {
            std::stable_sort(records.begin() + static_cast<std::ptrdiff_t>(async->groupStart), records.end(),
                             [](const AsyncState::Record &a, const AsyncState::Record &b)
                             {
                                 return before(a.pathId, a.path2DirectHl, a.path3Image,
                                               b.pathId, b.path2DirectHl, b.path3Image);
                             });
        }
        async->groupStart = records.size();
        if (records.empty())
            return;
        if (std::this_thread::get_id() != async->batchingThread ||
            async->building.bytes.size() >= batchCapBytes())
            flush();
        return;
    }

    if (m_queue.empty())
        return;
    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [](const GifArbiterPacket &a, const GifArbiterPacket &b)
                     {
                         return before(a.pathId, a.path2DirectHl, a.path3Image,
                                       b.pathId, b.path2DirectHl, b.path3Image);
                     });
    processBatch(m_queue);
    m_queue.clear();
}

void GifArbiter::setBatchingThread(std::thread::id id)
{
    if (AsyncState *async = m_async.get())
        async->batchingThread = id;
}

void GifArbiter::flush()
{
    AsyncState *async = m_async.get();
    if (!async || async->groupStart == 0u)
        return;

    // Only drained groups go. Packets submitted since the last drain (the runtime never leaves
    // any - every flush follows a drain) move to the next batch, still undrained.
    AsyncState::Batch &b = async->building;
    AsyncState::Batch rest;
    for (size_t i = async->groupStart; i < b.records.size(); ++i)
    {
        AsyncState::Record rec = b.records[i];
        rest.bytes.insert(rest.bytes.end(), b.bytes.begin() + rec.offset, b.bytes.begin() + rec.offset + rec.size);
        rec.offset = static_cast<uint32_t>(rest.bytes.size() - rec.size);
        rest.records.push_back(rec);
    }
    b.records.resize(async->groupStart);
    AsyncState::Batch out = std::move(b);
    b = std::move(rest);
    async->groupStart = 0u;

    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(async->mutex);
        if (!async->stop)
        {
            async->pending->fetch_add(1u, std::memory_order_acq_rel);
            async->batches.push_back(std::move(out));
            queued = true;
            if (b.records.empty() && !async->spare.empty())
            {
                b = std::move(async->spare.back());
                async->spare.pop_back();
            }
        }
    }
    if (queued)
    {
        async->workCv.notify_one();
        return;
    }
    // Stopping: the thread is gone or going, so run it here.
    for (const AsyncState::Record &rec : out.records)
        m_processFn(out.bytes.data() + rec.offset, rec.size);
}

void GifArbiter::enableAsync(std::atomic<uint32_t> *pendingCounter)
{
    if (m_async || !pendingCounter)
        return;
    m_async = std::make_unique<AsyncState>();
    AsyncState *async = m_async.get();
    async->pending = pendingCounter;
    async->thread = std::thread([this, async]()
                                {
        ThreadNaming::SetCurrentThreadName("GifWorker");
        hostPlaceHotThread("GifWorker");
        for (;;)
        {
            AsyncState::Batch batch;
            {
                std::unique_lock<std::mutex> lock(async->mutex);
                async->workCv.wait(lock, [&]() { return async->stop || !async->batches.empty(); });
                if (async->batches.empty())
                    return; // stop requested and nothing left
                batch = std::move(async->batches.front());
                async->batches.pop_front();
                async->busy = true;
            }
            for (const AsyncState::Record &rec : batch.records)
                m_processFn(batch.bytes.data() + rec.offset, rec.size);
            batch.bytes.clear();
            batch.records.clear();
            {
                std::lock_guard<std::mutex> lock(async->mutex);
                async->busy = false;
                if (async->spare.size() < 8u)
                    async->spare.push_back(std::move(batch));
                // Release: the GS state this batch wrote happens-before an acquire load that sees
                // the count drop (PS2Memory::vif1SyncIfPending's fast path).
                async->pending->fetch_sub(1u, std::memory_order_acq_rel);
            }
            async->idleCv.notify_all();
        } });
    async->threadId = async->thread.get_id();
}

void GifArbiter::stopAsync()
{
    AsyncState *async = m_async.get();
    if (!async)
        return;
    {
        std::lock_guard<std::mutex> lock(async->mutex);
        async->stop = true;
    }
    async->workCv.notify_all();
    if (async->thread.joinable() && std::this_thread::get_id() != async->threadId)
        async->thread.join();
}

void GifArbiter::waitIdle()
{
    AsyncState *async = m_async.get();
    if (!async || std::this_thread::get_id() == async->threadId)
        return;
    std::unique_lock<std::mutex> lock(async->mutex);
    async->idleCv.wait(lock, [&]() { return (async->batches.empty() && !async->busy) || async->stop; });
}

bool GifArbiter::onAsyncThread() const
{
    return m_async && std::this_thread::get_id() == m_async->threadId;
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}
