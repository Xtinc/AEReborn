# AudioCenter 插件框架与对外接口重构计划

## 1. 重构背景与设计原则

当前 `AudioCenter`（`include/audio_interface.h`）同时承担了**图宿主框架**与**所有具体插件/端点的工厂及调参入口**两类职责，导致每新增一个插件（或测试插件）都需要同步改动 `AudioCenter`、`GraphService` 以及 `diag/graph_diagnostics.cpp`。

本轮改造一次性完成架构收口，遵循以下四条硬性原则：

1. **宿主永久冻结**：`AudioCenter` 仅保留与具体插件无关的图拓扑、生命周期、运行控制和诊断入口，后续新增任何插件都不再修改 `AudioCenter`、`GraphService` 和 `diag/graph_diagnostics.cpp`。
2. **对外极简零泄漏**：公开目录 `include/` 收敛为 **3 个头文件**（`audio_types.h`、`audio_center.h`、`audio_plugins.h`），全库对外仍只有 `AudioCenter` 与 `NodeId`，绝不暴露 `Node`、`ProcessContext`、`FloatBlock`、`CommandQueue`、`DiagWriter` 等内部概念。
3. **非成员自由函数扩展**：所有具体插件与端点的创建、参数控制、推拉读写均以自由函数形式统一声明于 `include/audio_plugins.h`、集中实现于 `app/audio_plugins.cpp`，通过私有友元桥 `app/center_access.h` 接入控制线程。
4. **C++14 与工程约束**：严格遵守 `CODING_GUIDELINES.md`（C++14、不使用 `detail` 命名空间、公开声明补齐 Doxygen `///` 注释、渲染热路径零堆分配、JSON 诊断输出与现有契约逐字节等价）。

---

## 2. 目标文件布局与变更总览

```text
include/                        # 对外仅 3 个公开头文件（零内部类型泄漏）
├── audio_types.h               # [不变] RetCode, Error, BandWidth, BlockPeriod, SampleFormat, PortSpec, AudioCallback, NodeId
├── audio_center.h              # [新增] 永久冻结的 AudioCenter 宿主框架（取代原 audio_interface.h）
├── audio_plugins.h             # [新增] #include "audio_center.h" + 全部插件/端点配置类型与自由函数
└── audio_interface.h           # [删除] 一次性切换，不保留空壳转发头

core/
└── graph_node.h                # [修改] 新增私有 DiagWriter 接口与 Node::inspect(DiagWriter &)

plugins/
├── endpoint.{h,cpp}            # [修改] Capture / Playback 实现 inspect(DiagWriter &)
├── matrix.{h,cpp}              # [修改] Matrix 实现 inspect(DiagWriter &)
├── mixer.{h,cpp}               # [修改] Mixer 实现 inspect(DiagWriter &)
└── player.{h,cpp}              # [修改] Player 实现 inspect(DiagWriter &)

diag/
└── graph_diagnostics.cpp       # [精简] 用 JsonDiagWriter + node.inspect() 替换 5 处 dynamic_cast 与插件头依赖

app/
├── center_access.h             # [新增] AudioCenter 唯一私有友元桥（不放入 include/）
├── graph_service.{h,cpp}       # [精简] 删除具体插件转发，暴露通用 add_node() 与 template node<T>()
├── audio_center.cpp            # [精简] 仅保留 AudioCenter 构造/析构与 10 个通用框架方法
├── audio_plugins.cpp           # [新增] 集中实现 audio_plugins.h 的全部自由函数与 I/O 绑定壳
├── channel_map.cpp             # [微调] #include "audio_interface.h" -> "audio_plugins.h"
├── device_service.h            # [微调] #include "audio_interface.h" -> "audio_plugins.h"（.cpp 零改动）
└── player_service.{h,cpp}      # [不变] 无需改动

CMakeLists.txt                  # [微调] add_library(aereborn STATIC ...) 加入 app/audio_plugins.cpp

tests/support/
└── test_center.h               # [新增] 面向库内测试的自定义 Node 挂载工具（add_test_node / with_test_node）

examples/* & tests/*            # [迁移] 更新头文件引用与自由函数调用，补充测试插件验收用例
CODING_GUIDELINES.md            # [同步] 更新公共头与核心头路径说明（修正旧路径 core/types.h）
AudioEngine_Outline.md          # [同步] 更新 AudioCenter 框架与插件扩展机制描述
```

