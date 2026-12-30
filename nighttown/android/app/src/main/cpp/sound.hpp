// The night, made from scratch: wind, crickets, a far-off bell, your feet on the tiles, and the hook.
#pragma once
#include <aaudio/AAudio.h>
#include <atomic>
#include <cmath>
#include <cstdint>
struct Night {
    AAudioStream* s = nullptr; float R = 48000; std::atomic<int> step{0}, thrown{0}, bite{0}, land{0}; std::atomic<float> rush{0}, high{0};
    uint32_t r = 9; double t = 0; float a = 0, b = 0, c = 0, d = 0, w1 = 0, w2 = 0, stepE = 0, stepF = 0, throwE = 0, biteE = 0, landE = 0, rs = 0, hs = 0, l1 = 0, l2 = 0, q1 = 0, q2 = 0; int bell = 48000 * 9; float bellT = -1;
    float nz() { r = r * 1664525u + 1013904223u; return (int32_t)r / 2147483648.f; }
    void fill(float* o, int n) {
        for (int i = 0; i < n; i++) { t += 1 / R; float x = nz(), y = nz(); if (step.exchange(0)) { stepE = 1; stepF = .5f + .5f * std::fabs(nz()); } if (thrown.exchange(0)) throwE = 1; if (bite.exchange(0)) biteE = 1; if (land.exchange(0)) landE = 1;
            rs += (rush.load(std::memory_order_relaxed) - rs) * .0004f; hs += (high.load(std::memory_order_relaxed) - hs) * .00005f;
            // wind: soft noise that opens and closes, louder up on the roofs, and it rushes past when you fly
            float g = .5f + .5f * std::sin(t * .37) * std::sin(t * .113 + 1); float k = .012f + .02f * g + .10f * rs; a += (x - a) * k; b += (a - b) * k; c += (y - c) * k; d += (c - d) * k; float W = (.7f + .8f * hs) * (.4f + .6f * g) + .95f * rs; float L = b * W, Q = d * W;
            // two crickets, one either side
            auto cr = [&](double T, float f) { double p = std::fmod(T, 1.0); if (p > .42) return 0.f; double u = std::fmod(p * 26, 1.0); return (float)(std::sin(T * f * 6.28318) * std::pow(std::sin(u * 3.14159), 2) * std::sin(p / .42 * 3.14159)); }; float cl = cr(t * .83, 4150 / .83f) * .010f * (1.1f - hs), c2 = cr(t * .71 + .4, 3720 / .71f) * .008f * (1.1f - hs); L += cl + c2 * .25f; Q += c2 + cl * .25f;
            if (--bell <= 0) { bell = (int)(R * (38 + 14 * std::fabs(nz()))); bellT = 0; } if (bellT >= 0) { bellT += 1 / R; float B = 0; const float F[5] = {1, 2.02f, 2.74f, 4.1f, 5.4f}, D[5] = {.22f, .35f, .5f, .9f, 1.6f}, G[5] = {.6f, .5f, .28f, .14f, .08f}; for (int j = 0; j < 5; j++) B += G[j] * std::sin(6.28318f * 98 * F[j] * bellT) * std::exp(-bellT * D[j]); B *= .055f * std::min(1.f, bellT * 60) * (1 + .15f * std::sin(bellT * 8)); L += B * .8f; Q += B; if (bellT > 14) bellT = -1; }
            stepE *= .9988f; w1 += (x - w1) * (.06f + .08f * stepF); float S = w1 * stepE * stepE * .32f; throwE *= .99985f; w2 += (y - w2) * (.05f + .35f * throwE * throwE); float H = (w2 - a) * throwE * throwE * .22f; biteE *= .9994f; float K = (std::sin(t * 6.28318 * 1870) + .6f * std::sin(t * 6.28318 * 2935)) * biteE * biteE * biteE * .10f + x * std::pow(biteE, 14.f) * .14f; landE *= .9993f; float N = std::sin(t * 6.28318 * (48 + 40 * landE)) * landE * landE * .35f + w1 * landE * landE * .3f;
            L += S + H + K + N; Q += S + H + K + N; o[i * 2] = std::tanh(L); o[i * 2 + 1] = std::tanh(Q); }
    }
    static aaudio_data_callback_result_t cb(AAudioStream*, void* u, void* d, int32_t n) { ((Night*)u)->fill((float*)d, n); return AAUDIO_CALLBACK_RESULT_CONTINUE; }
    void start() { AAudioStreamBuilder* b = nullptr; if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return; AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT); AAudioStreamBuilder_setChannelCount(b, 2); AAudioStreamBuilder_setSampleRate(b, 48000); AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY); AAudioStreamBuilder_setDataCallback(b, cb, this); if (AAudioStreamBuilder_openStream(b, &s) == AAUDIO_OK) { R = AAudioStream_getSampleRate(s); AAudioStream_requestStart(s); } else s = nullptr; AAudioStreamBuilder_delete(b); }
    void stop() { if (s) { AAudioStream_requestStop(s); AAudioStream_close(s); s = nullptr; } }
};
