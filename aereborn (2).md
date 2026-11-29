# AEReborn 架构与流程简化计划

## 1. 评审结论与改造边界

当前 AEReborn 的底层基础已经非常克制且扎实：`core/` 的无锁 SPSC `FrameRing`、图拓扑编译、定点相位 `SincResampler` 与零分配 `CommandQueue::sync()`，以及 `backend/` 的 `Backend / PassiveBackend / ActiveBackend` 三层继承骨架均无需大改。

本轮重构聚焦于 **`plugins/` 与 `app/` 的跨层耦合**、**服务间循环依赖与轮询**，以及 **少量重复的无锁/样板原语**，目标是在 **不破坏对外 `include/` 公共契约** 的前提下，显著降低模块间的状态缠绕与维护心智负担。

### 明确保持不变的部分

* **对外公共 API 与类型**：`include/audio_types.h` 与 `include/audio_interface.h` 保持二进制与源码级兼容（除内部清理无须改动外部调用方）。
* **核心引擎与通用 DSP**：`core/engine.{h,cpp}`、`core/command_queue.{h,cpp}`、`core/resampler.{h,cpp}`、`plugins/{convert,matrix,mixer}.{h,cpp}`、`app/channel_map.cpp` 均不作结构性改动。
* **严格单向依赖律**：全库维持 `app -> backend -> plugins -> core`（以及 `diag -> core / plugins / backend`），不再出现逆向包含。

---

## 2. 六项核心简化设计

### 简化 1：拆分 `Player` 与 `PlayerService` 的混合状态，恢复单向分层

#### 当前问题
1. **打破分层**：`plugins/player.h` 是全库唯一反向 `#include "backend/wav_file.h"` 的插件头文件。
2. **双归属状态混装**：`Player::Slot` 中，音频渲染线程只访问 `ring` 和 `gate`，其余 15 个成员（`phase`、`path`、`file`、`high_priority`、`repeat`、`tail_remaining`、`requested_gain`、`applied_gain`、`cached_rate`、`resampler`、`pcm`、`input`、`output`、`chunk_input`、`chunk_output`、`fill_cap`）完全归 `PlayerService` 的控制线程与读盘线程在 `reader_mutex_` 下管辖。
3. **跨线程契约脆弱**：为了跨类访问上述状态，`Player` 与 `Player::Slot` 声明了 `friend class PlayerService`；且 `Player::prepare()` 在不持有 `reader_mutex_` 的情况下直接读取了 `slot.phase`。

#### 改造方案
让 `Player` 回归与 `Capture` / `Playback` 完全一致的 **纯图侧多槽汇流节点**，将全部 WAV 解码、重采样、增益斜坡和生命周期状态迁回 `app/player_service.cpp` 内部的 `Voice` 结构体：

* **`plugins/player.{h,cpp}`（瘦身为纯图节点）**：
  * 移除 `#include "backend/wav_file.h"`、`#include "core/resampler.h"` 以及 `friend class PlayerService`。
  * `Player::Slot` 仅保留 `FrameRing` 与原子门控（见简化 5 的 `GraphGate`），暴露极简接口：
    ```cpp
    class Slot
    {
      public:
        void open(bool high_priority) noexcept;
        void close() noexcept;
        std::size_t write(IFBlock input) noexcept;
        std::size_t available() const noexcept;
        bool estimate(std::size_t &frames) const noexcept;
        SlotStatus status() const noexcept;
      private:
        friend class Player;
        std::size_t read(OFBlock output, std::size_t &port) noexcept;
        bool busy() const noexcept; // 仅检查 gate 是否非零
        FrameRing ring_;
        GraphGate gate_;
    };
    ```
  * `Player` 补充只读查询 `io_period()` 与 `max_block_frames()`，供外部生产者计算切片与填充上限；`Player::prepare()` 只需检查每个槽位 `!slot.busy()` 即可，不再触碰业务状态机。
