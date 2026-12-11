# AEReborn 设计简化与优化建议

本文档基于对 `include/`、`source/`、`tools/ae-ctl/` 及 `tests/regression/allocation_tests.cpp` 的完整代码审计整理而成，目标是从**顶层流程框架**到**变量与成员设计**全面简化复杂度，同时严格守住以下工程约束：

- **实时音频线程安全**：`Node::process()` 与音频工作线程保持无锁、零堆分配、无阻塞 I/O。
- **控制面零分配停机与 OOM 回滚**：保留 `CommandQueue::sync()`、`AudioCenter::stop()`、`~AudioCenter()` 的零堆分配，以及 `allocation_tests.cpp` 验证的全部回滚不变量。
- **公开 API 与语言标准**：保持 C++14 兼容与现有公开行为契约不变。

---

## 总览

| 编号 | 层次 | 优化主题 | 收益 | 风险 | 建议批次 |
| --- | --- | --- | --- | --- | --- |
| #1 | 架构边界 | 将 `SourceSession` 从 `net_service.cpp` 拆入 `source/net/` | 高 | 低 | 第二批 |
| #2 | 架构边界 | 收拢 `jitter_buffer.h` 中的接收时序策略常量 | 中 | 低 | 第二批 |
| #3 | 架构边界 | 按平台拆分 `device_monitor.cpp`，去除头文件条件编译泄漏与多余回调层 | 中高 | 低 | 第三批 |
| #4 | 架构边界 | 合并 `source/backend/` 中 4 对高度雷同的小适配器文件 | 中高 | 低 | 第二批 |
| #5 | 跨层抽象 | 抽出 `Capture`/`Playback` 公共基类 `Endpoint`，消除跨 3 层双指针分支 | 很高 | 中 | 第一批 |
| #6 | 跨层抽象 | 收窄 `Backend` 接口：`on_open` 返回 `OpenConfig`、去除诊断 `dynamic_cast` | 很高 | 中 | 第一批 |
| #7 | 跨层抽象 | 将 `NetEncoder`/`NetDecoder` 去虚化为具体值类型 | 高 | 低 | 第二批 |
| #8 | 跨层抽象 | `DeviceService` 自管理绑定、`DeviceBinding` 拆分、`GraphService` 去 `shared_ptr` 泛化 | 很高 | 中 | 第一批 |
| #9 | 跨层抽象 | 合并 `Engine` 的三层 PIMPL（`Graph`/`Runner`/`Clock`）为单层 `Impl` | 中 | 低 | 第三批 |
| #10 | 模块内部 | 清理 `Matrix` 中已失效的多块斜坡死代码与冗余成员 | 高 | 低 | 第三批 |
| #11 | 模块内部 | 反转 `PlaybackSlot::draining_` 为 `keep_active_`，移除 `network_playback` 透传参数 | 中高 | 低 | 第三批 |
| #12 | 模块内部 | 将 `Histogram` 中散落的时钟偏斜估计收拢为 `SkewEstimator` | 中 | 低 | 第三批 |
| #13 | 模块内部 | 统一 `PlayerService` 声道回收逻辑，消除 `play()` 无谓阻塞等待读盘线程 | 中高 | 低 | 第三批 |
| #14 | 模块内部 | 替换 `DiagService::prune_meters()` 异常探测，拆分 `detach_meters()` | 中 | 低 | 第三批 |
| #15 | 模块内部 | 收敛 `AlsaBackend` 配置函数与 I/O 恢复分支、`WasapiBackend` COM 检查与 `Failure` 传参 | 中 | 低 | 第三批 |
| #16 | 命令行工具 | 拆解 `tools/ae-ctl/diag_view.cpp`（1774 行），删除死接口并统一分发 | 高 | 低 | 第四批 |
| #17 | 命令行工具 | 简化 `term_ui` 表格列定义与不可达宽字符代码，精简 `ae_ctl` 命令分发 | 中高 | 低 | 第四批 |
| #18 | 变量与成员 | 瘦身 `JitterBuffer::Slot`（48B → 12B/槽）并原地复用存储 | 高 | 低 | 第二批 |
| #19 | 基础原语 | 补全 `frame_bytes(PortSpec)`、`ByteBlock::subblock()` 与 `OBBlock::clear()` | 中高 | 极低 | 第三批 |
| #20 | 变量与成员 | 清理 `ActiveBackend::has_input_`、`ChannelMap` move 不变量、`MuteRule` 哨兵等局部冗余 | 中 | 极低 | 第三批 |

---

## 一、架构与模块边界层

