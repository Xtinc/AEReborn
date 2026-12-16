#ifndef BOARD_AUDIO_SAMPLES_H
#define BOARD_AUDIO_SAMPLES_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

static void sleep_ms(long ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static void fill_sine_s16(int16_t *buf, size_t frames, size_t channels, uint32_t rate,
                          double freq, double amp, double *phase)
{
    const double step = 2.0 * 3.14159265358979323846 * freq / (double)rate;
    for (size_t i = 0; i < frames; ++i)
    {
        const int16_t s = (int16_t)(amp * sin(*phase));
        for (size_t ch = 0; ch < channels; ++ch)
            buf[i * channels + ch] = s;
        *phase += step;
    }
}

#endif