* **`app/player_service.cpp`（收口全部读盘与播放态）**：
  * 在 `PlayerBinding` 内持有 `std::deque<Voice> voices_`，每个 `Voice` 绑定到对应的 `Player::Slot &slot`（`Player` 需在 `bind()` 前已完成 `prepare()`，槽位地址在绑定生命周期内保持稳定）。
  * `Voice` 持有 `Phase`、`path`、`WavFile`、`SincResampler`、工作缓冲 `pcm` / `input` / `output`、`gain` 参数以及 `prepare_stream()`、`pump()`、`finish_slice()`、`reset_stream()`。
  * `PlayerService::reading_` 类型改为 `Voice *`，`reader_mutex_` 保护的数据 100% 收拢在同一实现文件作用域内。

#### 收益
* 恢复全库严格单向依赖，`plugins/player.*` 缩减至约 100 行，未来可直接复用于非 WAV 音源（如内存音效、网络短语音）。
* 彻底消除 `friend class PlayerService` 与跨文件锁边界泄漏。

---

### 简化 2：`GraphService` 回归纯单线程、打破服务循环依赖与去掉 `publish_starts()`

#### 当前问题
1. **全图节点表为少数推拉接口背锁**：`GraphService::nodes_mutex_` 和 `std::shared_ptr<NodeBinding>` 存在的唯一原因，是 `AudioCenter::push()` / `pull()` 需要从调用方业务线程调用 `find_binding()`。这导致连 `Mixer` / `Matrix` / `Convert` 增删都要加锁向 `nodes_` 插入空指针，`add_endpoint()` 需两次加锁，且每次 `push()` / `pull()` 都要在全图节点表中查找并执行 `dynamic_cast`。
2. **服务与图之间的双向循环引用**：`DeviceService` 和 `PlayerService` 持有 `GraphService &`，而 `GraphService` 持有的 `DeviceBinding` / `PlayerBinding` 又持有各自服务的裸引用并在 `unbind()` 时反向修改服务表。这迫使 `~AudioCenter()` 必须执行与成员声明顺序倒置的手工五步拆解。
3. **显式跨服务时序胶水**：`AudioCenter::commit()` 和 `start()` 在调用完 `graph_->commit()` / `start()` 后，都必须手工补一句 `devices_->publish_starts()`；`DeviceBinding` 也为此多背了一个 `bool started_` 标记。

#### 改造方案

##### 2.1 推拉快表剥离，`GraphService` 全面去锁
* 在 `app/audio_center.cpp`（或独立轻量内部结构 `TransferRegistry`）维护一张仅存 `PushBinding` / `PullBinding` 的受锁快表（`std::mutex` + `std::map<NodeId, std::shared_ptr<PassiveBindingBase>>`）：
  * 仅在 `create_ipush` / `create_opull` 绑定成功后登记，在 `PassiveBinding::unbind()` 中注销。
  * `AudioCenter::push()` / `pull()` 直接查该快表，不碰 `GraphService`，且不再遍历无关的 DSP/硬件/WAV 节点。
* `GraphService` 彻底删除 `nodes_mutex_`、`find_binding()` 与 `detach_node()` 中的加锁逻辑，将 `nodes_` 收敛为纯控制线程独享的 `std::map<NodeId, std::unique_ptr<NodeBinding>>`。

##### 2.2 消除 `NodeBinding` 与服务间的循环引用
* `DeviceService` 仅在 `create_device()` 阶段与 `GraphService` 交互（调用 `add_endpoint()` 与失败回滚 `remove()`）；将其改为通过参数接收 `GraphService &graph`（不再作为成员变量保存）。
* `PlayerService` 效仿 `DeviceService` 自行维护 `std::map<NodeId, PlayerBinding *> players_`（在 `create_player()` 登记、在 `PlayerBinding::unbind()` 注销），从而删除 `GraphService::binding(NodeId)` 以及 `PlayerService` 持有的 `GraphService &` 成员。
* 依赖关系收敛为严格无环 DAG：
  ```text
  AudioCenter
    ├── CommandQueue
    ├── DeviceService   (无 GraphService 成员引用)
    ├── PlayerService   (无 GraphService 成员引用)
    └── GraphService    (声明在最后，析构最先解绑所有 Binding)
  ```
  `~AudioCenter()` 的停机钩子简化为：关闭异步源（`devices_->shutdown()`、`players_->shutdown()`）后按成员逆序自然析构即可，消除脆弱的手工指针重置次序。

