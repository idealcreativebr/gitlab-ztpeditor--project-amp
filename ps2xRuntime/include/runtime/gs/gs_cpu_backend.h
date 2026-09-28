#pragma once

#include "runtime/gs/gs_backend.h"

#include <array>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();
    ~GSCpuBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // ---- Services for GSGpuBackend (AMPLITUDE_RECOMP.md 4 #137) --------------------------------
    // The GPU backend keeps an instance of this class as its CPU-side model of local memory:
    // transfers, texture and CLUT decoding and the display conversion all stay here, so they are
    // the same code as the reference renderer. Only rasterization moves to the GPU.

    // Initialize without starting the raster pool - the GPU backend never rasterizes on the CPU.
    void InitializeWithoutWorkers(uint8_t *vram, uint32_t vramSize);

    // Decode the texture `state` samples into `out` (width x height, row-major), texel for texel
    // as SampleTexture's point sampler reads it: swizzle, CLUT, TEXA. Packed r | g<<8 | b<<16 |
    // a<<24 with PS2 alpha (0x80 = 1.0). No wrapping and no filtering; those are the sampler's.
    void DecodeTexture(const GSDrawState &state, uint32_t width, uint32_t height, uint32_t *out);

    // Bulk frame-buffer access in the packed form above, with WritePixel's format conversion
    // (CT16 <-> 5551, CT24 alpha). One lock for the whole rectangle rather than one per pixel.
    void ReadFrameRect(uint8_t psm, uint32_t fbpPages, uint32_t fbw, uint32_t x0, uint32_t y0,
                       uint32_t width, uint32_t height, uint32_t *out);
    void WriteFrameRect(uint8_t psm, uint32_t fbpPages, uint32_t fbw, uint32_t x0, uint32_t y0,
                        uint32_t width, uint32_t height, const uint32_t *in);

    // The rectangle of CLUT entries (in CPSM pixels at CBP, buffer width `bw` in 64-pixel units)
    // that DecodeTexture reads for `state`: the same index mapping as LookupClutUncached (CSA
    // offset, CSM1 swizzle, CSM2's TEXCLUT offsets). A 4-bit texture reads 16 entries - 8x2 at
    // CSA 0 - not the whole 16x16 palette. False for a non-palettised texture.
    static bool ClutReadRect(const GSDrawState &state, uint32_t &bw, uint32_t &x0, uint32_t &y0, uint32_t &x1,
                             uint32_t &y1);

