#ifndef AEREBORN_API_C_API_GUARD_H
#define AEREBORN_API_C_API_GUARD_H

#include "aereborn.h"
#include "core/audio_types.h"

namespace aereborn
{

template <class Fn> ae_status guarded(Fn fn) noexcept
{
    try
    {
        const RetCode result = fn();
        return result.code();
    }
    catch (const Error &error)
    {
        return error.code();
    }
    catch (...)
    {
        return AE_FAILED;
    }
}

} // namespace aereborn

#endif
