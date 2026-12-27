// Rewind snapshot history.
// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "RewindBuffer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <new>
#include <system_error>
#include <utility>

#include <zstd.h>

using namespace melonDS;

namespace
{

// states are compared in blocks of this size
constexpr u32 kBlockSize = 64;
// unchanged data is first skipped in bigger steps
constexpr u32 kSkipBlocks = 64;

// changed blocks are stored as runs, each made of this header and the XOR of the old and new data
struct RunHeader
{
    u32 Start;  // in blocks
    u32 Count;
};

// the fastest regular level, as we need to keep up with the emulation
constexpr int kCompressionLevel = 1;

// how much time taking snapshots may take per frame on average, in milliseconds
constexpr double kMaxTimePerFrame = 1.0;

u32 RoundUp(u32 size)
{
    return (size + kBlockSize - 1) & ~(kBlockSize - 1);
}

// groups the first bytes of all the 32-bit values together, then the second ones, and so on
// values tend to only change by a little, so this puts most of the zeros together, which compresses better
void SplitBytes(u8* dst, const u8* src, std::size_t size)
{
    const std::size_t count = size / 4;
    for (std::size_t i = 0; i < count; i++)
    {
        dst[i] = src[i*4];
        dst[count + i] = src[i*4 + 1];
        dst[count*2 + i] = src[i*4 + 2];
        dst[count*3 + i] = src[i*4 + 3];
    }
}

void JoinBytes(u8* dst, const u8* src, std::size_t size)
{
    const std::size_t count = size / 4;
    for (std::size_t i = 0; i < count; i++)
    {
        dst[i*4] = src[i];
        dst[i*4 + 1] = src[count + i];
        dst[i*4 + 2] = src[count*2 + i];
        dst[i*4 + 3] = src[count*3 + i];
    }
}

void XorBlock(u8* dst, const u8* a, const u8* b)
{
    u64 va[kBlockSize / 8], vb[kBlockSize / 8];
    memcpy(va, a, kBlockSize);
    memcpy(vb, b, kBlockSize);
    for (u32 i = 0; i < kBlockSize / 8; i++) va[i] ^= vb[i];
    memcpy(dst, va, kBlockSize);
}

}

RewindBuffer::RewindBuffer(u32 maxinterval) :
    MaxInterval(maxinterval),
    Interval(Settings().Interval)
{
}

RewindBuffer::~RewindBuffer()
{
    StopWorker();
    ZSTD_freeCCtx(Compressor);
    ZSTD_freeDCtx(Decompressor);
}

void RewindBuffer::Configure(const Settings& settings)
{
    Finish();
    Config = settings;
    Config.Interval = std::max(Config.Interval, 1u);
    Interval = Config.Interval;
    CaptureTime = 0;

    if (Enabled())
    {
        NextSnapshot = std::min(NextSnapshot, CurFrame + Interval);
        Trim();
    }
    else
    {
        Clear();
        StopWorker();
    }
}

void RewindBuffer::Clear()
{
    Finish();
    ClearDeltas();
    Latest = State();
    Pending = State();
    RawData = Scratch();
    SplitData = Scratch();
    CompressedData = Scratch();
    CurFrame = 0;
    NextSnapshot = 0;
    CaptureTime = 0;
    Interval = Config.Interval;
}

void RewindBuffer::ClearDeltas()
{
    Deltas.clear();
    DeltaBytes = 0;
}

u64 RewindBuffer::FramesAvailable()
{
    Finish();
    if (!Latest.Data) return 0;
    return CurFrame - (Deltas.empty() ? Latest.Frame : Deltas.front().Frame);
}

u64 RewindBuffer::BufferBytes() const
{
    return u64(Latest.Capacity) + Pending.Capacity + RawData.Size + SplitData.Size + CompressedData.Size;
}

u64 RewindBuffer::MemoryUsed()
{
    Finish();
    return BufferBytes() + DeltaBytes;
}

// --- taking snapshots -------------------------------------------------------

void RewindBuffer::FrameDone(const StateFunc& dostate)
{
    if (!Enabled()) return;

    CurFrame++;
    if (CurFrame < NextSnapshot) return;

    // if the previous snapshot is still being stored, rather than making the emulation wait, try again next frame
    if (IsStoring()) return;

    const auto start = std::chrono::steady_clock::now();
    const bool success = Capture(Pending, dostate);
    const std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;

    // the first snapshots also need to allocate memory, so their time doesn't mean much
    if (!Deltas.empty()) UpdateInterval(time.count());
    NextSnapshot = CurFrame + Interval;

    if (!success) return;
    Pending.Frame = CurFrame;

    if (Latest.Data)
        StartStoring();
    else
        std::swap(Latest, Pending);
}