private:
    friend class GSGpuBackend;
    // Present() keeps a thread_local backend purely to run the display conversion over a VRAM
    // snapshot. It never rasterizes, so it must not start a raster pool: doing so gave the
    // process a second, permanently idle pool of 30 threads (see AMPLITUDE_RECOMP.md §4 #97).
    void InitializeStorage(uint8_t *vram, uint32_t vramSize, bool startWorkers);

    void ResetUnlocked();
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    struct RasterContext;

    void DrawPrimitive(RasterContext &rc, const GSPrimitiveBatch &batch);
    void DrawSprite(RasterContext &rc, const GSPrimitiveBatch &batch);
    void DrawTriangle(RasterContext &rc, const GSPrimitiveBatch &batch);
    void DrawLine(RasterContext &rc, const GSPrimitiveBatch &batch);
    void WritePixel(RasterContext &rc, const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t SampleTexture(RasterContext &rc, const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint32_t cbp, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);
    uint32_t LookupClutUncached(const GSDrawState &state, uint8_t index, uint32_t cbp, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);
    void EnsureClutCache(RasterContext &rc, const GSDrawState &state);

    // Plain function pointers: these are called once per pixel (twice when Z is read and written),
    // so the type erasure of std::function showed up in profiles.
    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    // Everything WritePixel needs that is constant across a primitive, resolved once per batch.
    struct PixelSetup
    {
        int scissorX0 = 0;
        int scissorX1 = 0;
        int scissorY0 = 0;
        int scissorY1 = 0;
        uint32_t fbp = 0;
        uint32_t fbw = 1;
        uint32_t fpsm = 0;
        uint32_t zbp = 0;
        uint32_t zpsm = 0;
        uint32_t fbmsk = 0;
        uint32_t ztestMethod = 0;
        bool zmask = false;
        bool fge = false;
        bool abe = false;
        bool fbaSet = false;
        bool destAlphaTestNeedsRead = false;
        bool frameIs16Bit = false;
        bool frameIsCt24 = false;
        bool frameIsCt32 = false;
        ReadVramFunc readFrame = nullptr;
        ReadVramFunc readDepth = nullptr;
        WriteVramFunc writeFrame = nullptr;
        WriteVramFunc writeDepth = nullptr;

        // ---- texture sampling constants -------------------------------------------------
        // SampleTexture used to re-derive all of this from the draw state on EVERY TEXEL, and
        // bilinear filtering samples four texels per pixel: the CLAMP register unpacked into six
        // separate bitfields, the texture dimensions, and a switch on the pixel format. At ~3
        // million texels a frame that is the same decode millions of times for a value that is
        // fixed for the whole primitive. This is the same shape as the VU1 finding in
        // AMPLITUDE_RECOMP.md 4 #95, in the rasterizer instead of the interpreter.
        enum class TexelKind : uint8_t
        {
            Direct,     // CT32 / CT24 / Z32 / Z24 - TEXA fixup only
            Rgba5551,   // CT16 / CT16S / Z16 / Z16S - expand, then TEXA
            Palettised, // T8 / T8H / T4 / T4HL / T4HH - CLUT lookup
            Unsupported
        };
        int texWidth = 1;
        int texHeight = 1;
        uint8_t texWrapU = 0;
        uint8_t texWrapV = 0;
        uint16_t texMinU = 0;
        uint16_t texMaxU = 0;
        uint16_t texMinV = 0;
        uint16_t texMaxV = 0;
        uint32_t texPsm = 0;
        uint32_t texBase = 0;
        uint32_t texBufferWidth = 1;
        TexelKind texelKind = TexelKind::Unsupported;
        ReadVramFunc readTexel = nullptr; // resolved here so the per-texel call skips the psm dispatch

        // ---- per-pixel test and blend constants ------------------------------------------
        // Same story as the texture block above, in WritePixel: the ALPHA register was unpacked
        // into five selector fields on every blended pixel, and TEST was unpacked twice (the
        // alpha test and the destination-alpha test). Amplitude's tunnel is almost entirely
        // additive sprites, so nearly every pixel took the blend path.
        uint8_t blendASel = 0;
        uint8_t blendBSel = 0;
        uint8_t blendCSel = 0;
        uint8_t blendDSel = 0;
        uint8_t blendFix = 0;
        bool alphaTestEnabled = false;
        uint8_t alphaTestFunc = 1;  // ATST, 1 = ALWAYS
        uint8_t alphaTestRef = 0;   // AREF
        uint8_t alphaFailMode = 0;  // AFAIL
        bool destAlphaTestEnabled = false; // DATE
        bool destAlphaTestMode = false;    // DATM
    };
    // Everything a rasterizing thread mutates while it draws. It used to live in members, which
    // is what stopped the rasterizer from running on more than one thread: the per-batch pixel
    // setup and the decoded palette are per-draw scratch, not shared state. One of these per
    // worker, plus the scanline band the worker owns, is all that banded rasterization needs.
    struct RasterContext
    {
        // Nanoseconds this worker spent on the current flush, for the band-imbalance stat.
        uint64_t bandBusyNanos = 0;
        PixelSetup pixelSetup{};

        // Decoded palette for the current draw state. Without it every texel of a palettised
        // texture repeats the swizzled CLUT read and the TEXA fixup. m_vramEpoch invalidates it
        // whenever a transfer could have moved new palette data into local memory.
        std::array<uint32_t, 256> clutCache{};
        uint64_t clutCacheKey = 0;
        uint64_t clutCacheEpoch = 0;
        uint32_t clutCacheCount = 0;
        bool clutCacheValid = false;

        // Folded into the global census after a flush. Incrementing the shared counters from
        // several workers would be both a data race and a contended cache line.
        uint64_t primsDrawn = 0;
        uint64_t pixelsTried = 0;
        uint64_t pixelsWritten = 0;
        uint64_t texelsSampled = 0;

        // Inclusive scanline range this worker owns. Rows outside it belong to another worker,
        // and every render-target format writes whole pixels (16- and 24-bit included), so two
        // workers on different rows never touch the same byte.
        int bandY0 = INT_MIN;
        int bandY1 = INT_MAX;
    };

    RasterContext m_raster{};
    void SetupPixelPipeline(RasterContext &rc, const GSDrawState &state);

    // ---- deferred, band-parallel rasterization ------------------------------------------
    // Submit() queues primitives instead of drawing them. A flush splits the queued scanline
    // range into one contiguous band per worker; each worker replays the WHOLE queue in order
    // but only draws rows in its band, which keeps per-pixel ordering exactly as it was.
    // Correctness rests on three things:
    //   * distinct scanlines never share a byte in any render-target format, so no locking;
    //   * a flush happens before anything outside the rasterizer reads local memory;
    //   * a flush happens when the render target changes, or when a draw would sample a
    //     region the queue has already written (Amplitude renders to fbp 232/233 and then
    //     samples them, so this one is load-bearing, not theoretical).
    void EnqueueUnlocked(const GSPrimitiveBatch &batch);
    bool QueueHazardUnlocked(const GSPrimitiveBatch &batch) const;
    void FlushQueueUnlocked();
    void DrainForExternalAccess() const;
    void FoldCensus(RasterContext &rc);
    void RasterWorkerMain(uint32_t index);
    void StartWorkers();
    void StopWorkers();

    std::vector<GSPrimitiveBatch> m_queue;
    // Scanline range of each queued primitive, computed once when it is queued. Without it every
    // worker repeats the clut check, the pixel-pipeline setup and the bounding-box maths for
    // primitives that miss its band entirely - eight times the setup work for the same drawing.
    struct QueuedBounds
    {
        int minY;
        int maxY;
        // Bounding-box width, used to weight the work-balanced band split. A triangle does not
        // cover its whole box on every row, but the box is a far better cost estimate than
        // counting each primitive as one.
        int width;
    };
    std::vector<QueuedBounds> m_queueBounds;
    uint32_t m_queueFbp = 0;
    uint32_t m_queueFbw = 0;
    uint32_t m_queueFpsm = 0;
    uint32_t m_queueZbp = 0;
    uint32_t m_queueZpsm = 0;
    // The VRAM blocks the queued draws may write, kept as two ranges rather than one union: a
    // draw touches colour and depth, those two regions are usually far apart, and the union
    // between them is gap that nothing writes. Merging them made every texture in the gap look
    // like a hazard.
    // Scratch for the work-balanced band split, kept as a member so a flush allocates nothing.
    std::vector<int32_t> m_bandRowLoad;

    // Session 13: bands are claimed, not assigned. One contiguous band per worker left the
    // busiest band doing 64% more pixels than the mean (pixelImbalance 1.64) and the guest waits
    // for the slowest band, so that imbalance is pure critical path - which is also why more
    // workers never helped it. Cutting several bands per worker and letting each worker take the
    // next unclaimed one turns the tail into one band instead of one whole share.
    struct Band
    {
        int y0;
        int y1;
    };
    std::vector<Band> m_bands;
    std::atomic<uint32_t> m_bandNext{0};

    uint32_t m_queueFrameLo = 0xFFFFFFFFu;
    uint32_t m_queueFrameHi = 0;
    uint32_t m_queueZLo = 0xFFFFFFFFu;
    uint32_t m_queueZHi = 0;
    int m_queueMinY = INT_MAX;
    int m_queueMaxY = INT_MIN;

    std::vector<std::thread> m_workers;
    std::vector<RasterContext> m_workerCtx;
    std::mutex m_poolMutex;
    std::condition_variable m_poolStart;
    std::condition_variable m_poolDone;
    uint64_t m_poolGeneration = 0;
    uint32_t m_poolPending = 0;
    uint32_t m_workerCount = 0;
    bool m_poolStop = false;

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;


    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};

    uint64_t m_vramEpoch = 1;

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
};