##### 2.3 用 `NodeBinding::on_started()` 替代 `publish_starts()`
* 在 `NodeBinding` 新增默认空钩子：
  ```cpp
  /// @brief Called on the control thread after start() or commit() succeeds and will not roll back.
  virtual void on_started() noexcept {}
  ```
* `GraphService::start()` 在 `engine_.start()` 与 `rollback.dismiss()` 之后，遍历本次启动的端点调用 `endpoint->on_started()`；`GraphService::commit()` 在新入场端点全部 `start()` 成功且 `rollback.dismiss()` 之后，对新入场端点调用 `endpoint->on_started()`。
* `DeviceBinding::on_started()` 只需写 `if (online()) notify(true);`；彻底删除 `DeviceBinding::started_`、`DeviceBinding::publish_start()`、`DeviceService::publish_starts()`，以及 `AudioCenter::start()` / `commit()` 中的手工两步串联。

---

### 简化 3：硬件异常事件驱动化，并将平台热插拔细节收口回 `DeviceMonitor`

#### 当前问题
1. **用 1 秒轮询探测离线**：`ActiveBackend::run()` 退出时已经立刻拿到确切的 `error`，却不通知上层，迫使 `DeviceService` 每秒运行一次 `poll_devices()` 检查 `!driver_->running()`。这不仅带来最高 1 秒的故障感知延迟，也让 `RECOVERHARD` 为了 30 分钟一次的重开空转 1800 次，也让不带恢复策略但注册了回调的设备持续被轮询。
2. **平台热插拔细节被撕裂在两层**：Windows 的到达分类 `classify_added()` 写在 `DeviceMonitor`，但 Linux 的 200 ms udev 防抖表 `pending_arrivals_` 与 `AlsaBackend::probe_directions()` 却写在 `DeviceService` 中；同时 `DeviceService` 内部还穿插了 `plughw:` 匹配与 `WasapiBackend::resolve_device_id()` 等平台 `#ifdef`。

#### 改造方案

##### 3.1 `ActiveBackend` 增加轻量离线通知钩子
* 在 `ActiveBackend`（`backend/backend.{h,cpp}`）提供停机态可配置的回调：
  ```cpp
  using OfflineCallback = std::function<void(RetCode)>;
  /// @brief Register an optional callback invoked on the I/O worker when it stops unexpectedly or reaches EOS.
  /// @pre Call on the control side while stopped. The callback must be non-blocking and noexcept.
  void set_offline_callback(OfflineCallback callback);
  ```
* 在 `ActiveBackend::run()` 完成 `on_stop()`、`go_offline(error)` 并将 `worker_state_` 置为 `State::Stopped` 之后：若并非由控制侧主动停止（即进入退出流程前状态非 `State::Stopping` 且非正常主动 `Draining`），触发 `offline_cb_(error)`。
* **防悬垂与防过期（代际校验）**：
  * `DeviceBinding` 维护单调递增的 `std::uint64_t driver_gen_ = 0`，每次 `open_driver()` 递增。
  * 注册回调时仅捕获 `service`、`id_` 与当前 `gen`，在回调内调用 `commands_.post([&service, id, gen, error]() noexcept { service.on_driver_offline(id, gen, error); })`。
  * `DeviceService::on_driver_offline()` 查表校验节点仍在且 `binding.driver_gen() == gen` 后才调用 `go_offline(error)`；旧驱动的迟到通知自动丢弃，且无需引入 `std::shared_ptr` 延长对象寿命。