### #1 将 `SourceSession` 从 `net_service.cpp` 拆入 `source/net/`
- **涉及位置**：
  - `source/app/net_service.cpp:28-48` (`RxScratch`), `60-70` (`Wakeup`), `94-119` (`RxStats`, `SourceSnapshot`), `121-744` (`SourceSession`)
  - `source/app/net_service.h:25, 76` (`struct RxScratch;`, `std::unique_ptr<RxScratch> rx_scratch_;`)
- **现状与问题**：
  - `net_service.cpp` 达 1616 行，把约 670 行纯媒体接收状态机（jitter 入队/裁切、ASRC、PLC/淡入、声道映射、重采样、EOS drain、快照生成）和 Asio UDP socket / 定时器聚合 / `NodeBinding` 混在同一个 `app/` 文件中。
  - `SourceSession` 完全不依赖 Asio、UDP 或 `GraphService`，却因此无法独立单测；同时 `NetService` 被迫前向声明并堆分配 `std::unique_ptr<RxScratch>`。
- **简化方案**：
  1. 将 `RxScratch`、`Wakeup`、`RxStats`、`SourceSnapshot`、`SourceSession` 迁入 `source/net/rx_session.{h,cpp}`（与 `jitter_buffer`、`jitter_histogram`、`net_codec` 归位同层）。
  2. `NetService` 直接以值成员持有 `RxScratch rx_scratch_;`，消除一次堆分配与指针间接层。

### #2 收拢 `jitter_buffer.h` 中的接收时序策略常量
- **涉及位置**：
  - `source/net/jitter_buffer.h:12-35, 85-105`
  - `source/net/jitter_histogram.cpp:3`
  - `source/plugins/net_node.cpp:3`
- **现状与问题**：
  - `jitter_buffer.h` 定义了 10 个接收时序策略常量/函数（`net_floor_margin_ms`、`net_refill_slack`、`net_plc_lead_ms`、`net_idle_timeout`、`net_restart_gap`、`net_scaled_target_ms`、`net_max_target_ms`、`net_max_buffer_ms`、`net_rebuffer_delay_ms`、`net_standby_delay_ms`），但 `jitter_buffer.cpp` 完全未使用它们。
  - `jitter_histogram.cpp` 和图节点 `net_node.cpp` 仅为读取这些常量被迫 `#include "net/jitter_buffer.h"`。
- **简化方案**：
  - 将 `net_jitter_slots = 64` 与接收策略常量统一移至 `source/net/net_protocol.h`（或独立的 `source/net/net_policy.h`），移除 `jitter_histogram.cpp` 和 `net_node.cpp` 对 `jitter_buffer.h` 的依赖，让 `JitterBuffer` 回归纯粹的环形包缓冲。

### #3 按平台拆分 `device_monitor.cpp`，消除头文件条件编译泄漏与多余回调嵌套
- **涉及位置**：
  - `source/app/device_monitor.h:9-11, 47-63`
  - `source/app/device_monitor.cpp:9, 39-60, 69-639`
  - `source/CMakeLists.txt`
- **现状与问题**：
  1. `device_monitor.cpp` 将 Linux udev（255 行）与 Windows WASAPI/IOCP（307 行）塞在同一 639 行文件中；更糟的是，`device_monitor.h` 用 `#if AEREBORN_OS_LINUX` 控制 `wake_fd_`/`worker_`，而 `.cpp` 用 `#if AEREBORN_OS_LINUX && defined(AEREBORN_HAS_UDEV)`，导致无 `libudev` 的 Linux 构建在类里留下未使用的成员。
  2. `DeviceMonitor::start()` 到事件派发套了三层 `std::function`：`DeviceService` 传入 lambda → 堆分配 `shared_ptr<EventSink>` → 包成第二个 `std::function` 传给 `subscribe()` → 事件到达时再包成第三个 `std::function` 交给 `CommandQueue::post()`。
- **简化方案**：
  1. 参照 `alsa_backend.cpp` / `wasapi_backend.cpp`，在 `source/CMakeLists.txt` 中按平台选编 `device_monitor_udev.cpp` / `device_monitor_win.cpp` / `device_monitor_null.cpp`，并在 `device_monitor.h` 中以单个 `struct Impl` 隐藏平台成员，彻底去除头文件 `#ifdef`。
  2. 内部改用单一 `dispatch(RawDeviceEvent)` 成员方法，消除中间一层 `std::function` 包装。

### #4 合并 `source/backend/` 中 4 对高度雷同的小适配器文件
- **涉及位置**：
  - `source/backend/push_capture.{h,cpp}` (41 + 52 行) 与 `source/backend/pull_playback.{h,cpp}` (39 + 54 行)
  - `source/backend/callback_capture.{h,cpp}` (38 + 32 行) 与 `source/backend/callback_playback.{h,cpp}` (38 + 29 行)
  - `source/backend/backend.h:126-154` (`PassiveBackend`)
