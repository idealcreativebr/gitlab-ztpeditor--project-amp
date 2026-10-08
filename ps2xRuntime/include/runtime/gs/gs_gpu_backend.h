#pragma once

// GSGpuBackend - rasterization on the GPU through OpenGL 3.3 (AMPLITUDE_RECOMP.md 4 #137).
//
// Selected with PS2X_GS_BACKEND=gpu; the CPU backend stays the default and the reference.
//
// THE THREADING MODEL is the whole design. The GL context belongs to the host's main thread
// (raylib's InitWindow), but the GS is driven from the GameThread. So:
//   * the GameThread only RECORDS: Submit / transfers / uploads / clears append to a command list
//     and return. Flush() and FINISH are boundaries, not waits - which is where the CPU backend's
//     ~25 ms a frame of raster-pool waiting goes.
//   * the main thread EXECUTES: GSGpuBackendPumpMainThread() (called once per host loop
//     iteration) and Present() swap the list out and run it in GL.
//   * the rare CPU-side reads of local memory (ReadVram, SnapshotVram, local-to-host transfers)
//     block until the main thread has executed everything before them and written the render
//     targets back. Amplitude issues none of these during play (4 #127).
//
// WHAT STAYS ON THE CPU: a GSCpuBackend instance is kept as the model of local memory, so
// transfers, texture and CLUT decoding and the display conversion are the reference renderer's
// own code. Only rasterization moves. Render targets are written back into that model at Present,
// and before anything on the CPU side reads a region the GPU has drawn into (render-to-texture,
// transfers).

#include "runtime/gs/gs_backend.h"

#include <memory>

class GSGpuBackend final : public GSRasterBackend
{
public:
    GSGpuBackend();
    ~GSGpuBackend() override;

    static bool Requested(); // PS2X_GS_BACKEND=gpu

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

    // Main-thread entry: execute everything recorded so far and serve any pending sync.
    void PumpMainThread();
    // Main thread, around a blocking wait for GS::m_stateMutex: while set, Submit does not wait
    // on back-pressure (the producer holds that mutex; AMPLITUDE_RECOMP.md 4 #145).
    void HostWantsGsLock(bool wants);
    // Main thread: if the last Present rendered the frame on the GPU (session 16, 4 #149), the GL
    // texture holding it (640x512 RGBA8, rows top-down) and the displayed size within it.
    bool PresentedTexture(uint32_t &glTexture, uint32_t &width, uint32_t &height) const;
    // Main thread, just after a present: top up the pool of ready-made textures (session 28).
    void AfterPresent();
    // Session 32 (runtime/ps2_capture.h): the backend's running counters, main thread.
    void CaptureTotals(uint64_t *out, size_t count, double &execMs) const;

    struct Impl;

private:
    void verifyPresent(const GSPresentationRequest &request); // PS2X_GPU_PRESENT_VERIFY
    std::unique_ptr<Impl> m_impl;
};

// Called by the host loop once per iteration, on the thread that owns the GL context. A no-op
// unless a GPU backend is active.
void GSGpuBackendPumpMainThread();
// See GSGpuBackend::HostWantsGsLock. A no-op unless a GPU backend is active.
void GSGpuBackendHostWantsGsLock(bool wants);
// See GSGpuBackend::PresentedTexture. False unless a GPU backend presented the last frame itself.
// The texture is (640 x 512) x GSGpuBackendScale(); width/height are the displayed GS pixels.
bool GSGpuBackendPresentedTexture(uint32_t &glTexture, uint32_t &width, uint32_t &height);
// Internal resolution (session 18): 1..8 x the GS grid. Takes effect at the next execution, on the
// main thread (everything is written back and the GL targets are re-created at the new size).
void GSGpuBackendSetScale(uint32_t scale);
// Session 35: the A/V sync's picture delay (main thread or any): GSGpuBackendPresentedTexture hands
// out the frame this many frames back - the picture waits for a slower sound path. 0 = off.
constexpr int kMaxPictureDelayFrames = 9;
void GSGpuBackendSetPictureDelay(int frames);
// Frame pacing with vsync (main thread): a fence after each swap, waited on just before the NEXT
// swap. The driver then holds at most one frame ahead (NVIDIA GL does not block in SwapBuffers, so
// frames queued up - more latency, which a rhythm game notices), while the main thread keeps
// executing the GS work between swaps - a glFinish after the swap idled it until the refresh and
// left the next frame's draws for one late burst (repeats and skips, session 18).
void GSGpuBackendFenceFrame();
void GSGpuBackendWaitFrameFence();
// Session 23: has the previous frame left the queue (its fence signalled)? Never blocks.
bool GSGpuBackendFrameFenceSignaled();
// Session 33: GPU back-pressure on the guest's flips. A PC whose GPU cannot draw the game's frames
// as fast as the EE makes them used to queue more and more GS work (the frame fence gave up after
// 100 ms, so nothing bounded it): presents fell to a few a second, each one far behind. Now the
// main thread fences the GS work up to each flip, and the flip waits - on the thread that writes
// DISPFB - while the GPU is more than PS2X_GPU_FLIP_LAG (default 2, 0 = off) flips behind: the
// game makes fewer frames, each one shown. A no-op unless a GPU backend is active and the throttle
// is on (GSGpuBackendSetFlipThrottle: the host loop, when it is not running uncapped).
void GSGpuBackendNoteGuestFlip(uint64_t flip);
void GSGpuBackendSetFlipThrottle(bool on);
// PS2X_PRESENT_STATS=1: GPU time per host frame, printed as [gputime] every ~2 s (session 19).
void GSGpuBackendGpuTimerBegin();
void GSGpuBackendGpuTimerEnd();
uint32_t GSGpuBackendScale(); // the requested scale
// The host's GL viewport changed (window resized, mode switched): the backend re-reads it at its
// next execution. It caches the viewport because a glGet* makes the app thread wait for NVIDIA's
// threaded driver - behind a paced swap, up to a frame per call (session 20).
void GSGpuBackendInvalidateHostViewport();
// Session 28: main thread, right after the swap - work that may stall in the driver (allocating
// textures for later) done where the next frame has the most time to spare.
void GSGpuBackendAfterPresent();
// Session 28: has the GPU finished the last presented frame? Mark right after its last draw, before
// the swap (a fence); the state never blocks: 1 done, 0 not yet, -1 nothing marked.
void GSGpuBackendMarkFrameDone();
int GSGpuBackendFrameDoneState();