void RewindBuffer::UpdateInterval(double ms)
{
    CaptureTime = (CaptureTime > 0) ? (CaptureTime * 0.9 + ms * 0.1) : ms;

    // stick to multiples of the chosen interval, so that going back at a constant speed remains even
    const u32 maxsteps = std::max(MaxInterval / Config.Interval, 1u);
    const double steps = std::ceil(CaptureTime / kMaxTimePerFrame / Config.Interval);
    Interval = Config.Interval * u32(std::clamp(steps, 1.0, double(maxsteps)));
}

bool RewindBuffer::Capture(State& state, const StateFunc& dostate)
{
    if (state.Data)
    {
        // the size of a state rarely ever changes, so it most likely fits in the buffer we already have
        Savestate file(state.Data.get(), state.Capacity, true);
        file.InMemory = true;
        if (dostate(&file) && !file.Error)
        {
            file.Finish();
            state.Length = file.Length();
            if (state.Written > state.Length)
                memset(&state.Data[state.Length], 0, state.Written - state.Length);
            state.Written = state.Length;
            return true;
        }

        // we don't know how much was written
        state.Written = state.Capacity;
    }

    // use a buffer that can grow, then only keep what is needed
    Savestate file;
    if (file.Error) return false;
    file.InMemory = true;
    if (!dostate(&file) || file.Error) return false;
    file.Finish();

    const u32 capacity = RoundUp(file.Length());
    Bytes data(new (std::nothrow) u8[capacity]());
    if (!data) return false;
    memcpy(data.get(), file.Buffer(), file.Length());

    state.Data = std::move(data);
    state.Capacity = capacity;
    state.Length = file.Length();
    state.Written = file.Length();
    return true;
}

bool RewindBuffer::Grow(State& state, u32 capacity)
{
    if (state.Capacity >= capacity) return true;

    Bytes data(new (std::nothrow) u8[capacity]());
    if (!data) return false;
    memcpy(data.get(), state.Data.get(), state.Length);
    state.Data = std::move(data);
    state.Capacity = capacity;
    return true;
}

// --- storing snapshots ------------------------------------------------------

bool RewindBuffer::IsStoring()
{
    std::lock_guard<std::mutex> lock(Mutex);
    return Storing;
}

void RewindBuffer::Finish()
{
    std::unique_lock<std::mutex> lock(Mutex);
    WorkDone.wait(lock, [this] { return !Storing; });
}