- **现状与问题**：
  - `PushSource` 与 `PullSink` 是 `PassiveBackend` 仅有的两个子类，各自重复了 `spec_` 成员、构造校验、1 行 `bind()` 和 `ByteBlock` 参数校验。
  - `UsrCapture` 与 `UsrPlayback` 四个文件共 137 行，除了 `on_read`/`on_write` 5 行外几乎完全对称（而 `wav_backend.{h,cpp}` 已将 `WavCapture`/`WavPlayback` 放在同一对文件中）。
- **简化方案**：
  - 将 `const PortSpec spec_`、构造校验、`validate_block()` 与非模板 `bind_pcm()` 上提到 `PassiveBackend`（可移除 `backend.h` 中的 `<algorithm>` 依赖和内联模板）。
  - 合并为 `passive_backend.{h,cpp}` 和 `callback_backend.{h,cpp}`（对外保留 `PushSource`/`PullSink`/`UsrCapture`/`UsrPlayback` 类名），净减 4 个文件。

---

## 二、跨层抽象、类层次与控制流层

### #5 统一 `Capture` 与 `Playback` 的公共基类 `Endpoint`，消除跨 3 层双指针分支
- **涉及位置**：
  - `source/plugins/endpoint.{h,cpp}` (`Capture`, `Playback`, `prepare_ring`, `inspect_endpoint_queue`)
  - `source/backend/backend.{h,cpp}` (`capture_`, `playback_`, `backend.cpp:35-182`)
  - `source/app/device_service.cpp:130-135, 144, 205-206, 453-454` (`DeviceBinding`)
- **现状与问题**：
  - **Plugins 层**：`Capture` 和 `Playback` 各自独立继承 `NodeT`，重复了 9 个完全相同的成员（`io_period_`、`io_frames_`、`clock_`、`period_`、`ring_`、`backend_bound_`、`gate_`、`primed_`、丢帧计数）和 12 个相同方法，迫使 `endpoint.cpp` 用模板函数和 `std::size_t *playback_prefill = nullptr` 复用逻辑。
  - **Backend 层**：因无公共基类，`Backend` 被迫同时存 `Capture *capture_` 和 `Playback *playback_`，在 `backend.cpp` 里写了 12 处 `capture_ ? capture_->x() : playback_->x()`。
  - **App 层**：`DeviceBinding` 再次同时存 `capture_` 和 `playback_` 并在 `bind()` 中 `dynamic_cast<Capture *>`（尽管 `create_device<Endpoint>` 编译期已确定方向），且 `unbind()` 将 `capture_` 置空后 `is_capture()` 会静默变为 `false`。
- **简化方案**：
  - 抽出非模板基类 `Endpoint : public Node`，统一管理 `spec_`、`ring_`、`gate_`、`primed_`、`prefill_frames_` 与所有通用方法；`Capture` 和 `Playback` 继承 `Endpoint`，仅保留方向特化接口和 `final` 的 `process()`（零 RT 额外开销）。
  - `Backend` 改为持有单一 `Endpoint *` + `bool capture_`；`DeviceBinding` 改为持有单一 `Node *` + `const bool capture_`。

### #6 收窄 `Backend` 接口，消除 `on_open()` 隐藏副作用与诊断层 `dynamic_cast`
- **涉及位置**：
  - `source/backend/backend.h:22-122, 225-229`
  - `source/backend/backend.cpp:65-86, 301-325`
  - `source/diag/graph_diagnostics.cpp:27-36, 150-181`
  - 各驱动的 `on_open()`：`callback_capture.cpp`、`callback_playback.cpp`、`null_backend.cpp`、`wav_backend.cpp`、`wasapi_backend.cpp`、`alsa_backend.cpp`
- **现状与问题**：
  1. **隐藏侧信道**：`on_open()` 返回 `Result<PortSpec>`，却要求子类暗中调用 `set_device_max_frames()`。导致 7 个后端里有 6 个重复计算 `endpoint_batch_limit`/`frames_in_period`，而 `bind_endpoint()` 紧接着又重算一遍；`Backend::prepare()` 暗中读取成员 `device_max_frames_`。
  2. **过宽的 `protected` 接口**：`Backend` 有 28 个 `protected` 方法，其中约 22 个仅供 `PassiveBackend`/`ActiveBackend` 内部使用，却暴露给了所有驱动子类；`needs_fir()` 与公开 `uses_resampler()` 完全重复；`reset_workspace()`/`release_endpoint()` 拆分只是为了 `bind_endpoint` 回滚，完全可像 `unbind()` 一样用 `on_close(); release();` 合并。
  3. **多态方向倒置**：全库从未通过 `Backend *` 多态调用纯虚的 `start()`/`stop()`/`unbind()`；但唯一多态消费 `const Backend *` 的 `write_json_backend()` 却不得不 `dynamic_cast<const ActiveBackend *>` 读取 `state()`、`drains_on_stop()`、`is_async()`、`drift_ppm()`。