##### 3.2 拆分定期重置与断线重连定时器
* `RECOVERHARD` 的 30 分钟重建：在 `DeviceBinding` 内单独持有一个 `CommandQueue::TimerId reset_timer_ = 0`，上线成功时调用 `commands_.post_after(reset_interval, ...)` 预约单次重置，下线/停机/解绑时 `commands_.cancel(reset_timer_)`。
* 1 秒周期定时器 `poll_timer_`：彻底退化为 **仅在存在 `Status::Waiting && recovers()` 设备时才运行**。一旦所有等待设备恢复上线或停止，立即取消定时器，稳态运行时控制线程 **零空闲唤醒**。

##### 3.3 平台热插拔逻辑完全收口回 `DeviceMonitor`
* 为 `DeviceMonitor::start(CommandQueue &commands, EventSink sink)`（或构造注入 `CommandQueue &`）赋予复用控制线程定时器的能力：
  * **Linux（udev）**：将 `pending_arrivals_` 200 ms 防抖、重复事件合并（`Added` 覆盖 `Changed`）、`Removed` 取消未决防抖，以及 `AlsaBackend::probe_directions()` 全部迁入 `app/device_monitor.cpp`。
  * **Windows（WASAPI）**：在控制线程收到原始通知后，于 `DeviceMonitor` 内部完成 `classify_added()` 再转发给 `EventSink`。
  * 析构或 `stop()` 时由 `DeviceMonitor` 自行清理未决防抖定时器。
* `DeviceService` 彻底删除 `pending_arrivals_`、`receive_event()` 中的整段平台 `#ifdef`，直接接收 **已去抖、方向已明确、仅在控制线程投递** 的 `RawDeviceEvent`。
* 将 `normalize_config()`、`matches_name()`、`resolve_fixed_device_id()` 等平台名规则收拢为 `device_service.cpp` 顶部一小块清晰隔离的平台适配工具函数（或轻量静态函数）。

---

### 简化 4：`ActiveBackend::on_open()` 返回 `Result<OpenResult>`，消除隐式副作用

#### 当前问题
`ActiveBackend::on_open()` 当前返回 `Result<PortSpec>`，却依赖注释契约要求全部 7 个子类（ALSA、WASAPI、Null、WavCapture、WavPlayback、UsrCapture、UsrPlayback）在返回成功前必须先调用 `set_device_max_frames()`；同时 `device_max_frames()` 注释不得不额外解释“未完成绑定前可能暴露 `on_open()` 写入的临时值”。

#### 改造方案
* 在 `ActiveBackend` 的 `protected` 区域定义：
  ```cpp
  struct OpenResult
  {
      PortSpec spec;
      std::size_t max_frames = 0;
  };
  ```
* `on_open()` 签名改为：
  ```cpp
  virtual Result<OpenResult> on_open(bool capture, PortSpec logical, std::chrono::microseconds target_period) = 0;
  ```
* 删除 `Backend::set_device_max_frames()`（仅 `PassiveBackend` 内部与 `ActiveBackend::bind_endpoint()` 直接由 `prepare()` / `complete_binding(spec, max_frames)` 一次性发布，消除半初始化可见态）。
* 所有子类在 `on_open()` 末尾直接 `return OpenResult{spec, frames};`，在编译期根除漏设 `max_frames` 的可能。

---

### 简化 5：提炼 `GraphGate` 与 `endpoint_ring_capacity()`，消除三份无锁复制

#### 当前问题
`Capture`、`Playback`（`plugins/endpoint.cpp`）和 `Player::Slot`（`plugins/player.cpp`）三处各自复制了：
1. 几乎完全相同的 2-bit / 3-bit 原子位门控（`graph_open`、`graph_active`、CAS 进门、`fetch_and` 出门、以及析构/关门时的忙等自旋循环 `while (...) {}`）。
2. 同构的环形缓冲容量与溢出检查公式：
   $$\text{capacity} = \max\left(8 \cdot F_{\text{graph}},\; 2 \cdot F_{\text{io}} + 4 \cdot F_{\text{graph}}\right)$$
   其中 $F_{\text{io}} = \left\lceil \frac{t_{\text{io}} \cdot f_s}{10^6 - \Delta_{\text{ppm}}} \right\rceil$（硬件/端点取 $\Delta_{\text{ppm}} = 2000$，本地 `Player` 取 $\Delta_{\text{ppm}} = 0$）。

