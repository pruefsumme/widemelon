// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/qt_sdl/RewindBuffer.h"
#include "Platform.h"

#include <cstdio>
#include <vector>

using namespace melonDS;

// Savestate only needs this from the platform layer
void melonDS::Platform::Log(LogLevel, const char*, ...) {}

#define CHECK(cond) do { if (!(cond)) { std::printf("line %d: %s\n", __LINE__, #cond); return false; } } while (0)

namespace
{

// stand-in for the console, a part of its state changes every frame
struct FakeConsole
{
    u32 Frame = 0;
    std::vector<u8> RAM = std::vector<u8>(32 * 1024);
    int Saves = 0;
    bool Fail = false;
    bool AlwaysInMemory = true;

    void RunFrame()
    {
        Frame++;
        for (std::size_t i = 0; i < RAM.size(); i++)
        {
            if ((i / 100) % 9 == Frame % 9) RAM[i] = u8(RAM[i] * 5 + Frame + i / 300);
        }
    }

    bool DoSavestate(Savestate* file)
    {
        AlwaysInMemory = AlwaysInMemory && file->InMemory;
        if (Fail) return false;
        if (file->Saving) Saves++;

        file->Section("TEST");
        file->Var32(&Frame);
        u32 size = u32(RAM.size());
        file->Var32(&size);
        RAM.resize(size);
        file->VarArray(RAM.data(), size);
        return true;
    }
};

struct Session
{
    FakeConsole Console;
    RewindBuffer Rewind{2}; // never increases the interval, no matter how slow this is
    std::vector<std::vector<u8>> History {Console.RAM}; // what the RAM was at every frame
    RewindBuffer::StateFunc DoState = [this](Savestate* file) { return Console.DoSavestate(file); };

    explicit Session(u32 length, bool compress = true, u64 memlimit = 0)
    {
        Rewind.Configure({length, memlimit, compress});
    }

    void Run(int frames, bool finish = true)
    {
        for (int i = 0; i < frames; i++)
        {
            Console.RunFrame();
            History.resize(Console.Frame);
            History.push_back(Console.RAM);
            Rewind.FrameDone(DoState);
            // the snapshots a slow machine has to skip would make the results unpredictable
            if (finish) Rewind.Finish();
        }
    }