- **简化方案**：
  1. 定义 `struct OpenConfig { PortSpec spec; std::size_t max_frames = 0; };`，让 `on_open()` 返回 `Result<OpenConfig>`（`max_frames == 0` 表示自动使用 `endpoint_batch_limit`），删除 `set_device_max_frames()` 与 6 个后端的重复批次上限计算，将 `max_frames` 显式传入 `prepare()`。
  2. 将 ~22 个内部桥接方法收进 `Backend` 的 `private`（友元 `PassiveBackend`/`ActiveBackend`），合并 `reset_workspace()`/`release_endpoint()` 为 `release()`，删除 `needs_fir()`。
  3. 移除 `Backend` 上无多态调用者的纯虚 `start()`/`stop()`/`unbind()`，改为提供轻量虚诊断访问器（`state_name()`/`is_active()`/`is_async()`/`drift_ppm()`），彻底消除 `graph_diagnostics.cpp` 的 `dynamic_cast`。

### #7 将 `NetEncoder` / `NetDecoder` 去虚化为具体值类型
- **涉及位置**：
  - `source/net/net_codec.{h,cpp}`
  - `source/app/net_service.cpp:208, 272-278, 1055, 1586`
- **现状与问题**：
  - 两个纯虚基类、9 个纯虚方法、2 个工厂函数、4 个派生类（`Pcm*`/`OpusNet*`），但 `NetCodec` 只有 `Pcm` 和 `Opus` 两种封闭枚举，外部无任何子类；`NetDecoder::inspect_payload()` 本身就已经直接 `switch (codec)`。
  - `suggest_period()` 和 `initial_slot_bytes()` 与实例状态无关且仅调用一次；`PcmDecoder` 和 `OpusNetDecoder` 重复实现了 `LastSamples`、`remember_last()`、`fade()`、`reset()`。
  - 导致 `TxBinding`/`SourceSession` 必须 `unique_ptr` 堆分配、判空与逐包虚分发。
- **简化方案**：
  - 改为非虚具体类（Opus 内部句柄用不透明指针 + 外部定义析构/移动操作，保持 `<opus.h>` 不泄漏到头文件），合并两份解码尾音/重置逻辑，将 `suggest_period()`/`initial_slot_bytes()` 改为普通函数；在 `TxBinding`/`SourceSession` 中直接作为值成员嵌入。

### #8 重构 `DeviceService` 绑定管理、`DeviceBinding` 拆分与 `GraphService` 所有权模型
- **涉及位置**：
  - `source/app/graph_service.{h,cpp}` (`NodeBinding`, `add_endpoint`, `for_each_binding`, `bindings_`, `transfers_`)
  - `source/app/device_service.{h,cpp}` (`DeviceService`, `DeviceBinding`)
- **现状与问题**：
  1. **全图 RTTI 扫描**：与 `PlayerService`/`NetService` 直接维护自身列表不同，`DeviceService` 每次都经由 `GraphService::for_each_binding()`（全库唯一调用者）对图中全部绑定做 `dynamic_cast<DeviceBinding *>`——热插拔事件、每秒重试、start/stop/unbind、USB 候选检查都在反复扫全图。
  2. **事后补写 ID**：`GraphService::add_endpoint()` 早已生成 `id`，但 `NodeBinding::bind(Node &)` 未传入它，迫使 `DeviceService::create_device()` 额外留一份 `shared_ptr` 事后调 `set_node_id(id)`。
  3. **固定/热插拔混杂**：344 行 `DeviceBinding` 在 7 个方法里以 `if (hotplug())` 分叉，混放固定设备与热插拔两套专属成员和方法。
  4. **所有权泛化**：`GraphService::bindings_` 让全部 8 种绑定都用 `std::shared_ptr<NodeBinding>` 并携带 `bool caller_driven_`，只为其中 2 种（`Push`/`Pull`）进 `transfers_` 表。
