#ifndef AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
#define AEREBORN_TESTS_SUPPORT_TEST_CENTER_H

#include "app/center_access.h"
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace aereborn
{

inline std::string center_snapshot(AudioCenter &center)
{
    return CenterAccess::sync(center, [&](auto &state) { return state.graph->dump_json(); });
}

/// @brief Construct and register a test node on AudioCenter's control thread.
template <class T, class... Args>
NodeId add_test_node(AudioCenter &center, Args &&...args)
{
    static_assert(std::is_base_of<Node, T>::value, "Test plugin must derive from Node");
    return CenterAccess::sync(center, [&](auto &state) {
        return state.graph->add_node(std::make_unique<T>(std::forward<Args>(args)...));
    });
}

/// @brief Run fn with a borrowed draft node on AudioCenter's control thread.
/// @throws Error RetCode::EPORT, RetCode::ENODE, or RetCode::ETYPE on handle mismatch.
/// @note Follow the node's contract for concurrent access during rendering. Keep the borrow within fn.
template <class T, class Fn>
auto with_test_node(AudioCenter &center, NodeId id, Fn &&fn) -> decltype(fn(std::declval<T &>()))
{
    return CenterAccess::sync(center, [&](CenterAccess::State &state) { return fn(state.graph->node<T>(id)); });
}

} // namespace aereborn

#endif // AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