    bool GoTo(u64 frame) { return Rewind.GoTo(frame, DoState) && Rewind.CurrentFrame() == Console.Frame; }
    bool Correct() const { return Console.RAM == History[Console.Frame]; }
};

bool TestDisabled()
{
    Session s(0);
    s.Run(50);
    CHECK(!s.Rewind.Enabled());
    CHECK(s.Console.Saves == 0);
    CHECK(!s.GoTo(10));
    CHECK(s.Console.Frame == 50);
    CHECK(s.Rewind.MemoryUsed() == 0);
    return true;
}

bool TestGoBack(bool compress)
{
    Session s(1000, compress);
    s.Run(301); // snapshots at 1, 3, 5... 301
    CHECK(s.Console.Saves == 151);
    CHECK(s.Rewind.FramesAvailable() == 300);

    // the exact frame, or else the one before it
    CHECK(s.GoTo(301) && s.Console.Frame == 301 && s.Correct());
    CHECK(s.GoTo(300) && s.Console.Frame == 299 && s.Correct());
    CHECK(s.GoTo(299) && s.Console.Frame == 299 && s.Correct());

    // one by one, like when holding the hotkey
    for (u32 frame = 297; frame > 201; frame -= 2)
    {
        CHECK(s.GoTo(frame) && s.Console.Frame == frame && s.Correct());
        s.Console.RunFrame(); // this frame is shown, then we go further back
        s.Rewind.FrameDone(s.DoState);
    }
    CHECK(s.GoTo(100) && s.Console.Frame == 99 && s.Correct());

    // continue from there, new snapshots replace the ones that were rewound
    s.Run(60);
    CHECK(s.Console.Frame == 159 && s.Rewind.FramesAvailable() == 158);
    CHECK(s.GoTo(120) && s.Console.Frame == 119 && s.Correct());
    CHECK(s.GoTo(50) && s.Console.Frame == 49 && s.Correct());

    // stay at the oldest snapshot
    CHECK(s.GoTo(0) && s.Console.Frame == 1 && s.Correct());
    CHECK(s.GoTo(0) && s.Console.Frame == 1 && s.Correct());
    CHECK(s.Rewind.FramesAvailable() == 0);
    CHECK(s.Console.AlwaysInMemory);
    return true;
}

bool TestLength()
{
    Session s(100);
    s.Run(1001);
    CHECK(s.Rewind.FramesAvailable() == 100);
    CHECK(s.GoTo(0) && s.Console.Frame == 901 && s.Correct());

    s.Run(100);
    CHECK(s.Rewind.FramesAvailable() == 100);
    s.Rewind.Configure({20, 0, true}); // keeps the newest
    CHECK(s.Rewind.FramesAvailable() == 20);
    CHECK(s.GoTo(0) && s.Console.Frame == 981 && s.Correct());

    s.Rewind.Configure({0, 0, true});
    CHECK(!s.GoTo(0));
    CHECK(s.Rewind.MemoryUsed() == 0);
    return true;
}

bool TestMemory()
{
    Session raw(100000, false), compressed(100000, true);
    raw.Run(400);
    compressed.Run(400);
    CHECK(raw.Rewind.FramesAvailable() == 399 && compressed.Rewind.FramesAvailable() == 399);
    // most of the RAM doesn't change, so this has to be a lot less than keeping 200 full states
    CHECK(raw.Rewind.MemoryUsed() < 200 * 32 * 1024 / 2);
    CHECK(compressed.Rewind.MemoryUsed() < raw.Rewind.MemoryUsed());

    const u64 limit = 512 * 1024;
    Session limited(100000, false, limit);
    limited.Run(400);
    CHECK(limited.Rewind.MemoryUsed() <= limit);
    const u64 available = limited.Rewind.FramesAvailable();
    CHECK(available > 20 && available < 399);
    CHECK(limited.GoTo(0) && limited.Console.Frame == 400 - available && limited.Correct());

    // snapshots taken before changing the setting are still good
    raw.Rewind.Configure({100000, 0, true});
    raw.Run(100);
    CHECK(raw.GoTo(450) && raw.Correct());
    CHECK(raw.GoTo(150) && raw.Console.Frame == 149 && raw.Correct());
    return true;
}

bool TestInterval()
{
    u64 lastused = UINT64_MAX;
    for (u32 interval : {2u, 4u, 15u, 60u})
    {
        Session s(100000);
        s.Rewind.Configure({100000, 0, true, interval});
        s.Run(601);
        CHECK(s.Console.Saves == int(600 / interval + 1));
        CHECK(s.Rewind.FramesAvailable() == 600);

        // skipping more frames has to save memory
        CHECK(s.Rewind.MemoryUsed() < lastused);
        lastused = s.Rewind.MemoryUsed();

        // slower than the interval: the same snapshot gets shown several times
        for (u32 frame = 600; frame > 400; frame--)
        {
            CHECK(s.GoTo(frame) && s.Correct());
            CHECK(s.Console.Frame == (frame - 1) / interval * interval + 1);
            s.Console.RunFrame();
            s.Rewind.FrameDone(s.DoState);
        }
    }

    // changing it only affects new snapshots
    Session s(100000);
    s.Run(101);
    s.Rewind.Configure({100000, 0, true, 50});
    s.Run(200);
    s.Rewind.Configure({100000, 0, true, 4});
    s.Run(40);
    CHECK(s.GoTo(340) && s.Console.Frame > 336 && s.Correct());
    CHECK(s.GoTo(290) && s.Console.Frame > 240 && s.Console.Frame <= 290 && s.Correct());
    CHECK(s.GoTo(80) && s.Console.Frame == 79 && s.Correct());
    CHECK(s.GoTo(0) && s.Console.Frame == 1 && s.Correct());
    return true;
}

bool TestStateSizeChange()
{
    Session s(1000);
    s.Run(50);
    s.Console.RAM.resize(80 * 1000, 0x55); // bigger than the buffers we have
    s.Run(50);
    s.Console.RAM.resize(777);
    s.Run(50);
    s.Console.RAM.resize(40 * 1024, 0xAA);
    s.Run(51);

    CHECK(s.GoTo(180) && s.Console.RAM.size() == 40 * 1024 && s.Correct());
    CHECK(s.GoTo(120) && s.Console.RAM.size() == 777 && s.Correct());
    s.Run(10);
    CHECK(s.GoTo(125) && s.Console.RAM.size() == 777 && s.Correct());
    CHECK(s.GoTo(70) && s.Console.RAM.size() == 80 * 1000 && s.Correct());
    CHECK(s.GoTo(20) && s.Console.RAM.size() == 32 * 1024 && s.Correct());
    return true;
}

bool TestFailure()
{
    Session s(1000);
    s.Console.Fail = true;
    s.Run(20);
    CHECK(!s.GoTo(10));
    s.Console.Fail = false;
    s.Run(80);
    s.Console.Fail = true;
    s.Run(20); // no snapshots here
    CHECK(!s.Rewind.GoTo(110, s.DoState) && s.Console.Frame == 120);
    s.Console.Fail = false;
    s.Run(20);
    CHECK(s.GoTo(130) && s.Console.Frame >= 128 && s.Correct());
    CHECK(s.GoTo(110) && s.Console.Frame <= 100 && s.Correct());
    CHECK(s.GoTo(40) && s.Console.Frame >= 38 && s.Correct());
    return true;
}

bool TestClear()
{
    Session s(1000);
    s.Run(200);
    s.Rewind.Clear();
    CHECK(!s.Rewind.GoTo(0, s.DoState));
    CHECK(s.Rewind.FramesAvailable() == 0);
    s.Run(100);
    CHECK(s.Rewind.FramesAvailable() == 99);
    CHECK(s.Rewind.GoTo(0, s.DoState) && s.Console.Frame == 201 && s.Correct());
    return true;
}

// without waiting for the worker thread, like in the real thing
bool TestThreaded()
{
    Session s(300, true, 4 * 1024 * 1024);
    for (int i = 0; i < 40; i++)
    {
        s.Run(20 + i, false);
        const u64 now = s.Rewind.CurrentFrame();
        const u64 back = (i % 4) * 9;
        CHECK(s.GoTo(now > back ? now - back : 0) && s.Correct());
    }
    s.Rewind.Configure({100, 0, false});
    s.Run(200, false);
    CHECK(s.Rewind.FramesAvailable() <= 110);
    CHECK(s.GoTo(0) && s.Correct());
    s.Run(5, false); // don't wait before it gets destroyed
    return true;
}

}

int main()
{
    bool ok = true;
    ok = TestDisabled() && ok;
    ok = TestGoBack(false) && ok;
    ok = TestGoBack(true) && ok;
    ok = TestLength() && ok;
    ok = TestMemory() && ok;
    ok = TestInterval() && ok;
    ok = TestStateSizeChange() && ok;
    ok = TestFailure() && ok;
    ok = TestClear() && ok;
    ok = TestThreaded() && ok;
    return ok ? 0 : 1;
}