void RewindBuffer::StartStoring()
{
    if (!Worker.joinable())
    {
        try
        {
            Worker = std::thread([this] { WorkerFunc(); });
        }
        catch (const std::system_error&)
        {
            // no thread for us, this is slower but still works
            Store();
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lock(Mutex);
        Storing = true;
    }
    WorkReady.notify_one();
}

void RewindBuffer::WorkerFunc()
{
    std::unique_lock<std::mutex> lock(Mutex);
    for (;;)
    {
        WorkReady.wait(lock, [this] { return Storing || Quit; });
        if (Quit) return;

        lock.unlock();
        Store();
        lock.lock();

        Storing = false;
        WorkDone.notify_all();
    }
}

void RewindBuffer::StopWorker()
{
    if (!Worker.joinable()) return;

    Finish();
    {
        std::lock_guard<std::mutex> lock(Mutex);
        Quit = true;
    }
    WorkReady.notify_one();
    Worker.join();
    Quit = false;
}

void RewindBuffer::Store()
{
    Delta delta;
    if (MakeDelta(Latest, Pending, delta))
    {
        DeltaBytes += delta.Size;
        Deltas.push_back(std::move(delta));
    }
    else
    {
        // out of memory, and without this one there is no way to get to the older ones
        ClearDeltas();
    }

    std::swap(Latest, Pending);
    Trim();
}

void RewindBuffer::Trim()
{
    const u64 fixed = BufferBytes();

    while (!Deltas.empty())
    {
        const Delta& oldest = Deltas.front();
        const bool toolong = (Latest.Frame - oldest.Frame) > Config.Length;
        const bool toobig = Config.MemoryLimit && (fixed + DeltaBytes) > Config.MemoryLimit;
        if (!toolong && !toobig) break;

        DeltaBytes -= oldest.Size;
        Deltas.pop_front();
    }
}

bool RewindBuffer::Scratch::Reserve(std::size_t size)
{
    if (Size >= size) return true;

    Data.reset(new (std::nothrow) u8[size]);
    Size = Data ? size : 0;
    return Data != nullptr;
}

bool RewindBuffer::MakeDelta(State& older, State& newer, Delta& delta)
{
    const u32 size = RoundUp(std::max(older.Length, newer.Length));
    if (!Grow(older, size) || !Grow(newer, size)) return false;

    const u32 numblocks = size / kBlockSize;
    // worst case: every other block is different
    if (!RawData.Reserve(size + (std::size_t(numblocks) / 2 + 1) * sizeof(RunHeader))) return false;

    const u8* a = older.Data.get();
    const u8* b = newer.Data.get();
    const auto same = [a, b](u32 block, u32 count)
    {
        const std::size_t offset = std::size_t(block) * kBlockSize;
        return memcmp(a + offset, b + offset, std::size_t(count) * kBlockSize) == 0;
    };

    u8* out = RawData.Data.get();
    for (u32 block = 0;;)
    {
        while (block + kSkipBlocks <= numblocks && same(block, kSkipBlocks)) block += kSkipBlocks;
        while (block < numblocks && same(block, 1)) block++;
        if (block >= numblocks) break;

        RunHeader run {block, 0};
        u8* header = out;
        out += sizeof(run);
        do
        {
            const std::size_t offset = std::size_t(block) * kBlockSize;
            XorBlock(out, a + offset, b + offset);
            out += kBlockSize;
            block++;
        }
        while (block < numblocks && !same(block, 1));

        run.Count = block - run.Start;
        memcpy(header, &run, sizeof(run));
    }

    const u8* data = RawData.Data.get();
    delta.RawSize = u32(out - data);
    delta.Size = delta.RawSize;
    delta.Length = older.Length;
    delta.Frame = older.Frame;
    delta.Compressed = false;

    if (Config.Compress && delta.RawSize)
    {
        if (!Compressor) Compressor = ZSTD_createCCtx();

        const std::size_t bound = ZSTD_compressBound(delta.RawSize);
        if (Compressor && SplitData.Reserve(delta.RawSize) && CompressedData.Reserve(bound))
        {
            SplitBytes(SplitData.Data.get(), data, delta.RawSize);
            const std::size_t length = ZSTD_compressCCtx(Compressor, CompressedData.Data.get(), bound,
                                                         SplitData.Data.get(), delta.RawSize, kCompressionLevel);
            if (!ZSTD_isError(length) && length < delta.RawSize)
            {
                data = CompressedData.Data.get();
                delta.Size = u32(length);
                delta.Compressed = true;
            }
        }
    }

    delta.Data.reset(new (std::nothrow) u8[delta.Size]);
    if (!delta.Data) return false;
    memcpy(delta.Data.get(), data, delta.Size);
    return true;
}

// --- going back -------------------------------------------------------------

bool RewindBuffer::ApplyDelta(State& state, const Delta& delta)
{
    const u8* in = delta.Data.get();
    if (delta.Compressed)
    {
        if (!Decompressor) Decompressor = ZSTD_createDCtx();
        if (!Decompressor || !SplitData.Reserve(delta.RawSize) || !RawData.Reserve(delta.RawSize)) return false;

        const std::size_t length = ZSTD_decompressDCtx(Decompressor, SplitData.Data.get(), delta.RawSize,
                                                       delta.Data.get(), delta.Size);
        if (length != delta.RawSize) return false;
        JoinBytes(RawData.Data.get(), SplitData.Data.get(), delta.RawSize);
        in = RawData.Data.get();
    }

    if (!Grow(state, RoundUp(delta.Length))) return false;

    const u8* end = in + delta.RawSize;
    while (in < end)
    {
        RunHeader run;
        memcpy(&run, in, sizeof(run));
        in += sizeof(run);

        u8* data = &state.Data[std::size_t(run.Start) * kBlockSize];
        for (u32 i = 0; i < run.Count; i++)
        {
            XorBlock(data, data, in);
            data += kBlockSize;
            in += kBlockSize;
        }
    }

    state.Length = delta.Length;
    state.Written = delta.Length;
    state.Frame = delta.Frame;
    return true;
}

bool RewindBuffer::GoTo(u64 frame, const StateFunc& dostate)
{
    Finish();
    if (!Latest.Data) return false;

    while (Latest.Frame > frame && !Deltas.empty())
    {
        if (!ApplyDelta(Latest, Deltas.back()))
        {
            Clear();
            return false;
        }

        DeltaBytes -= Deltas.back().Size;
        Deltas.pop_back();
    }

    // the snapshot is kept, in case we want to come back to it
    Savestate file(Latest.Data.get(), Latest.Length, false);
    file.InMemory = true;
    if (file.Error || !dostate(&file) || file.Error) return false;

    CurFrame = Latest.Frame;
    NextSnapshot = CurFrame + Interval;
    return true;
}
