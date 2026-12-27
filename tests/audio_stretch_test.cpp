// Copyright (C) 2026 WideMelon contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/qt_sdl/AudioStretch.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace melonDS;

#define CHECK(cond) do { if (!(cond)) { std::printf("line %d: %s\n", __LINE__, #cond); return false; } } while (0)

namespace
{

constexpr int kRate = 48000;
constexpr int kPlay = 512; // how much is played at once
constexpr double kPi = 3.14159265358979;

struct Sound
{
    std::vector<double> Tones;
    bool Notes = false; // new notes all the time, instead of one steady sound

    s16 At(u64 pos) const
    {
        const double t = double(pos) / kRate;
        const int note = Notes ? int(t / 0.15) : 0;
        double res = 0;
        for (double tone : Tones)
            res += std::sin(2 * kPi * tone * (1.0 + (note % 5) * 0.25) * t);

        const double at = std::fmod(t, 0.15);
        const double volume = Notes ? (std::min(at / 0.01, 1.0) * std::min((0.15 - at) / 0.01, 1.0)) : 1.0;
        return s16(std::lround(res * volume * 20000.0 / Tones.size()));
    }
};

// how abrupt the sound gets at its worst, which is what makes a click
int Roughness(const std::vector<s16>& sound, std::size_t from = 2)
{
    int res = 0;
    for (std::size_t i = std::max<std::size_t>(from, 2); i < sound.size(); i++)
        res = std::max(res, std::abs(sound[i] - 2 * sound[i-1] + sound[i-2]));
    return res;
}

double Loudness(const std::vector<s16>& sound, std::size_t from, std::size_t num)
{
    double res = 0;
    for (std::size_t i = from; i < from + num; i++) res += double(sound[i]) * sound[i];
    return std::sqrt(res / num);
}

double Pitch(const std::vector<s16>& sound)
{
    int num = 0;
    for (std::size_t i = 1; i < sound.size(); i++)
        if (sound[i-1] < 0 && sound[i] >= 0) num++;
    return double(num) * kRate / sound.size();
}

// what it sounds like when the emulation runs at the given speed, with every frame providing its sound at once
struct Player
{
    AudioStretch Stretch{kRate};
    Sound Source;
    u64 Written = 0;
    double NextFrame = 0;
    double Time = 0;
    bool SameOnBothSides = true;
    std::vector<s16> Output;

    void Play(double seconds, double speed)
    {
        const double end = Time + seconds;
        while (Time < end)
        {
            while (speed > 0 && NextFrame <= Time)
            {
                std::vector<s16> frame;
                for (int i = 0; i < kRate / 60; i++, Written++)
                    frame.insert(frame.end(), 2, Source.At(Written));
                Stretch.Write(frame.data(), int(frame.size() / 2));
                // frames never take exactly as long as they should
                NextFrame += (1.0 + 0.3 * std::sin(double(Written))) / (60.0 * speed);
            }

            s16 out[kPlay * 2];
            Stretch.Read(out, kPlay);
            for (int i = 0; i < kPlay; i++)
            {
                SameOnBothSides = SameOnBothSides && (out[i*2] == out[i*2 + 1]);
                Output.push_back(out[i*2]);
            }
            Time += double(kPlay) / kRate;
            NextFrame = (speed > 0) ? NextFrame : Time;
        }
    }
};

bool TestSpeed(double speed, const Sound& sound)
{
    Player player;
    player.Source = sound;
    player.Play(3.0, speed);
    CHECK(player.SameOnBothSides);

    std::vector<s16> input;
    for (int i = 0; i < kRate * 3; i++) input.push_back(sound.At(i));

    // it takes a moment for the first sound to arrive, from then on there are no gaps or clicks
    const std::size_t start = kRate / 2;
    const int rough = Roughness(player.Output, start), normal = Roughness(input);
    double quietest = 1e9;
    for (std::size_t i = start; i + kRate / 50 < player.Output.size(); i += kRate / 100)
        quietest = std::min(quietest, Loudness(player.Output, i, kRate / 50));
    std::printf("speed %5.2f: roughness %d (original %d), quietest part %.0f\n", speed, rough, normal, quietest);
    CHECK(rough <= normal * 1.5 + 20);

    if (!sound.Notes)
    {
        CHECK(quietest > Loudness(input, 0, kRate) * 0.4);
    }

    if (sound.Tones.size() == 1)
    {
        const std::vector<s16> steady(player.Output.begin() + start, player.Output.end());
        CHECK(std::abs(Pitch(steady) - sound.Tones[0]) < sound.Tones[0] * 0.03);
    }
    return true;
}

bool TestSpeeds()
{
    for (double speed : {0.25, 0.5, 1.5, 2.0, 4.0, 8.0, 16.7})
    {
        CHECK(TestSpeed(speed, {{440.0}}));
        CHECK(TestSpeed(speed, {{220.0, 277.2, 329.6, 659.3}}));
        CHECK(TestSpeed(speed, {{110.0, 220.0, 550.0}, true}));
    }
    return true;
}

bool TestSpeedChange()
{
    Player player;
    player.Source = {{440.0}};
    for (double speed : {2.0, 0.5, 16.7, 1.2, 0.25, 4.0}) player.Play(0.5, speed);
    CHECK(Roughness(player.Output, kRate / 4) <= 120);
    return true;
}

bool TestStall()
{
    // when the emulation gets stuck, the sound fades out instead of repeating over and over
    Player player;
    player.Source = {{440.0}};
    player.Play(1.0, 2.0);
    player.Play(1.0, 0.0);
    CHECK(Loudness(player.Output, player.Output.size() - kRate / 2, kRate / 2) == 0);
    player.Play(1.0, 2.0);
    CHECK(Loudness(player.Output, player.Output.size() - kRate / 2, kRate / 2) > 10000);
    CHECK(Roughness(player.Output, kRate / 4) <= 120);
    return true;
}

bool TestStartAndFinish()
{
    // normal playback, then fast forward, then normal playback again
    const Sound sound = {{440.0}};
    Player player;
    player.Source = sound;

    const auto normal = [&](bool finish)
    {
        s16 out[kPlay * 2];
        for (int i = 0; i < kPlay; i++) out[i*2] = out[i*2 + 1] = sound.At(player.Written + i);
        player.Written += kPlay;
        if (finish) player.Stretch.Finish(out, kPlay);
        player.Stretch.WritePlayed(out, kPlay);
        for (int i = 0; i < kPlay; i++) player.Output.push_back(out[i*2]);
    };

    for (int round = 0; round < 5; round++)
    {
        for (int i = 0; i < 40 + round; i++) normal(i == 0);
        player.Play(0.3 + round * 0.07, 2.0);
    }
    CHECK(Roughness(player.Output) <= 250);
    CHECK(*std::max_element(player.Output.begin(), player.Output.end()) <= 20001);

    // finishing without having played anything leaves the samples alone
    AudioStretch unused(kRate);
    s16 samples[4] = {1, 2, 3, 4};
    unused.Finish(samples, 2);
    CHECK(samples[0] == 1 && samples[3] == 4);
    return true;
}

}

int main()
{
    if (!TestSpeeds() || !TestSpeedChange() || !TestStall() || !TestStartAndFinish()) return 1;
    std::printf("audio stretch tests passed\n");
    return 0;
}