- **简化方案**：
  1. `DeviceService` 自行注册/注销 `std::vector<FixedDeviceBinding *> fixed_devices_` 和 `HotplugDeviceBinding *hotplug_slots_[2]{}`，删掉 `GraphService::for_each_binding()` 及所有 `dynamic_cast<DeviceBinding *>`，顺带去掉 `DeviceService` 中冗余的 `GraphService &graph_` 成员。
  2. 将 `DeviceBinding` 拆为精简基类 + `FixedDeviceBinding` / `HotplugDeviceBinding`。
  3. 将 `NodeBinding::bind(Node &)` 改为 `bind(NodeId id, Node &)`，移除 `set_node_id()`。
  4. `GraphService::bindings_` 改为 `std::unique_ptr<NodeBinding>`，为 `Push`/`Pull` 单独提供 `add_transfer_endpoint()`（或内部共享 transfer 状态），移除 `caller_driven_`。

### #9 合并 `Engine` 的三层 PIMPL 为单层 `Impl`
- **涉及位置**：
  - `source/core/audio_engine.h:204-219`
  - `source/core/audio_engine.cpp:380-394, 787-790, 859, 865`
- **现状与问题**：
  - `Engine` 持有三个独立的 `std::unique_ptr`（`graph_`、`runner_`、`clock_`），三者全部定义在同一个 `audio_engine.cpp` 内，带来 3 次独立堆分配与指针解引用；同时 `const` 接口需写 `static_cast<const Graph &>(*graph_)`，`Graph::find_node` 存在 const/non-const 重复实现。
- **简化方案**：
  - 合并为一个 `std::unique_ptr<Impl> impl_`，内部按 `graph_`、`runner_`、`clock_` 顺序作为值成员存放（维持 `clock_` 最先析构的顺序），减少 2 次堆分配与间接访问。

---

## 三、核心模块与算法状态机层

### #10 清理 `Matrix` 中已失效的多块斜坡死代码
- **涉及位置**：
  - `source/plugins/matrix.h:48, 71-74`
  - `source/plugins/matrix.cpp:13-34, 86-143`
- **现状与问题**：
  - `Matrix` 保留了 4 个斜坡状态成员（`ramp_target_`、`ramp_start_`、`ramp_frames_`、`ramp_position_`）与跨块插值逻辑。
  - 但 `process()` 在增益变化时设置 `ramp_frames_ = frames; ramp_position_ = 0;`，并在同一次 `process()` 末尾推进 `ramp_position_ += std::min(frames, ramp_frames_ - ramp_position_)`，导致每次进入 `process()` 时 `ramp_position_ == ramp_frames_` 恒为真。`matrix.cpp:107-108` 的中途插值分支不可达，`accumulate_ramp()` 的尾部循环恒为 1 帧（`tests/dsp/plugin_tests.cpp` 已按单块斜坡测试）。
- **简化方案**：
  - 将 4 个成员合并为单个 `float applied_gain_;`，按单块线性斜坡精简 `accumulate_ramp()`，并修正 `matrix.h:48` 的过时注释。

### #11 反转 `PlaybackSlot::draining_` 标志并移除 `network_playback` 透传参数
- **涉及位置**：
  - `source/plugins/playback_slot.h:32-45, 65-113`
  - `source/plugins/player.cpp:74`, `source/plugins/net_node.cpp:72`, `source/plugins/mixer.cpp:38-48`
- **现状与问题**：
  - `PlaybackSlot` 内部存 `draining_`，却要求调用方在每次 `process()` 传入 `bool network_playback` 来计算 `keep_active = network_playback && !draining_`（`Player` 传 `false` 屏蔽，`NetRx` 传 `true` 启用）。
  - `mix_playback_slots()` 中的平面累加循环与 `Mixer` 的 `accumulate_unity()` 完全一致。
- **简化方案**：
  - 将 `draining_` 反转为 `std::atomic<bool> keep_active_{false}`，`open(bool high_priority, bool keep_active = false)` 显式表达意图（`Player` 传 `false`，`NetRx` 播放传 `true`、drain 时置 `false`），移除 `read()` 和 `mix_playback_slots()` 的 `network_playback` 参数。
  - 抽取公共的平面浮点累加小函数（如放在 `audio_block.h` 或 `audio_primitives.h`）。

### #12 封装 `Histogram` 中散落的时钟偏斜估计器
- **涉及位置**：
  - `source/net/jitter_histogram.h:37-87`
  - `source/net/jitter_histogram.cpp:46-54, 105-106, 115-233`
- **现状与问题**：
  - 时钟偏斜估计拆成 3 个嵌套结构体（`SkewAnchor`/`SkewWindow`/`SkewHistory`）外加 6 个松散的 `skew_*` 成员；`break_timing()` 手动重置其中 3 个成员却漏掉 `skew_pending_late_`；`SkewHistory` 的 `mean_media_ms`/`mean_offset_ms` 实际仅用来求截距。
- **简化方案**：
  - 封装为单一私有成员 `SkewEstimator skew_;`（提供 `start()`/`update()`/`break_segment()`/`value()`），用单个 `intercept_ms` 替换均值对，保持 OLS 算法数值完全不变。

