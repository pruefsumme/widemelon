// Time-stretching of the sound for fast forward and slow motion.
// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "AudioStretch.h"

#include <algorithm>
#include <cmath>

using namespace melonDS;


AudioStretch::AudioStretch(int samplerate) :
    Rate(samplerate),
    Overlap(samplerate / 100),
    Hop(samplerate / 25),
    Seek(samplerate / 50), // enough for one period of a 50 Hz tone
    Needed(Hop + Overlap + Seek),
    Buffer(kBufferSize * 2),
    Fade(Overlap),
    Piece(Hop * 2),
    Tail(Overlap * 2)
{
    for (int i = 0; i < Overlap; i++)
        Fade[i] = 0.5f - 0.5f * std::cos(3.14159265f * (i + 0.5f) / Overlap);

    Reset();
}

void AudioStretch::Reset()
{
    std::fill(Buffer.begin(), Buffer.end(), 0);
    WritePos = 0;
    LastWritePos = 0;
    ReadPos = 0;
    Advance = 0;
    IdleTime = 0;
    Playing = false;
    Silent = false;
    PiecePos = 0;
}

void AudioStretch::Write(const s16* samples, int count)
{
    for (int i = 0; i < count; i++, WritePos++)
    {
        s16* dst = &Buffer[(WritePos & (kBufferSize - 1)) * 2];
        dst[0] = *samples++;
        dst[1] = *samples++;
    }
}

void AudioStretch::WritePlayed(const s16* samples, int count)
{
    Write(samples, count);
    ReadPos = double(WritePos);
}

void AudioStretch::Read(s16* samples, int count)
{
    if (!Playing) Start();

    while (count > 0)
    {
        if (PiecePos >= Hop) NextPiece();

        const int num = std::min(count, Hop - PiecePos);
        std::copy_n(&Piece[PiecePos * 2], num * 2, samples);
        PiecePos += num;
        samples += num * 2;
        count -= num;
    }
}

void AudioStretch::Finish(s16* samples, int count)
{
    if (!Playing) return;

    const int num = std::min(count, Overlap);
    std::vector<s16> old(num * 2);
    Read(old.data(), num);

    for (int i = 0; i < num; i++)
    {
        const float fade = Fade[i * Overlap / num];
        for (int c = 0; c < 2; c++)
        {
            s16& s = samples[i*2 + c];
            s = s16(std::lround(old[i*2 + c] * (1.0f - fade) + s * fade));
        }
    }

    Playing = false;
}

void AudioStretch::Start()
{
    // continue from what was played last
    // if that isn't available yet, hold the last sample, so there is no sudden jump
    const u64 start = u64(ReadPos);
    for (int i = 0; i < Overlap; i++)
    {
        const u64 pos = std::min(start + i, std::max<u64>(WritePos, 1) - 1);
        Tail[i*2]     = Sample(pos)[0];
        Tail[i*2 + 1] = Sample(pos)[1];
    }

    LastWritePos = WritePos;
    Advance = 0;
    IdleTime = 0;
    Playing = true;
    Silent = false;
    PiecePos = Hop;
}

void AudioStretch::NextPiece()
{
    const bool first = (Advance == 0);
    const double arrived = double(WritePos - LastWritePos);
    LastWritePos = WritePos;
    IdleTime = (arrived > 0 || first) ? 0 : (IdleTime + Hop);
    PiecePos = 0;

    if (WritePos < u64(Needed) || IdleTime > Rate / 5)
    {
        // nothing to play, fade out
        for (int i = 0; i < Hop * 2; i++)
            Piece[i] = (i < Overlap * 2) ? s16(std::lround(Tail[i] * (1.0f - Fade[i / 2]))) : 0;

        std::fill(Tail.begin(), Tail.end(), 0);
        Silent = true;
        return;
    }

    const double oldest = (WritePos > kBufferSize) ? double(WritePos - kBufferSize) : 0.0;
    const double latest = double(WritePos - Needed);
    // sound comes in one frame at a time, so stay a bit behind to not depend on when exactly that happens
    const double target = latest - (Rate / 60);

    if (first)
    {
        Advance = Hop;
    }
    else
    {
        Advance += (arrived - Advance) * 0.25;
        Advance = std::max(Advance, 1.0);
        ReadPos += Advance;
        ReadPos += (target - ReadPos) * 0.2;
    }

    if (Silent || std::abs(target - ReadPos) > Rate / 4)
        ReadPos = target;
    ReadPos = std::clamp(ReadPos, oldest, latest);

    u64 pos = u64(ReadPos);
    if (!Silent) pos += FindBestMatch(pos);
    Silent = false;

    for (int i = 0; i < Hop; i++, pos++)
    {
        for (int c = 0; c < 2; c++)
        {
            const s16 s = Sample(pos)[c];
            Piece[i*2 + c] = (i < Overlap) ? s16(std::lround(Tail[i*2 + c] * (1.0f - Fade[i]) + s * Fade[i])) : s;
        }
    }

    for (int i = 0; i < Overlap; i++, pos++)
    {
        Tail[i*2]     = Sample(pos)[0];
        Tail[i*2 + 1] = Sample(pos)[1];
    }
}

int AudioStretch::FindBestMatch(u64 pos) const
{
    const int len = Overlap + Seek;
    std::vector<float> in(len), ref(Overlap);
    for (int i = 0; i < len; i++)
        in[i] = float(Sample(pos + i)[0]) + float(Sample(pos + i)[1]);
    for (int i = 0; i < Overlap; i++)
        ref[i] = float(Tail[i*2]) + float(Tail[i*2 + 1]);

    double energy = 0;
    for (int i = 0; i < Overlap; i++)
        energy += double(in[i]) * in[i];

    int best = 0;
    double bestscore = 0;
    for (int o = 0; o < Seek; o++)
    {
        float match = 0;
        for (int i = 0; i < Overlap; i++)
            match += ref[i] * in[o + i];

        const double score = match / std::sqrt(energy + 1.0);
        if (score > bestscore)
        {
            bestscore = score;
            best = o;
        }

        energy += double(in[o + Overlap]) * in[o + Overlap] - double(in[o]) * in[o];
        energy = std::max(energy, 0.0);
    }

    return best;
}
