#include "aereborn.h"
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>

namespace
{
std::atomic<unsigned> calls{0};

void process(const void *, void *, size_t, void *)
{
    if (++calls == 1)
        throw std::runtime_error("external DSP failure");
}

bool wait_for_calls(unsigned count)
{
    for (unsigned i = 0; i < 1000 && calls < count; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return calls >= count;
}
} // namespace

// Exercise the installed C ABI. White-box tests alone cannot detect incompatible unwinders.
int main()
{
    ae_center *audio = nullptr;
    ae_node dsp, sink;
    if (ae_create(nullptr, 0, 5, &audio) != AE_OK)
        return 1;
    const bool started = ae_create_dsp(audio, "external", 0, 0, 0, 0, 1, process, nullptr, &dsp) == AE_OK &&
                         ae_create_opull(audio, {}, &sink) == AE_OK && ae_connect(audio, dsp, sink) == AE_OK &&
                         ae_start(audio) == AE_OK && wait_for_calls(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ae_stop(audio);
    const bool restarted = started && calls == 1 && ae_start(audio) == AE_OK && wait_for_calls(3);
    ae_destroy(audio);
    return restarted ? 0 : 1;
}
