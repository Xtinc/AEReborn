#include "audio_center.h"

#if defined(AEREBORN_AUDIO_PLUGINS_H) || defined(AEREBORN_APP_CENTER_ACCESS_H) || \
    defined(AEREBORN_CORE_GRAPH_NODE_H) || defined(AEREBORN_CORE_COMMAND_QUEUE_H)
#error AudioCenter must be usable independently of the plugin API and private implementation.
#endif

int main()
{
    aereborn::AudioCenter audio(aereborn::BlockPeriod::INR_05MS);
    audio.commit();
    audio.start();
    const auto running = audio.dump_json();
    audio.stop();
    return running.find("\"state\":\"Running\"") == std::string::npos;
}