---

## 3. 逐模块详细实施规范

### Step 1：反转诊断层（`core/graph_node.h` + `plugins/` + `diag/graph_diagnostics.cpp`）

#### 3.1 `core/graph_node.h` 新增私有 `DiagWriter` 与 `Node::inspect()`

为避免跨平台 `std::size_t` / `std::uint64_t` / `unsigned long` 重载二义性，`DiagWriter` 使用显式类型方法名（置于 `namespace aereborn`，放在 `Node` 声明之前）：

```cpp
/// @brief Receive structured diagnostic fields emitted by a node on the control thread.
class DiagWriter
{
  public:
    virtual ~DiagWriter() = default;

    /// @brief Emit a boolean field into the current object.
    virtual void field_bool(const char *key, bool value) = 0;
    /// @brief Emit a signed integer field into the current object.
    virtual void field_int(const char *key, std::int64_t value) = 0;
    /// @brief Emit an unsigned integer field into the current object.
    virtual void field_uint(const char *key, std::uint64_t value) = 0;
    /// @brief Emit a floating-point field into the current object.
    virtual void field_double(const char *key, double value) = 0;
    /// @brief Emit a string field into the current object.
    virtual void field_string(const char *key, const char *value) = 0;
    /// @brief Emit a null field into the current object.
    virtual void field_null(const char *key) = 0;

    /// @brief Start a nested object. Pass non-null key inside an object, or nullptr for an array element.
    virtual void begin_object(const char *key = nullptr) = 0;
    /// @brief Close the current nested object.
    virtual void end_object() = 0;
    /// @brief Start a nested array field inside the current object.
    virtual void begin_array(const char *key) = 0;
    /// @brief Close the current nested array.
    virtual void end_array() = 0;
};
```

在 `Node` 类公开区追加默认空实现：

```cpp
    /// @brief Emit node-specific diagnostic fields into a snapshot on the control thread.
    /// @note Runs outside the render path. Default emits no extra fields.
    virtual void inspect(DiagWriter & /*out*/) const {}
```

#### 3.2 内置节点实现 `inspect(DiagWriter &out) const override`

各节点的输出字段名、顺序、`null` 规则必须与原 `diag/graph_diagnostics.cpp` **100% 一致**：

1. **`Capture` 与 `Playback`（`plugins/endpoint.{h,cpp}`）**
   在 `plugins/endpoint.cpp` 匿名命名空间提供共享辅助函数：
   ```cpp
   template <class Endpoint>
   void inspect_endpoint_queue(DiagWriter &out, const Endpoint &endpoint, const char *loss_key, std::size_t lost)
   {
       const auto is_online = endpoint.online();
       const auto cap = endpoint.capacity();
       std::size_t frames = 0;
       out.begin_object("queue");
       out.field_bool("bound", endpoint.bound());
       out.field_bool("online", is_online);
       out.field_bool("steady", is_online && endpoint.steady());
       out.field_uint("capacity", cap);
       if (cap && endpoint.estimate_queued_frames(frames))
           out.field_uint("frames", frames);
       else
           out.field_null("frames");
       out.field_uint(loss_key, lost);
       out.end_object();
   }
   ```
   * `Capture::inspect(DiagWriter &out) const` 调用 `inspect_endpoint_queue(out, *this, "underrun", underrun_frames());`。
   * `Playback::inspect(DiagWriter &out) const` 调用 `inspect_endpoint_queue(out, *this, "overflow", overflow_frames());`。

