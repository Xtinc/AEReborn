#ifndef AEREBORN_CORE_GRAPH_NODE_H
#define AEREBORN_CORE_GRAPH_NODE_H

#include "audio_primitives.h"
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

namespace aereborn
{

/// @brief Receive structured diagnostic fields on the control thread.
class DiagWriter
{
  public:
    virtual ~DiagWriter() = default;

    /// @brief Emit a boolean field.
    virtual void field_bool(const char *key, bool value) = 0;
    /// @brief Emit a signed integer field.
    virtual void field_int(const char *key, std::int64_t value) = 0;
    /// @brief Emit an unsigned integer field.
    virtual void field_uint(const char *key, std::uint64_t value) = 0;
    /// @brief Emit a floating-point field, using null for a nonfinite value.
    virtual void field_double(const char *key, double value) = 0;
    /// @brief Emit a string field, using null when value is nullptr.
    virtual void field_string(const char *key, const char *value) = 0;
    /// @brief Emit a null field.
    virtual void field_null(const char *key) = 0;

    /// @brief Start a named object field, or an array element when key is null.
    virtual void begin_object(const char *key = nullptr) = 0;
    /// @brief Close the current nested object.
    virtual void end_object() = 0;
    /// @brief Start a named array. Use a null key for each element.
    virtual void begin_array(const char *key) = 0;
    /// @brief Close the current nested array.
    virtual void end_array() = 0;
};

constexpr std::size_t max_node_ports = std::numeric_limits<std::uint64_t>::digits;
using PortMask = std::bitset<max_node_ports>;

/// @pre The port has been checked against the node's input or output count.
constexpr std::uint64_t port_bit(std::size_t port) noexcept
{
    return std::uint64_t{1} << port;
}

inline void set_port_bit(std::atomic<std::uint64_t> &mask, std::uint64_t bit, bool enabled,
                         std::memory_order order = std::memory_order_relaxed) noexcept
{
    if (enabled)
        mask.fetch_or(bit, order);
    else
        mask.fetch_and(~bit, order);
}

/// @brief Graph execution unit with immutable input and output port layouts.
/// @pre Port descriptors stay valid and unchanged while the engine owns the node.
/// @note Defer requests to control the owning engine without waiting for them.
class Node
{
  public:
    virtual ~Node() = default;
    Node(const Node &) = delete;
    Node &operator=(const Node &) = delete;

    /// @brief Return a static diagnostic type name. May be called during processing.
    virtual const char *type_name() const noexcept { return "Node"; }

    /// @brief Emit node-specific fields on the control thread.
    /// @note May run concurrently with process(). Balance all nested objects and arrays before returning.
    /// @note Optional top-level summary (string) and alerts (array of strings) are consumed by ae-ctl.
    ///       Other fields are displayed in emission order. Do not reuse the standard graph fields.
    virtual void inspect(DiagWriter & /*out*/) const {}

    /// @brief Describe the input ports.
    /// @return A read-only view of the input port specifications in port index order.
    virtual View<const PortSpec> inputs() const noexcept = 0;

    /// @brief Describe the output ports.
    /// @return A read-only view of the output port specifications in port index order.
    virtual View<const PortSpec> outputs() const noexcept = 0;

    /// @brief Prepare the node's processing resources on the control thread.
    /// @param period Block period validated by the engine.
    /// @throws Error If preparation fails.
    /// @note The engine may retry after a failure.
    virtual void prepare(BlockPeriod /*period*/) {}

    /// @brief Process one block and write every output sample in its declared format.
    /// @param context Current period, tick position, port blocks, and per-port activity flags.
    /// @pre Preparation has succeeded.
    /// @note Sources default to active. Other nodes' outputs default to the logical OR of their inputs.
    ///       Mark an output active if it produces audio with all inputs inactive. Zero-fill inactive outputs.
    /// @note The context and views are valid only during this call.
    /// @note The render path must avoid heap allocation and deallocation, blocking I/O, and logging.
    virtual void process(const ProcessContext &context) noexcept = 0;

    /// @brief Reset the node's processing state.
    /// @pre Reset must be serialized with processing.
    /// @note The engine may reset a node before its first preparation.
    ///       A prepared node is also reset before it rejoins the plan after leaving it.
    virtual void reset() noexcept
    {
    }

  protected:
    Node() = default;
};

/// @brief Node base with compile-time port counts and inline port specifications.
/// @tparam I Number of input ports.
/// @tparam O Number of output ports.
template <std::size_t I, std::size_t O> class NodeT : public Node
{
    static_assert(I + O > 0, "Node needs at least one port");

  public:
    NodeT(std::array<PortSpec, I> inputs, std::array<PortSpec, O> outputs) : inputs_(inputs), outputs_(outputs)
    {
    }
    View<const PortSpec> inputs() const noexcept final
    {
        return {inputs_.data(), I};
    }
    View<const PortSpec> outputs() const noexcept final
    {
        return {outputs_.data(), O};
    }

  private:
    const std::array<PortSpec, I> inputs_;
    const std::array<PortSpec, O> outputs_;
};

/// @brief A one-in, one-out effect whose ports share the first connected peer's specification.
/// The draft replaces the unresolved instance so saved graphs keep their original port views.
class AutoSpecNode : public NodeT<1, 1>
{
  protected:
    explicit AutoSpecNode(PortSpec spec = {}) : NodeT({spec}, {spec}) {}

  private:
    friend struct NodeEntry;
    /// The graph has validated the peer's specification before binding.
    virtual std::unique_ptr<AutoSpecNode> with_spec(PortSpec spec) const = 0;
};

} // namespace aereborn

#endif // AEREBORN_CORE_GRAPH_NODE_H