### #13 统一 `PlayerService` 声道回收逻辑，消除 `play()` 不必要的跨线程阻塞
- **涉及位置**：
  - `source/app/player_service.cpp:109-129, 228-239, 337-397`
- **现状与问题**：
  1. `PlayerBinding::stop_voices()` 和单声道 `stop_play()` 重复了同一套取消/等待/重置握手。
  2. `find_free_voice()` 遇到已播空的 `Draining` 声道时，即使 `reading_ != drained` 也会唤醒并阻塞等待读盘线程轮询清理它，可能被其他播放器的磁盘 I/O 卡住。
  3. 第 111、125 行手写 `OFBlock(...)` 构造，未复用 `OFBlock::first_channels()`。
- **简化方案**：
  - 提取 `reclaim_voice(lock, voice)`：置 `Phase::Idle`，仅在 `reading_ == &voice` 时等待，否则直接解锁并 `reset_stream()`，复用于 `stop_play()` 和 `find_free_voice()`。
  - 将手动 `OFBlock` 构造替换为 `output.block(...).first_channels(...)`。

### #14 替换 `DiagService::prune_meters()` 的异常探测并拆分 `detach_meters()`
- **涉及位置**：
  - `source/app/diag_service.cpp:209-229, 261-279`
  - `source/app/graph_service.h:69-73`
- **现状与问题**：
  - `prune_meters()` 靠在 `try/catch (const Error &)` 中调用会抛异常的 `graph_.node<Meter>(*it)` 探测节点是否存活。
  - `detach_meters(NodeId id)` 用空 `NodeId` 合并“删单个/删全部”，产生 4 处基于 `id` 的三目分支。
- **简化方案**：
  - 在 `GraphService`（与 `Engine`）补充不抛异常的 `find_node<T>(NodeId) noexcept`，把 `prune_meters()` 简化为无 `try/catch` 的 5 行循环。
  - 将 `detach_meters` 拆为显式的 `detach_meter(NodeId)` 与 `detach_all_meters()`。

### #15 收敛 `AlsaBackend` 与 `WasapiBackend` 的内部样板
- **ALSA**（`source/backend/alsa_backend.{h,cpp}`）：
  - 把 `configure_pcm()`/`configure_format()` 迁入 `.cpp` 匿名命名空间并返回 `Result<AlsaPcmConfig>`，从 `alsa_backend.h` 删除 `_snd_pcm_hw_params` 前向声明、出参 `buffer_frames` 和隐藏副作用。
  - 在 `recover()` 开头统一对 `-EAGAIN`/`-EINTR` 返回 `OK`，消除 `on_read`/`on_wait_writable`/`on_write` 三处重复判断；`recover()` 第 354 行复用 `alsa_error(resumed) == RetCode::DEVLOST`。
- **WASAPI**（`source/backend/wasapi_backend.cpp`, `source/backend/win_com.h`, `source/app/device_monitor.cpp`）：
  - 在 `ComApartment` 添加 `bool ready(bool allow_changed_mode = true) const noexcept`，消除 4 处重复的 `FAILED(com.result) && com.result != RPC_E_CHANGED_MODE`。
  - `record_failure` 和 7 个内部解析 helper 改为接收可选 `Failure *failure = nullptr`，去掉 `resolve_device_id()` 和 `enumerate_devices()` 中丢弃不用的哑变量 `Failure`。

---

## 四、命令行工具层（`tools/ae-ctl/`）

### #16 拆解 `diag_view.cpp`（1774 行），删除死接口并统一分发
- **涉及位置**：`tools/ae-ctl/diag_view.{h,cpp}`
- **现状与问题**：
  - `diag_view.h:18-22, 42-52` 的 8 个 `std::ostream &` 重载在全仓库零调用（死接口）。
  - `diag_view.cpp` 将 JSON 基础、节点/后端/网络/播放器视图以及完全不用 JSON 的 `render_devices()`（唯一 `#include "audio_plugins.h"` 的原因）全揉在一起；`render_status`（122 行）、`render_graph`（114 行）、`node_summary`（98 行）职责过重。
  - 已定义 `NodeView` 枚举，却混用 `NodeView`、原始 JSON 字段检查和 `"type"` 字符串比较；`NodeView::Matrix` 与 `Generic` 几乎完全相同。
  - 设备/后端错误去重重复 3 次，空表 `"(none)"` 回退重复 7 次，大小写转换与 classic locale 格式化多处重复。