2. **`Matrix`（`plugins/matrix.{h,cpp}`）**
   ```cpp
   void Matrix::inspect(DiagWriter &out) const
   {
       out.field_double("gain", gain());
   }
   ```

3. **`Mixer`（`plugins/mixer.{h,cpp}`）**
   ```cpp
   void Mixer::inspect(DiagWriter &out) const
   {
       out.begin_array("slots");
       for (std::size_t i = 0; i < inputs_.size(); ++i)
       {
           out.begin_object();
           out.field_bool("high", high_priority(i));
           out.field_bool("muted", muted(i));
           out.field_bool("suppressed", suppressed(i));
           out.end_object();
       }
       out.end_array();
   }
   ```

4. **`Player`（`plugins/player.{h,cpp}`）**
   ```cpp
   void Player::inspect(DiagWriter &out) const
   {
       out.begin_object("player");
       out.field_uint("capacity", capacity());
       out.begin_array("slots");
       for (std::size_t i = 0; i < voice_count_; ++i)
       {
           const auto &s = slot(i);
           const auto st = s.status();
           std::size_t frames = 0;
           out.begin_object();
           out.field_bool("online", st.online);
           out.field_bool("high", st.high_priority);
           if (st.online && s.estimate(frames))
               out.field_uint("frames", frames);
           else
               out.field_null("frames");
           out.end_object();
       }
       out.end_array();
       out.end_object();
   }
   ```

5. **`Convert`**：保持默认空实现，无需修改。

#### 3.3 精简 `diag/graph_diagnostics.cpp`

* 删除 `#include "plugins/matrix.h"`、`#include "plugins/mixer.h"`、`#include "plugins/player.h"` 以及模板函数 `write_json_queue`。
* 在匿名命名空间实现 `JsonDiagWriter final : public DiagWriter`：
  * **关键细节**：`write_json_node()` 在调用 `node.inspect(writer)` 之前已经写入了 `"outputs":[...]`，即外层节点 JSON 对象此时**非空**。因此 `JsonDiagWriter` 内部逗号状态栈 `std::vector<bool> first_` 必须初始化为 `{false}`（顶层第一个发出的字段/对象/数组之前必须先输出 `,`）。
  * 每次 `begin_object(key)` / `begin_array(key)`：先输出分隔符（若 `!first_.back()` 则写 `,`，否则置 `first_.back() = false`），若有 `key` 则写 `"key":`，再写 `{` 或 `[`，并 `first_.push_back(true)`。
  * 每次 `end_object()` / `end_array()`：`first_.pop_back()`，再写 `}` 或 `]`。
  * 每次 `field_*`：先输出分隔符与 `"key":`，再写值；`field_double` 复用 `out` 流已设置的 `std::locale::classic()` 与 `std::setprecision(std::numeric_limits<float>::max_digits10)`，确保非有限值保护（如 `!std::isfinite(value)` 写 `null`）；`field_string` 复用现有 `write_json_string`。
* 在 `write_json_node()` 中将原有的 5 个 `dynamic_cast` 分支整体替换为两行：
  ```cpp
  JsonDiagWriter writer(out);
  node.inspect(writer);
  ```
* `entry.device.state`（`"device_status":{...}`）的写出逻辑保持不变。

---

### Step 2：重构对外头文件与建立私有桥（`include/` + `app/center_access.h`）

#### 3.4 新增 `include/audio_center.h`（永久冻结）

