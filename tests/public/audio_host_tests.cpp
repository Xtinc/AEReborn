#include "aereborn_cpp.h"

#if defined(AEREBORN_AUDIO_PLUGINS_H) || defined(AEREBORN_APP_CENTER_ACCESS_H) || \
    defined(AEREBORN_CORE_GRAPH_NODE_H) || defined(AEREBORN_CORE_COMMAND_QUEUE_H)
#error AudioCenter must be usable independently of the plugin API and private implementation.
#endif

int main()
{
    aereborn::AudioCenter audio(0, aereborn::BlockPeriod::INR_05MS);
    audio.commit();
    audio.start();
    audio.stop();
    return 0;
}