- **简化方案**：
  - 删除全部 8 个死 `std::ostream &` 重载；将 `render_devices()` 迁入 `ae_ctl.cpp`。
  - 按关注点拆分大函数（或按模块拆文件），统一通过 `switch (view)` 分发并合并 `Matrix` 特判。
  - 为 `Table::render` 增加 `empty_label` 支持，抽出共用错误去重与字符串格式化小函数。

### #17 简化 `term_ui` 与 `ae_ctl` 的表格列配置、不可达宽字符代码与命令分发
- **涉及位置**：`tools/ae-ctl/term_ui.{h,cpp}`, `tools/ae-ctl/ae_ctl.{h,cpp}`, `tools/ae-ctl/main.cpp`
- **现状与问题**：
  - `StyledText::repeat()` 对多字节盒线字符逐个 push `Span`（72 宽分隔线分配 72 个 `Span`）；`columns()` 与 `Table::render()` 中的 `'\0'` 多列宽字符哨兵逻辑（`term_ui.cpp:78, 365-373`）在当前 ASCII + 单列宽盒线字符集下完全不可达。
  - `Table` 在 10+ 处调用点使用多组位置下标列表（`right`、`unwrapped`、`wrap_columns`）配置列属性，插删列极易静默错位；表头混在公开 `rows[0]` 中靠 `has_header_` 扣减。
  - `AeCtl` 为 `connect()` 发明了假命令 `Command::Summary`，`meter_command()` 把三个子命令揉在 57 行中，`AeCtl::run()` 仅为唯一调用者 `main.cpp` 传递 `configure_output` 回调。
- **简化方案**：
  - `repeat()` 合并为单 `Span` 并删除不可达的 `'\0'` 哨兵分支；将 `StyledText::add(..., width)` 设为私有，合并映射相同的 `Style::Title`/`Style::Bold`。
  - 引入 `ColumnSpec` 结构体替代位置索引数组，分离 `header_` 与 `rows_` 并将 `Table::render()` 拆分为 `compute_widths()` + `render_row()`。
  - 用 `with_view(fn)` 模板替换 `Command::Summary` + `render(Command, ...)`，拆分 `meter_attach`/`meter_detach`/`meter_reset`，并将 Windows 控制台初始化移入 `ae_ctl.cpp`。

---

## 五、变量、成员设计与底层原语层

### #18 瘦身 `JitterBuffer::Slot` 并原地复用缓冲
- **涉及位置**：
  - `source/net/jitter_buffer.{h,cpp}` (`Slot`, `JitterBuffer(std::size_t)`)
  - `source/app/net_service.cpp:273-277, 461, 642, 667, 682`
- **现状与问题**：
  - `Slot` 存了完整 32 字节的 `PacketHeader`（9 个字段，64 槽位 ~3 KB/会话），而入队后业务代码只读取 `frames`、`payload` 和 `header.high`（`sequence = next_ + offset`，其余均为会话常量或已消费）。
  - `configure_format()` 调用单参构造新建 `JitterBuffer` 并移动赋值，丢弃已有 `payloads_` 容量。
- **简化方案**：
  - 将 `Slot` 缩减为 `{std::uint32_t frames; std::uint32_t bytes; bool high;}`（48B → 12B/槽，缩减 75%），返回精简 `QueuedPacket`。
  - 移除单参构造，改由 `ensure_capacity()` + `reset(0)` 原地复用内存。

### #19 补全 `ByteBlock` 原语与 `frame_bytes(PortSpec)`
- **涉及位置**：
  - `source/core/audio_primitives.h:256-330`
  - 下游重复点：10 处 `channels * sample_bytes(format)`、5 处手写 `bytes + offset * width` 切片、3 处 `byte_view()` + `std::memset(..., 0, ...)`（分布于 `wav_backend.cpp`、`wav_file.cpp`、`alsa_backend.cpp`、`wasapi_backend.cpp`、`push_capture.cpp`、`pull_playback.cpp`、`backend.cpp`、`callback_capture.cpp`、`null_backend.cpp`）。
- **简化方案**：
  - 参照 `FloatBlock`，在 `audio_primitives.h` 补充 `constexpr std::size_t frame_bytes(PortSpec)`、`ByteBlock::subblock(offset, frames)` 和 `OBBlock::clear()`，零开销收敛近 20 处底层指针/清零样板。