```cpp
#ifndef AEREBORN_AUDIO_CENTER_H
#define AEREBORN_AUDIO_CENTER_H

#include "audio_types.h"
#include <memory>
#include <string>

namespace aereborn
{

class CommandQueue;
class GraphService;
class DeviceService;
class PlayerService;
struct CenterAccess;

/// @brief Host framework owning an audio graph, its control thread, and its runtime lifecycle.
/// @note Control calls serialize on an internal control thread and may block. Validation and
///       operation failures throw Error. Allocation and thread creation exceptions propagate.
/// @note Plugin and endpoint creation/control functions are declared in audio_plugins.h.
class AudioCenter
{
  public:
    /// @brief Construct a graph host with the given software clock period.
    /// @param period Duration of one engine tick.
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit AudioCenter(BlockPeriod period = BlockPeriod::INR_10MS);

    /// @brief Unbind all endpoints, finalize recordings, and stop the software clock.
    /// @pre All external calls on this instance have returned.
    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    /// @brief Read the graph-side specification of an output port.
    /// @param port Handle selecting the source output port.
    PortSpec output_spec(NodeId port) const;

    /// @brief Stage a connection between ports with identical sample rate, channel count and sample format.
    /// @param from Source output port.
    /// @param to Destination input port.
    /// @throws Error RetCode::INVFMT if the port specifications differ.
    void connect(NodeId from, NodeId to);

    /// @brief Stage removal of the given connection.
    /// @param from Source output port.
    /// @param to Destination input port.
    void disconnect(NodeId from, NodeId to);

    /// @brief Stage removal of the connection at the destination input.
    /// @param to Destination input port.
    /// @note After commit, unpaused outputs without a source receive silence while the graph runs.
    void disconnect(NodeId to);

    /// @brief Remove a node and its connections from the draft.
    /// @param node Handle with port index zero.
    /// @note Endpoint removal unbinds immediately, including when an old plan still contains it.
    void remove(NodeId node);

    /// @brief Stage a node pause or resume for the next commit.
    /// @param node Handle with port index zero.
    /// @param paused True to pause, false to resume.
    void set_paused(NodeId node, bool paused);

    /// @brief Publish the draft and reconcile backend starts and stops while running.
    /// @note Graph preparation failure retains the current plan. If a backend fails to start
    ///       after publication, the new plan remains current and the graph stops. Hardware endpoints
    ///       with recovery enabled handle their start failures locally.
    void commit();

    /// @brief Commit pending edits, start the backends in the plan, and start the clock.
    void start();

    /// @brief Stop the backends and clock. WAV and callback outputs drain and pull sinks discard queued audio.
    /// @note Player voices close their WAV files. Fixed WAV endpoints retain their open files.
    void stop() noexcept;

    /// @brief Describe the configured graph as JSON with live backend metrics and committed execution order.
    std::string dump_json() const;

  private:
    friend struct CenterAccess;

    std::unique_ptr<CommandQueue> commands_;
    std::unique_ptr<GraphService> graph_;
    std::unique_ptr<DeviceService> devices_;
    std::unique_ptr<PlayerService> players_;
};

} // namespace aereborn

#endif // AEREBORN_AUDIO_CENTER_H
```

#### 3.5 新增 `include/audio_plugins.h`（统一收拢全部插件与端点对外接口）

* 头文件保护宏：`AEREBORN_AUDIO_PLUGINS_H`。
* 首行包含 `#include "audio_center.h"` 以及 `<chrono>`、`<cstddef>`、`<initializer_list>`、`<string>`、`<vector>`。
* 完整保留原 `include/audio_interface.h` 中的全部 Doxygen 注释，按 4 个清晰分区组织（所有函数首参均为 `AudioCenter &center`）：

