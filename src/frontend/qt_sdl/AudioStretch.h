// Time-stretching of the sound for fast forward and slow motion.
// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <vector>

#include "types.h"

// Plays sound that comes in faster or slower than it can be played, without changing its pitch.
//
// The output is put together from short pieces of the input. Each piece starts about where the input
// has got to by then, at the spot nearby that continues the previous piece best, and is blended into it.
// This follows the actual speed of the input by itself, so it doesn't need to be known.
//
// All samples are 16-bit stereo, and counts are in stereo samples. This is not thread safe.
class AudioStretch
{
public:
    explicit AudioStretch(int samplerate = 48000);

    void Reset();

    // adds sound to be played by Read()
    void Write(const melonDS::s16* samples, int count);

    // adds sound that was already played as it is, so that Read() can continue from there
    void WritePlayed(const melonDS::s16* samples, int count);

    // always provides as many samples as asked for, silent ones if no sound came in for a while
    void Read(melonDS::s16* samples, int count);

    // stops playing, by blending what Read() would have played next into the given samples
    void Finish(melonDS::s16* samples, int count);

private:
    static constexpr melonDS::u32 kBufferSize = 1 << 16;

    const int Rate;
    const int Overlap; // how long the pieces are blended into each other
    const int Hop;     // how much each piece adds to the output
    const int Seek;    // how far to look for the best place to start a piece
    const int Needed;  // how much input that takes

    std::vector<melonDS::s16> Buffer;
    std::vector<float> Fade;

    melonDS::u64 WritePos;
    melonDS::u64 LastWritePos;
    double ReadPos;
    double Advance;
    int IdleTime;
    bool Playing;
    bool Silent;

    std::vector<melonDS::s16> Piece;
    int PiecePos;
    std::vector<melonDS::s16> Tail; // what comes after the current piece, to blend the next one into

    const melonDS::s16* Sample(melonDS::u64 pos) const { return &Buffer[(pos & (kBufferSize - 1)) * 2]; }

    void Start();
    void NextPiece();
    int FindBestMatch(melonDS::u64 pos) const;
};
