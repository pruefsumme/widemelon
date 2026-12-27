// Rewind snapshot history.
// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "Savestate.h"
#include "types.h"

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

// Keeps the most recent part of the emulation as in-memory savestates, taken every few frames.
//
// Only the latest state is kept in full. The older ones are stored as what needs to be changed to go
// from the state that follows them back to them, which can optionally be compressed.
//
// Taking a state happens on the calling thread, the rest is left to a worker thread.
// Other than that, this isn't thread-safe: it is only meant to be used from the emulation thread.
//
// Time is counted in emulated frames, and goes back when going back to a snapshot.
class RewindBuffer
{
public:
    // saves to or loads from the given savestate, ie. NDS::DoSavestate()
    using StateFunc = std::function<bool(melonDS::Savestate*)>;

    struct Settings
    {
        melonDS::u32 Length = 0;        // how many frames can be rewound, 0 to disable
        melonDS::u64 MemoryLimit = 0;   // in bytes, 0 for no limit. shortens the history if needed
        bool Compress = true;
        melonDS::u32 Interval = 2;      // how many frames there are between two snapshots
    };

    // if taking snapshots takes too much time, the interval gets increased up to the given maximum
    explicit RewindBuffer(melonDS::u32 maxinterval = 8);
    ~RewindBuffer();

    RewindBuffer(const RewindBuffer&) = delete;
    RewindBuffer& operator=(const RewindBuffer&) = delete;

    // keeps the existing snapshots, as far as the new settings allow
    void Configure(const Settings& settings);
    bool Enabled() const { return Config.Length > 0; }

    // to be called after every emulated frame, takes a snapshot when one is due
    void FrameDone(const StateFunc& dostate);

    // goes back to the last snapshot taken at the given frame or before it, or else to the oldest one
    // discards the snapshots that come after it
    bool GoTo(melonDS::u64 frame, const StateFunc& dostate);

    // discards all the snapshots and frees their memory
    void Clear();

    // waits until the last snapshot has been stored
    void Finish();

    melonDS::u64 CurrentFrame() const { return CurFrame; }
    melonDS::u64 FramesAvailable();     // how many frames can still be rewound
    melonDS::u64 MemoryUsed();          // in bytes

private:
    using Bytes = std::unique_ptr<melonDS::u8[]>;

    // a full state, the unused part of the buffer is always zero
    struct State
    {
        Bytes Data;
        melonDS::u32 Capacity = 0;
        melonDS::u32 Length = 0;
        melonDS::u32 Written = 0;
        melonDS::u64 Frame = 0;
    };

    // how to get this state from the one that follows it
    struct Delta
    {
        Bytes Data;
        melonDS::u32 Size = 0;
        melonDS::u32 RawSize = 0;   // when uncompressed
        melonDS::u32 Length = 0;    // of the resulting state
        melonDS::u64 Frame = 0;
        bool Compressed = false;
    };

    struct Scratch
    {
        Bytes Data;
        std::size_t Size = 0;
        bool Reserve(std::size_t size);
    };

    static bool Capture(State& state, const StateFunc& dostate);
    static bool Grow(State& state, melonDS::u32 capacity);
    bool MakeDelta(State& older, State& newer, Delta& delta);
    bool ApplyDelta(State& state, const Delta& delta);
    void ClearDeltas();
    melonDS::u64 BufferBytes() const;
    void UpdateInterval(double ms);

    bool IsStoring();
    void StartStoring();
    void Store();
    void Trim();
    void WorkerFunc();
    void StopWorker();

    const melonDS::u32 MaxInterval;
    melonDS::u32 Interval;
    double CaptureTime = 0;

    Settings Config;
    melonDS::u64 CurFrame = 0;
    melonDS::u64 NextSnapshot = 0;

    // while storing a snapshot, all of these belong to the worker thread
    State Latest;
    State Pending;
    std::deque<Delta> Deltas; // oldest first
    melonDS::u64 DeltaBytes = 0;
    Scratch RawData;
    Scratch SplitData;
    Scratch CompressedData;
    ZSTD_CCtx_s* Compressor = nullptr;
    ZSTD_DCtx_s* Decompressor = nullptr;

    std::thread Worker;
    std::mutex Mutex;
    std::condition_variable WorkReady;
    std::condition_variable WorkDone;
    bool Storing = false;
    bool Quit = false;
};