| 分区 | 包含的类型与自由函数 |
| :--- | :--- |
| **1. 硬件设备** | `enum class DevFlags`（含 `operator\|`、`operator&`、`has_flag`）、`struct DevConfig`、`using DeviceNotifyCallback`<br>`NodeId create_idev(AudioCenter &center, const DevConfig &config = {}, DevFlags flags = DevFlags::NONE);`<br>`NodeId create_odev(AudioCenter &center, const DevConfig &config = {}, DevFlags flags = DevFlags::NONE);`<br>`void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data = nullptr);` |
| **2. 文件、回调与推拉 I/O** | `NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat = 0);`<br>`NodeId create_owav(AudioCenter &center, const std::string &path, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE}, std::chrono::seconds segment_duration = std::chrono::seconds(0));`<br>`NodeId create_icallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data = nullptr, std::chrono::microseconds io_period = std::chrono::milliseconds(10));`<br>`NodeId create_ocallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data = nullptr, std::chrono::microseconds io_period = std::chrono::milliseconds(10));`<br>`NodeId create_ipush(AudioCenter &center, PortSpec spec, std::chrono::microseconds io_period = std::chrono::milliseconds(10));`<br>`NodeId create_opull(AudioCenter &center, PortSpec spec, std::chrono::microseconds io_period = std::chrono::milliseconds(10));`<br>`std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept;`<br>`std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept;` |
| **3. 多音轨播放器** | `NodeId create_player(AudioCenter &center, BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2, std::size_t voices = 6, std::chrono::microseconds io_period = std::chrono::milliseconds(10));`<br>`void play(AudioCenter &center, NodeId player, const std::string &path, int repeat = 0, bool high_priority = false, float gain = -1.0f);`<br>`void stop_play(AudioCenter &center, NodeId player, const std::string &path);`<br>`void stop_play(AudioCenter &center, NodeId player);`<br>`void stop_play(AudioCenter &center, const std::string &path);`<br>`void set_player_gain(AudioCenter &center, float gain);` |
| **4. DSP 处理节点** | `class ChannelMap`（内容原样迁入，注释中 `AudioCenter::create_matrix()` 同步改为 `create_matrix()`）<br>`NodeId create_mixer(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs);`<br>`void set_muted(AudioCenter &center, NodeId mixer_port, bool muted);`<br>`void set_high_priority(AudioCenter &center, NodeId mixer_port, bool high);`<br>`NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain = 1.0f);`<br>`void set_gain(AudioCenter &center, NodeId matrix, float gain);`<br>`NodeId create_convert(AudioCenter &center, PortSpec input, PortSpec output);` |

* **删除 `include/audio_interface.h`**。

#### 3.6 新增私有友元桥 `app/center_access.h`

```cpp
#ifndef AEREBORN_APP_CENTER_ACCESS_H
#define AEREBORN_APP_CENTER_ACCESS_H

#include "audio_center.h"
#include "core/command_queue.h"
#include "graph_service.h"
#include <cassert>
#include <memory>
#include <utility>

namespace aereborn
{

class DeviceService;
class PlayerService;

/// @brief Internal friend bridge granting plugins and tests controlled access to AudioCenter services.
struct CenterAccess
{
    /// @brief Execute fn synchronously on AudioCenter's control thread.
    template <class Fn>
    static auto sync(const AudioCenter &center, Fn &&fn) -> decltype(fn())
    {
        return center.commands_->sync(std::forward<Fn>(fn));
    }

    /// @brief Access GraphService on the control thread.
    static GraphService &graph(AudioCenter &center) noexcept
    {
        assert(center.commands_->on_thread());
        return *center.graph_;
    }

    /// @brief Access DeviceService on the control thread.
    static DeviceService &devices(AudioCenter &center) noexcept
    {
        assert(center.commands_->on_thread());
        return *center.devices_;
    }

    /// @brief Access PlayerService on the control thread.
    static PlayerService &players(AudioCenter &center) noexcept
    {
        assert(center.commands_->on_thread());
        return *center.players_;
    }

    /// @brief Retain a caller-driven transfer binding from any application thread.
    static std::shared_ptr<NodeBinding> find_transfer_binding(AudioCenter &center, NodeId node) noexcept
    {
        return center.graph_->find_transfer_binding(node);
    }
};

} // namespace aereborn

#endif // AEREBORN_APP_CENTER_ACCESS_H
```

---

### Step 3：精简 `GraphService` 与拆分 `app/` 实现

#### 3.7 精简 `app/graph_service.{h,cpp}`

* **删除**所有具体插件方法与头文件：
  * 从 `app/graph_service.h` 删除：`create_mixer`、`create_matrix`、`create_convert`、`set_gain`、`set_muted`、`set_high_priority`。
  * 从 `app/graph_service.cpp` 删除上述 6 个实现以及 `#include "plugins/convert.h"`、`#include "plugins/matrix.h"`、`#include "plugins/mixer.h"`。
