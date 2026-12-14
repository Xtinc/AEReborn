#ifndef AEREBORN_CORE_C_API_GUARD_H
#define AEREBORN_CORE_C_API_GUARD_H

#include "aereborn.h"
#include "aereborn_cpp.h"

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