#### 改造方案
在 `core/fring.h`（或紧邻 `FrameRing`）提炼两个极轻的内部原语：

1. **`GraphGate`（约 35 行非虚值类）**：
   ```cpp
   class GraphGate
   {
     public:
       static constexpr unsigned open_bit   = 1u << 0;
       static constexpr unsigned active_bit = 1u << 1;
       static constexpr unsigned user_mask  = ~(open_bit | active_bit);

       void open(unsigned user_bits = 0) noexcept;
       void close() noexcept; // 清 open_bit，自旋等待 active_bit 清零（内置 std::this_thread::yield()）
       bool online() const noexcept;
       bool busy() const noexcept; // 检查 (state != 0)
       unsigned user_bits() const noexcept;

       // RAII 作用域门卫，确保 process() 任何退出路径都释放 active_bit
       class Guard
       {
         public:
           explicit Guard(GraphGate &gate) noexcept;
           ~Guard();
           explicit operator bool() const noexcept { return entered_; }
           unsigned user_bits() const noexcept { return state_ & user_mask; }
         private:
           GraphGate &gate_;
           unsigned state_ = 0;
           bool entered_ = false;
       };

     private:
       std::atomic<unsigned> state_{0};
   };
   ```
   * `Capture` / `Playback` 直接使用默认 `user_bits = 0`。
   * `Player::Slot` 将 `graph_high` 作为 `user_bits` 存入同一个原子字，保持一次原子读即可同时获取 `online` 与 `high_priority` 的原有语义。
   * 关门自旋循环统一补上 `std::this_thread::yield()`，避免单核或高负载下控制线程空烧 CPU 饿死音频线程。

2. **`endpoint_ring_capacity()`（单一容量计算来源）**：
   ```cpp
   std::size_t endpoint_ring_capacity(PortSpec spec, BlockPeriod period, std::chrono::microseconds io_period,
                                      std::uint64_t drift_ppm = 0);
   ```
   集中完成 `is_block_period`、乘法防溢出、有效秒换算与 `std::size_t` 上界校验，供 `Capture`、`Playback` 与 `Player` 共用。

---

### 简化 6：清理三处高频局部样板

#### 6.1 `make_scope_exit()` 工厂函数（`core/retcode.h`）
C++14 不支持类模板实参推导，当前全库在 6 个文件中重复了 10 处两行样板：
```cpp
const auto cleanup = [&]() noexcept { ... };
ScopeExit<decltype(cleanup)> rollback(cleanup);
```
在 `core/retcode.h` 末尾新增 5 行工厂函数：
```cpp
template <class Cleanup>
ScopeExit<typename std::decay<Cleanup>::type> make_scope_exit(Cleanup &&cleanup)
    noexcept(std::is_nothrow_constructible<typename std::decay<Cleanup>::type, Cleanup>::value)
{
    return ScopeExit<typename std::decay<Cleanup>::type>(std::forward<Cleanup>(cleanup));
}
```
全部调用点收敛为单行 `auto rollback = make_scope_exit([&]() noexcept { ... });`。

#### 6.2 统一 WAV 循环读取契约与实现（`backend/wav_file.*`、`backend/wav_backend.*`、`app/player_service.cpp`）
* **统一参数语义**：`AudioCenter::create_iwav()`、`AudioCenter::play()` 与 `PlayerService` 全部使用单一 `int repeat`（`< 0` 无限循环、`0` 播一次、`> 0` 额外重复次数），唯独 `WavCapture` 拆成了两个构造函数与 `loop_` + `repeats_` + `repeats_left_` 三个成员。将 `WavCapture` 统一为 `explicit WavCapture(std::string path, int repeat = 0)`（若现有内部测试依赖 `bool loop` / `Repeat`，可作为薄委托构造过渡或一并迁移）。
* **抽取 `WavFile::read_looping(OBBlock output, int &repeat)`**：
  * 封装当前在 `WavCapture::on_read()` 与 `Player::Slot::read_frames()` 中完全重复的“读到 `frame_count()` → 判断 `repeat` → `seek(0)` → 递减正数 `repeat` → 续读填满整块”循环。
  * 空文件（`frame_count() == 0`）直接返回 `0` 不死循环。