* **公开通用节点原语**（放入 `GraphService` `public:` 区）：
  * 将已有的私有 `NodeId add_node(std::unique_ptr<Node> node);` 提升为 `public`，并补齐 Doxygen 注释（`@pre Call on the control thread.`）。
  * 新增类型安全节点查询模板：
    ```cpp
    /// @brief Borrow a draft node as a concrete type on the control thread.
    /// @throws Error RetCode::EPORT for nonzero port, RetCode::ENODE if absent, or RetCode::ETYPE if type mismatches.
    template <class T> T &node(NodeId id)
    {
        assert(commands_.on_thread());
        return *engine_.node<T>(id);
    }
    ```
  * 注意：`app/graph_service.h` 此前仅前向声明 `CommandQueue`；若在头文件模板内 `assert(commands_.on_thread())`，要么在 `graph_service.h` 中 `#include "core/command_queue.h"`，要么提供私有非模板校验函数 `void assert_on_thread() const noexcept;` 在 `.cpp` 内断言并由 `node<T>()` 调用（**推荐后者**，保持 `graph_service.h` 最小包含集）。

#### 3.8 精简 `app/audio_center.cpp`

只保留 `AudioCenter` 自身构造、析构及 10 个核心成员转发，移除全部后端头文件和 `ActiveBinding` / `PassiveBinding`：

* `#include "audio_center.h"`、`#include "core/command_queue.h"`、`#include "device_service.h"`、`#include "graph_service.h"`、`#include "player_service.h"`。
* 保留：
  * `AudioCenter::AudioCenter(BlockPeriod period)`
  * `AudioCenter::~AudioCenter() noexcept`
  * `output_spec`、`connect`、`disconnect(from, to)`、`disconnect(to)`、`remove`、`set_paused`、`commit`、`start`、`stop`、`dump_json`。

#### 3.9 新增 `app/audio_plugins.cpp`

集中实现 `include/audio_plugins.h` 中声明的全部自由函数，彻底隔离插件依赖：

* 包含头：`audio_plugins.h`、`center_access.h`、`device_service.h`、`player_service.h`、`backend/{callback_capture,callback_playback,pull_playback,push_capture,wav_backend}.h`、`plugins/{convert,matrix,mixer}.h`。
* 匿名命名空间迁入原 `app/audio_center.cpp` 的：
  * `wav_io_period`、`bind_driver`、`ActiveBinding`、`PassiveBinding`、`PushBinding`、`PullBinding`、`add_pcm_endpoint`。
  * `transfer_pcm` 改为接收 `AudioCenter &center`，内部调用 `CenterAccess::find_transfer_binding(center, node)`。