### #20 清理局部冗余成员、不变量缺陷与样板代码
1. **`ActiveBackend::has_input_` 改为局部变量**（`source/backend/backend.h:286`, `backend.cpp:454-460, 519, 580-698`）：async 路径每帧写入却从未读取，仅用于同步模式的 `drain_capture`/`drain_playback`。顺带内联仅单处调用的 `go_offline()`，并用 `state()` 替代 8 处冗长的 `worker_state_.load(std::memory_order_acquire)`。
2. **修复 `ChannelMap` 移动语义不变量**（`include/audio_plugins.h:110, 120, 124`, `source/app/channel_map.cpp:128, 135`, `source/app/device_service.cpp:51`）：默认 move 未清零 `input_channels_`/`output_channels_`，导致被移动后 `empty()` 返回 `false` 并迫使 3 处重复检查 `coefficients_.size() != in * out`。手写 4 行 `noexcept` move（`std::exchange(..., 0)`）即可恢复严格不变量并删掉 3 处防御检查。
3. **移除 `MuteRule` 的 `uint64_t` 位哨兵**（`source/app/net_service.cpp:763-795`）：用 `struct IpFilter { std::uint32_t address = 0; bool any = true; };` 替代 `uint64_t{1} << 32`，`MuteRule` 从 24B 缩减为 12B，避免将具体 `uint32_t` IP 转成 `uint64_t` 格式化。
4. **`AudioCenter::State::player_` 改为值成员**（`source/app/center_access.h:27`, `source/app/audio_center.cpp:16-23, 46`）：`PlayerService` 无控制线程构造依赖，省去一次 `unique_ptr` 堆分配与析构 `reset()`。
5. **`NetService::sync_timer()` 标记 `noexcept`**（`source/app/net_service.cpp:934-962, 1008-1012, 1529-1575`）：改用 `timer_.cancel(ec)` 使 `sync_timer()`/`activate()` 真正 `noexcept`，删除 `TxBinding::start()`/`add()` 中的两块死 `try/catch` 回滚；缓存 `TxBinding::service()` 中的不变周期常量；`SourceSession::handle_missing_or_empty:609` 复用 `buffered_ms()`。
6. **微调去重与规范统一**：
   - `source/app/audio_plugins.cpp:245-265`：`create_ipush`/`create_opull` 合并为一个模板 helper。
   - `source/plugins/mixer.cpp:186-198`：`Mixer::inspect()` 在循环外一次性加载 `high_`/`muted_`/`suppressed_` 三个原子掩码，避免最多 `3 * 64` 次原子读与跨槽撕裂。
   - `source/net/net_protocol.h:86-99` 与 `source/net/net_codec.cpp:327-343`：将协议头编解码的位掩码定义收拢在同一文件。
   - `source/core/sinc_resampler.h:43-47`：`AsrcController` 私有成员 `filtered_error`/`integral`/`correction` 补齐项目约定的 `_` 后缀。

---

## 六、明确建议保留的设计（不宜过度简化）

以下机制承担关键的实时或内存安全契约，不应作为“复杂性”删改：

- **`NetService::HandlerAllocator` / `HandlerStorage`**（`source/app/net_service.cpp:799-851`）：避免 `ae-netio` 线程每 1~10 ms 定时器触发堆分配，并保障 `stop()`/`unbind()` 同步调用零分配。
- **`CommandQueue::sync()` 的栈上侵入式 `SyncTask`**（`source/core/command_queue.h:63-155`）：`allocation_tests.cpp` 强制验证 `sync()`、`AudioCenter::stop()`、`~AudioCenter()` 零堆分配。
- **`ActiveBackend::on_bind_ready()`**（`source/backend/backend.h:232`）：`allocation_tests.cpp:368-384` 明确要求 WAV 输出在所有内存分配成功后再创建磁盘文件。
- **`Convert`、`Meter`、`diag_protocol.h`、`diag_client`**：设计本身已非常精简，无需改动。

---

## 七、建议落地顺序与验证方式

1. **第一批（骨架收益最大）**：#5（`Endpoint` 基类） → #6（`Backend` 接口收窄 + `OpenConfig` + 诊断去 `dynamic_cast`） → #8（`DeviceService` 自管理 + `DeviceBinding` 拆分 + `GraphService` 所有权简化）。
2. **第二批（模块解耦与瘦身）**：#1（拆出 `rx_session`） + #2（收拢网络策略常量） + #7（`NetEncoder`/`NetDecoder` 去虚化） + #18（`JitterBuffer::Slot` 瘦身） + #4（合并 4 对小后端文件）。
3. **第三批（局部收敛与死代码清理）**：#10（`Matrix`） + #11（`PlaybackSlot`） + #12（`Histogram`） + #13（`PlayerService`） + #14（`DiagService`） + #15（ALSA/WASAPI） + #3（`device_monitor` 平台拆分） + #9（`Engine` 单层 PIMPL） + #19/#20（底层原语与成员清理）。
4. **第四批（工具层重构）**：#16（`diag_view`） + #17（`term_ui` / `ae_ctl`）。

每批改造后执行全量构建与测试验证（重点关注 `regression` 中的分配回归测试与 `ae-ctl` 集成测试）：

```sh
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```