#### 6.3 顺手收口 `AudioCenter::create_iwav()` 构造分支
统一 `WavCapture(path, repeat)` 后，`AudioCenter::create_iwav()` 不再需要 `repeat > 0 ? ... : ...` 三目分支，直接一行 `std::make_shared<Binding>(path, repeat)`（配合简化 2 改为 `std::make_unique`）。

---

## 3. 改造前后结构对比

| 维度 | 改造前 | 改造后 |
| :--- | :--- | :--- |
| **依赖方向** | `plugins/player.h` 反向依赖 `backend/wav_file.h` | 严格单向 `app -> backend -> plugins -> core` |
| **`GraphService` 并发模型** | 持有 `nodes_mutex_` 与全图 `shared_ptr<NodeBinding>` | 纯单线程无锁，`std::unique_ptr<NodeBinding>` |
| **`app/` 服务依赖** | `GraphService <-> DeviceService / PlayerService` 循环引用 | 严格无环 DAG，析构顺序与成员声明完全自然匹配 |
| **启动通知编排** | `AudioCenter` 手工补调 `devices_->publish_starts()` + `started_` 标志 | `NodeBinding::on_started()` 统一钩子，零跨服务胶水 |
| **硬件故障感知** | 1 秒轮询 `!driver_->running()`，延迟高达 1 s | `ActiveBackend` 离线回调即时投递，0 ms 响应 |
| **稳态硬件空转** | 注册回调或 `RECOVERHARD` 时每秒唤醒控制线程 | 仅存在 `Waiting` 设备时开 1 s 定时器，稳态零空转 |
| **热插拔平台隔离** | Linux 防抖与 ALSA 探测散落在 `DeviceService` | `DeviceMonitor` 统一输出去抖且方向明确的标准事件 |
| **`on_open()` 契约** | 隐式要求子类先调 `set_device_max_frames()` | 返回 `Result<OpenResult>`，编译期强制满足 |
| **无锁门控与容量** | `Capture` / `Playback` / `Player::Slot` 三处手写复制 | 统一 `GraphGate` + `endpoint_ring_capacity()` |

---

## 4. 分阶段实施路线与影响文件清单

建议分为 4 个独立可编译、可全量跑通 CTest 的阶段依次落地，避免单次大改引入难以定位的回归：

### Phase 1：底层无锁原语与局部样板收敛（低风险、零行为变更）
* **改动文件**：
  * `core/retcode.h`：新增 `make_scope_exit()`，顺手替换全库 10 处样板。
  * `core/fring.h`：新增 `GraphGate` 与 `endpoint_ring_capacity()`。
  * `plugins/endpoint.{h,cpp}`：切换至 `GraphGate` 与 `endpoint_ring_capacity()`。
  * `backend/wav_file.{h,cpp}`、`backend/wav_backend.{h,cpp}`：新增 `WavFile::read_looping()`，收敛 `WavCapture` 的 `int repeat` 契约。
  * `backend/backend.{h,cpp}` 及 7 个 `ActiveBackend` 子类：`on_open()` 改返回 `Result<OpenResult>`，删除 `set_device_max_frames()`。
* **验收重点**：
  * 全量 CTest 通过，重点验证 `endpoint` 门控停机、WAV 单次/多次/无限循环与空文件边界、`backend` 绑定失败回滚与容量溢出校验。

### Phase 2：`Player` 与 `PlayerService` 解耦（修复反向分层）
* **改动文件**：
  * `plugins/player.{h,cpp}`：剥离全部 WAV/重采样/状态机成员，改用 `GraphGate` 与 `endpoint_ring_capacity()`，删除 `friend class PlayerService` 和 `backend/wav_file.h` 包含。
  * `app/player_service.{h,cpp}`：新增 `Voice` 结构承接读盘、重采样（复用 `WavFile::read_looping()`）、斜坡增益与 `Phase` 状态机；`PlayerService` 自持 `NodeId -> PlayerBinding*` 索引。
  * `diag/inspect.cpp`：确认 `Player` 诊断输出字段与原 JSON 快照完全一致（仅用公开的 `capacity()` / `voice_count()` / `slot(i).status()` / `estimate()`，本身已解耦）。
