#ifndef AEREBORN_APP_AUDIO_IO_H
#define AEREBORN_APP_AUDIO_IO_H

#include "aereborn_cpp.h"
#include "backend/pcm_backend.h"

namespace aereborn
{

// Each endpoint owns the callable, including the C or C++ callback and its user pointer.
NodeId add_icallback(AudioCenter &center, PortSpec spec, UsrCapture::Callback transfer, std::size_t frames,
                     const std::string &name);
NodeId add_ocallback(AudioCenter &center, PortSpec spec, UsrPlayback::Callback transfer, std::size_t frames,
                     const std::string &name);

} // namespace aereborn

#endif
