#ifndef AEREBORN_CORE_ERROR_HANDLING_H
#define AEREBORN_CORE_ERROR_HANDLING_H

#include "core/audio_types.h"
#include <cassert>
#include <type_traits>
#include <utility>

namespace aereborn
{

/// @brief Throw Error if the operation did not return OK.
inline void throw_if_error(RetCode code)
{
    if (!code)
        throw Error(code);
}

/// @brief Status or value for backend operations. Check the status before reading the value.
template <class T> class Result
{
  public:
    Result(T value) noexcept(std::is_nothrow_move_constructible<T>::value) : value_(std::move(value))
    {
    }
    Result(RetCode code) noexcept(std::is_nothrow_default_constructible<T>::value) : ret_code_(code)
    {
        assert(!code);
    }
    Result(RetCode::Code code) noexcept(std::is_nothrow_default_constructible<T>::value) : Result(RetCode(code))
    {
    }
    RetCode ret_code() const noexcept
    {
        return ret_code_;
    }
    explicit operator bool() const noexcept
    {
        return static_cast<bool>(ret_code_);
    }
    T &value() & noexcept
    {
        assert(ret_code_);
        return value_;
    }
    const T &value() const & noexcept
    {
        assert(ret_code_);
        return value_;
    }
    T value() && noexcept(std::is_nothrow_move_constructible<T>::value)
    {
        assert(ret_code_);
        return std::move(value_);
    }

    /// @brief Move out the result or throw Error on failure.
    T value_or_throw() &&
    {
        throw_if_error(ret_code_);
        return std::move(value_);
    }

  private:
    RetCode ret_code_;
    T value_{};
};

/// @brief Run a non-throwing cleanup when leaving scope unless dismissed.
template <class Cleanup> class ScopeExit
{
    static_assert(std::is_nothrow_move_constructible<Cleanup>::value, "Cleanup must be nothrow movable");

  public:
    explicit ScopeExit(Cleanup cleanup) noexcept : cleanup_(std::move(cleanup))
    {
    }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;

    /// @brief Transfer cleanup responsibility to this guard.
    ScopeExit(ScopeExit &&other) noexcept : cleanup_(std::move(other.cleanup_)), active_(other.active_)
    {
        other.dismiss();
    }

    ~ScopeExit()
    {
        if (active_)
            cleanup_();
    }

    void dismiss() noexcept { active_ = false; }

  private:
    Cleanup cleanup_;
    bool active_ = true;
};

/// @brief Create a scope guard for a non-throwing cleanup.
template <class Cleanup>
auto make_scope_exit(Cleanup &&cleanup) noexcept(std::is_nothrow_constructible<
                                                typename std::decay<Cleanup>::type, Cleanup &&>::value)
    -> ScopeExit<typename std::decay<Cleanup>::type>
{
    return ScopeExit<typename std::decay<Cleanup>::type>(std::forward<Cleanup>(cleanup));
}

} // namespace aereborn

#endif // AEREBORN_CORE_ERROR_HANDLING_H