* **验收重点**：
  * `plugins/` 目录下 `grep "backend/"` 结果为空。
  * 并发多音轨 `play()` / `stop_play()`、重采样尾帧排空、全局增益斜坡、以及高频启停下无 TSAN/ASAN 竞态。

### Phase 3：`GraphService` 纯单线程化与打破服务循环依赖
* **改动文件**：
  * `app/graph_service.{h,cpp}`：移除 `nodes_mutex_`、`find_binding()`、`binding()`，改为 `std::unique_ptr<NodeBinding>`；在 `NodeBinding` 增加 `on_started()` 并在 `start()` / `commit()` 成功后统一触发。
  * `app/audio_center.cpp`：建立独立推拉受锁快表承接 `push()` / `pull()`；移除 `commit()` / `start()` 中的 `devices_->publish_starts()`；简化 `~AudioCenter()` 析构逻辑。
  * `app/device_service.{h,cpp}`、`app/player_service.{h,cpp}`：移除持有的 `GraphService &` 成员（创建接口按参数传入 `GraphService &`）；`DeviceBinding` 用 `on_started()` 替代 `started_` / `publish_start()`。
* **验收重点**：
  * 多线程并发调用 `push()` / `pull()` 与控制线程并发 `remove()` / `stop()` / 析构无竞态、无死锁。
  * `start()` / `commit()` 启动失败回滚时不误发设备上线通知；启动成功后正常触发上线回调。

### Phase 4：硬件事件驱动化与 `DeviceMonitor` 平台收口
* **改动文件**：
  * `backend/backend.{h,cpp}`：`ActiveBackend` 新增 `set_offline_callback()`，在工作线程非主动退出时触发。
  * `app/device_monitor.{h,cpp}`：接入 `CommandQueue &`，吸收 Linux udev 200 ms 防抖、`AlsaBackend::probe_directions()` 与 Windows `classify_added()`，向 `DeviceService` 投递规范化事件。
  * `app/device_service.{h,cpp}`：
    * 为 `DeviceBinding` 引入 `driver_gen_` 代际号与 `on_driver_offline()` 即时响应路径。
    * `RECOVERHARD` 改为独立一次性 `post_after(reset_interval)` 定时器。
    * 1 秒 `poll_timer_` 收敛为仅在存在 `Waiting && recovers()` 设备时运行。
    * 删除 `pending_arrivals_` 与 `receive_event()` 中的平台 `#ifdef`。
* **验收重点**：
  * 模拟或实机触发 `DEVLOST` / `IOFAILED` / `TIMEOUT`：故障通知延迟从 ~1 s 降至毫秒级，主动 `stop()` / `remove()` / 析构不误发离线通知。
  * 旧驱动延迟投递的离线事件被 `driver_gen_` 精确丢弃，不误伤已重连或已切换的新驱动。
  * `RECOVERHARD` 到期单次触发重开；无 `Waiting` 设备时 `poll_timer_ == 0`。
  * Linux udev 连续触发 `add`/`change`/`remove` 防抖合并与取消行为与原实现完全一致。

---

## 5. 文档与代码规范同步

完成上述 4 个阶段后，顺手同步以下收尾项：
1. 若 `AudioEngine_Outline.md` 中描述了 `Player` 的内部读盘归属、`ActiveBackend::on_open()` 契约或 `DeviceService` 轮询机制，更新为最新架构描述。
2. 核对新增公开/内部类与方法均按 `CODING_GUIDELINES.md` 补全 Doxygen `///` 注释（含 `@pre` 与线程约束），确保 C++14 下无编译警告，且 Release 模式渲染热路径保持零堆分配。