* 自由函数实现要点：
  * **硬件设备**：经 `CenterAccess::sync(center, ...)` 转发到 `CenterAccess::devices(center).create_idev(CenterAccess::graph(center), config, flags)` / `create_odev(...)` / `set_callback(...)`。
  * **播放器**：经 `CenterAccess::sync(center, ...)` 转发到 `CenterAccess::players(center).create_player(CenterAccess::graph(center), ...)` / `play(CenterAccess::graph(center), ...)` / `stop_play(...)` / `set_gain(gain)`。
  * **WAV / 回调 / 推拉**：与原 `AudioCenter::create_*` / `push` / `pull` 逻辑 100% 一致，仅把 `commands_->sync` 与 `*graph_` 替换为 `CenterAccess::sync` 与 `CenterAccess::graph(center)`。
  * **DSP 插件**：
    ```cpp
    NodeId create_mixer(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs)
    {
        return CenterAccess::sync(center, [&] {
            return CenterAccess::graph(center).add_node(std::make_unique<Mixer>(bandwidth, channels, inputs));
        });
    }

    void set_muted(AudioCenter &center, NodeId mixer_port, bool muted)
    {
        CenterAccess::sync(center, [&] {
            CenterAccess::graph(center).node<Mixer>(mixer_port.base()).set_muted(mixer_port.port(), muted);
        });
    }

    void set_high_priority(AudioCenter &center, NodeId mixer_port, bool high)
    {
        CenterAccess::sync(center, [&] {
            CenterAccess::graph(center).node<Mixer>(mixer_port.base()).set_high_priority(mixer_port.port(), high);
        });
    }

    NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain)
    {
        return CenterAccess::sync(center, [&] {
            const auto &coefficients = map.coefficients();
            return CenterAccess::graph(center).add_node(std::make_unique<Matrix>(
                bandwidth, map.input_channels(), map.output_channels(),
                View<const float>{coefficients.data(), coefficients.size()}, gain));
        });
    }

    void set_gain(AudioCenter &center, NodeId matrix, float gain)
    {
        CenterAccess::sync(center, [&] {
            CenterAccess::graph(center).node<Matrix>(matrix).set_gain(gain);
        });
    }

    NodeId create_convert(AudioCenter &center, PortSpec input, PortSpec output)
    {
        return CenterAccess::sync(center, [&] {
            return CenterAccess::graph(center).add_node(std::make_unique<Convert>(input, output));
        });
    }
    ```

#### 3.10 更新其余内部引用与 `CMakeLists.txt`

* `app/channel_map.cpp`：将 `#include "audio_interface.h"` 改为 `#include "audio_plugins.h"`。
* `app/device_service.h`：将 `#include "audio_interface.h"` 改为 `#include "audio_plugins.h"`（`device_service.cpp` 和 `player_service.{h,cpp}` 无需任何改动）。
* `CMakeLists.txt`：在 `add_library(aereborn STATIC ...)` 中新增 `app/audio_plugins.cpp`。

---

### Step 4：新增测试插件辅助工具并迁移全量示例与测试

#### 3.11 新增 `tests/support/test_center.h`

供所有库内测试无需修改 `AudioCenter` 或 `audio_plugins.h`，直接挂载任意继承自 `Node` / `NodeT<I, O>` 的测试插件（如 `Tone`、`PeakMeter` 等）：

```cpp
#ifndef AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
#define AEREBORN_TESTS_SUPPORT_TEST_CENTER_H

#include "app/center_access.h"
#include <memory>
#include <type_traits>
#include <utility>

namespace aereborn
{

/// @brief Construct and register a custom test Node inside AudioCenter on the control thread.
template <class T, class... Args>
NodeId add_test_node(AudioCenter &center, Args &&...args)
{
    static_assert(std::is_base_of<Node, T>::value, "Test plugin must derive from Node");
    return CenterAccess::sync(center, [&] {
        return CenterAccess::graph(center).add_node(std::make_unique<T>(std::forward<Args>(args)...));
    });
}

/// @brief Invoke fn on a typed draft Node inside AudioCenter's control thread.
/// @throws Error RetCode::EPORT, RetCode::ENODE, or RetCode::ETYPE on handle mismatch.
template <class T, class Fn>
auto with_test_node(AudioCenter &center, NodeId id, Fn &&fn) -> decltype(fn(std::declval<T &>()))
{
    return CenterAccess::sync(center, [&] {
        return fn(CenterAccess::graph(center).node<T>(id));
    });
}

} // namespace aereborn

#endif // AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
```

#### 3.12 迁移所有 `examples/` 与 `tests/`

1. **头文件替换**：
   * 全局搜索 `#include "audio_interface.h"`，替换为 `#include "audio_plugins.h"`（若某个纯框架隔离编译测试只测 `AudioCenter` 本身，则改为 `#include "audio_center.h"`）。
2. **调用形式迁移**（将 `center.fn(args...)` 统一改为 `fn(center, args...)`）：
   * 硬件：`create_idev`、`create_odev`、`set_device_callback`
   * I/O：`create_iwav`、`create_owav`、`create_icallback`、`create_ocallback`、`create_ipush`、`create_opull`、`push`、`pull`
   * 播放器：`create_player`、`play`、`stop_play`、`set_player_gain`
   * DSP：`create_mixer`、`set_muted`、`set_high_priority`、`create_matrix`、`set_gain`、`create_convert`
   * 保持成员调用不变的 10 个宿主方法：`output_spec`、`connect`、`disconnect`、`remove`、`set_paused`、`commit`、`start`、`stop`、`dump_json`。
3. **补充新增回归测试**：
   * **公共头隔离编译验证**：在仅暴露 `include/` 的测试目标中验证：
     * 单独 `#include "audio_center.h"` 可正常构造 `AudioCenter` 并调用框架方法；
     * `#include "audio_plugins.h"` 可正常调用全部插件自由函数；
     * `core/`、`plugins/`、`backend/` 内部符号均不可见。
   * **自定义测试插件端到端用例**：使用 `tests/support/test_center.h` 定义一个带私有参数并重写 `inspect(DiagWriter &)` 的测试 `Node`：
     * 通过 `add_test_node` 挂载到 `AudioCenter` 并与正式 `Mixer` / `Matrix` 连线运行；
     * 通过 `with_test_node` 读写参数并验证生效；
     * 验证 `dump_json()` 自动包含该测试节点发出的自定义 JSON 字段；
     * 验证对错误类型调用 `with_test_node` 抛 `RetCode::ETYPE`，对已 `remove()` 节点调用抛 `RetCode::ENODE`，对非零端口调用抛 `RetCode::EPORT`。

---

### Step 5：同步常青文档

1. **`CODING_GUIDELINES.md`**：
   * 第 2 节：同步确认内部头名称为 `core/audio_primitives.h`（清理任何残余的 `core/types.h` 引用），补充 `include/` 三头文件职责（`audio_types.h`、`audio_center.h`、`audio_plugins.h`）。
2. **`AudioEngine_Outline.md`**：
   * 更新对外接口章节：说明 `AudioCenter` 作为固定图宿主（`include/audio_center.h`），全部插件/端点配置与自由函数位于 `include/audio_plugins.h`（实现收拢于 `app/audio_plugins.cpp`），内部经 `app/center_access.h` 派发。
   * 说明节点诊断采用 `Node::inspect(DiagWriter &)` 自描述反转，新增插件无需修改 `AudioCenter`、`GraphService` 或 `diag/graph_diagnostics.cpp`。

---

## 4. 验收清单

实施完成后，必须逐项确认以下全部条件通过：

- [ ] **公开头精简与隔离**：`include/` 目录下**仅有** `audio_types.h`、`audio_center.h`、`audio_plugins.h` 三个文件；仓库内不再存在 `audio_interface.h` 引用；纯公共头测试在无私有头路径下编译零警告通过。
- [ ] **零插件硬编码残留**：
  - `include/audio_center.h` 与 `app/audio_center.cpp` 中不包含任何 `Mixer` / `Matrix` / `Convert` / `Wav` / `Callback` / `Push` / `Pull` / `DevConfig` 声明或引用；
  - `app/graph_service.{h,cpp}` 中无 `#include "plugins/..."` 且无具体插件创建/调参方法；
  - `diag/graph_diagnostics.cpp` 中无 `#include "plugins/matrix.h"` / `mixer.h` / `player.h` 及对应的节点 `dynamic_cast`。
- [ ] **JSON 快照零回归**：所有现有 `diag` 与 `public` 诊断测试无需修改期望字段即全部通过（字段名、顺序、`null` 与精度完全一致）。
- [ ] **测试插件闭环通过**：新增的测试插件挂载、参数访问、错误码校验（`ENODE` / `ETYPE` / `EPORT`）及自定义 `inspect()` 诊断输出用例全绿。
- [ ] **全量构建与 CTest**：在 Debug 与 Release 配置下重新构建并通过全量 `ctest --output-on-failure`（含热路径零堆分配与多线程推拉/设备/播放器回归测试）。