# AEReborn 设计意见核对与修改计划

依据 `9299164` 的代码核对 [《设计简化与优化建议》](DESIGN_SIMPLIFICATION.md)。沿用原文编号。各批表格里的源码行号对应核对时的基线。

## 实施取舍

- `Engine` 用一个 `Impl` 按原析构顺序持有图、渲染计划和时钟。设备监听用一个 `Subscription` 管理所选平台的监听线程和句柄。
- 设备绑定共用一个 `DeviceBinding`。热插拔候选放在 `DeviceService` 的两个方向槽位中，固定设备复用相同的后端生命周期。普通图绑定由图独占，Push/Pull 转发表持有共享引用。
- 网络收包会话、共享 scratch 和编解码器使用直接成员。抖动缓冲扩容时保留旧包，格式切换在资源准备成功后发布。定时器继续使用现有异常回滚。
- 播放器回收声部时只等待持有该声部的读操作。以阻塞另一个 WAV 读操作的方式验证了同路径重播。

## 实施后验证

| Linux 配置 | 通过 | 跳过 | 失败 |
| --- | --- | --- | --- |
| Release，ALSA + Opus | 151 | 2 | 0 |
| Release，ALSA + libudev，禁用 Opus | 148 | 3 | 0 |
| Debug，禁用 ALSA 和 Opus | 137 | 0 | 0 |

跳过项为需要配置实机的 ALSA 采集、播放和 USB 热插拔。Windows x86-64 Release 使用 MinGW 交叉构建通过，包含 WASAPI、`ae-ctl` 和测试程序。Windows 运行时测试需要原生环境。Asio 的 Windows 链接依赖已显式包含 `mswsock`。

## 核对结论与现有基线

多数重复代码和模块边界问题成立。`Backend` 批次上限需要区分设备协商值、按周期计算值和回调的精确帧数。Push/Pull 仍需要跨线程共享生命周期，播放器只应等待当前正在借用的待回收声部。网络定时器应保留异常回滚。`ByteBlock` 按帧切片限于交错 PCM，终端合并重复字形后需要按列切取字形。

现有 Linux Release 配置启用了 ALSA 和 Opus，未找到 libudev。构建通过，放行本机回环后全量 CTest **151 项通过、2 项 ALSA 实机测试跳过、0 项失败**。Windows/WASAPI 和启用 libudev 的路径需要在实施阶段验证。

## 第一批 · 端点与后端

执行顺序为 **#5 → #6 → #4**。#19 的 PCM 原语可独立提交，先于各后端调用点迁移。

| 编号 | 核对结果与实施动作 | 验收重点 |
| --- | --- | --- |
| #5 | 重复状态和 Backend 双指针分支成立。引入单一 `Endpoint : Node`，通过稳定的 `PortSpec` 和方向提供端口视图。统一队列、占用、门控和准备逻辑，`Capture`/`Playback` 各保留方向专用的 `process()`、计数语义及 I/O 操作。`Backend` 使用一个 `Endpoint*`，方向从已绑定端点取得。`DeviceBinding` 在 #8 收敛。 [端点声明](source/plugins/endpoint.h#L18) · [Backend 绑定](source/backend/backend.cpp#L38) | 端口数、诊断字段、端点独占、采集和播放各自的预填充阈值、`close_graph()` 排空、渲染和工作线程零分配。 |
| #6 | `on_open()` 的隐藏帧数副作用和诊断 RTTI 都存在。改用 `OpenConfig` 并显式传帧数给 `prepare()`。回调可采用 `endpoint_batch_limit()` 的默认值；ALSA 返回实际协商周期，WASAPI/Null/WAV 保留现有周期换算及错误语义，避免把上界一律当成批次大小。回滚与解绑都先执行 `on_close()`，再释放工作区和端点占用。保留 `on_bind_ready()` 的 WAV 创建时点。单独收窄 `Backend` 接口并用诊断状态快照移除 RTTI，明确保留 `Draining` 与 `Stopping` 的区别。同步迁移 `TestBackend`。 [绑定顺序](source/backend/backend.cpp#L297) · [诊断状态](source/diag/graph_diagnostics.cpp#L150) · [测试后端](tests/support/test_backend.h#L37) | 回调精确帧数、设备协商/超限错误、诊断 JSON、OOM 后重新绑定、WAV 在分配成功前无文件副作用。 |
| #4 | 两对采集/播放适配器确实对称。把 PCM 规格验证和绑定准备收进 `PassiveBackend`，再合并 Push/Pull 与回调各自的头文件和实现文件。保留有方向的接口和类名，维持 Push 接收只读输入、Pull 提供可写输出及 10 ms 批次上限。同步更新 CMake 和测试引用。 [被动后端](source/backend/backend.h#L124) · [构建清单](source/CMakeLists.txt#L12) | 回调错误与静音、Push/Pull 参数检查、PCM 转换和并发测试。 |
| #19 | 可以抽象重复的字节计算、切片和清零。明确 `ByteBlock::subblock()` 仅用于交错 PCM，F32P 通过 `f32p_view().subblock()` 保留原声道步长；可写块的 `clear()` 处理空块。只在尺寸已验证后使用 `frame_bytes()`，保留乘法前检查。WAV 文件帧宽继续独立处理容器填充。 [字节视图](source/core/audio_primitives.h#L277) · [WAV 文件帧宽](source/backend/wav_file.cpp#L360) | `pcm_byte_values`、WAV 读写、24 位紧凑与填充格式、空切片和边界参数。 |

## 第二批 · 绑定生命周期与设备

| 编号 | 核对结果与实施动作 | 验收重点 |
| --- | --- | --- |
| #8 | 全图 RTTI 扫描、绑定后补写 ID、固定设备和热插拔逻辑混杂均成立。分三步实施。① `NodeBinding::bind(NodeId, Node&)` 传入 ID，稳定保存设备方向，完成绑定后登记设备；移除时先注销再重算唤醒，登记分配失败走完整回滚。保留按 NodeId 遍历/回调顺序及固定设备对 USB 候选的优先权。`graph_` 当前仍用于创建端点和计算周期，改由创建入口显式传入 `GraphService&` 后移除。② 分拆固定设备与热插拔特有状态，保留每方向一个槽位。③ 普通绑定改用独占所有权，Push/Pull 走专用注册入口并保留共享持有，维持原生命周期锁。移除时先撤销调用方查找，再解绑，最后移除端点；普通 WAV 绑定仍在外部副作用前预留图表项。 [图绑定与转发表](source/app/graph_service.cpp#L34) · [并发查找](source/app/graph_service.h#L106) · [设备路由](source/app/device_service.cpp#L577) | 扩展登记失败和热插拔槽位重试覆盖；运行 `regression.passive_registry_allocation_rollback`、`regression.graph_service_*`、`public.audio_center_push_pull_*` 及设备恢复用例。 |
| #3 | 平台代码混放和 Linux 无 libudev 时的空闲成员都存在。按 CMake 能力选择 udev、Windows 或空实现，平台字段进入内部实现。用内部派发方法简化回调包装；队列任务继续借用可失效的接收者，销毁时停止并 join 订阅线程，使已入队事件可在消费时丢弃。保留线程内的 COM 注册与注销。 [事件派发](source/app/device_monitor.cpp#L39) · [Windows 订阅](source/app/device_monitor.cpp#L595) | Linux 有/无 libudev 和无 ALSA 构建，Windows 构建，订阅失败、退出时仍有排队事件、默认设备顺序及 USB 插拔。 |
| #15 | ALSA 协商出参、瞬态错误分支及 WASAPI COM 检查都有重复。在 #6 后使用 `AlsaPcmConfig` 返回设备规格、period 与 buffer，保留协商顺序、映射策略及设备错误。集中 `EAGAIN`/`EINTR` 处理，保留取消、超时和部分写入推进。WASAPI 把是否允许 `RPC_E_CHANGED_MODE` 作为调用点的显式策略，工作线程严格要求 COM 初始化成功。可选 `Failure*` 仅控制是否记录，保持 HRESULT 到 `RetCode` 的映射。 [ALSA 恢复](source/backend/alsa_backend.cpp#L340) · [WASAPI 打开](source/backend/wasapi_backend.cpp#L297) | ALSA RW/MMAP、WASAPI 打开失败后重新绑定、设备丢失/超时/取消及实机播放采集。 |

## 第三批 · 网络接收与编解码

执行顺序为 **#2 → #1 → #7 → #18**。#12 独立提交，以便单独核对数值回归。

| 编号 | 核对结果与实施动作 | 验收重点 |
| --- | --- | --- |
| #2 | 十个策略常量和函数确实与包环形缓冲混放。当前 64 槽来自 `JitterBuffer::slots`。把时序策略和窗口尺寸放入 `net_policy.h`，让 `JitterBuffer::slots` 引用同一尺寸；`Histogram`、`NetRx` 和策略测试直接包含所需头文件。 [时序策略与窗口](source/net/jitter_buffer.h#L12) | `io.network_jitter`、`io.network_jitter_histogram`，保持目标、缓冲、重缓冲和待机阈值。 |
| #1 | `SourceSession` 的接收状态机不访问 Asio 或 `GraphService`；通过 `NetRx` 和共享 `RxScratch` 提供媒体处理。移入 `source/net/rx_session.{h,cpp}`，`NetService` 值持有一个 scratch，缓冲仍按需扩容并由 NetIO 串行借用。`Wakeup` 同时服务 TX 和定时器聚合，放到双方可依赖的内部头；`from_ms()` 也有 TX 调用。此提交保持原状态机和诊断快照。 [会话与共享缓冲](source/app/net_service.cpp#L28) · [定时器聚合](source/app/net_service.cpp#L1529) | `io.network_shared_rx_scratch`、环回、优先级、静音、缺包和 EOS 路径。 |
| #7 | PCM/Opus 是封闭实现，编码器/解码器包装层可改为值类型。用 C++14 可移动的内部类型、在 `.cpp` 销毁 Opus 句柄。先迁移 TX，再迁移 RX；RX 明确表示尚未配置，格式切换成功后才替换当前解码器。共享末样本/淡出逻辑，保持 Opus FEC、PLC 及 Pending conceal 不推进历史的语义。移出包周期和初始大小计算，并维持禁用 Opus 时的错误码。 [Codec 接口](source/net/net_codec.h#L17) · [Opus 丢包处理](source/net/net_codec.cpp#L178) | `io.network_opus_*`、`io.network_tx_periods`、`io.network_legacy_receive`，Opus 开关两种构建。 |
| #18 | 入队后无需完整协议头。改为紧凑 `Slot` 和 `QueuedPacket`，直接用无符号游标和偏移定位槽位，通过游标及包内容验证跨 `uint32_t` 回绕。窄化前从已校验的包尺寸推导上界。在格式切换时先备齐解码器、容量和重采样资源，再清队列并发布格式。容量已够时原地复用。原文的 48B → 12B 是槽位本身的布局估算，按目标 ABI 实测。 [槽位布局](source/net/jitter_buffer.h#L69) · [切换格式](source/app/net_service.cpp#L267) · [回绕测试](tests/io/network_tests.cpp#L218) | 缺口、重复包、回绕、优先级、扩容期间的已排队 payload，及格式切换失败后保留旧配置。 |
| #12 | 可以封装 `SkewEstimator`。`break_timing()` 已将 pending 计数归零，旧 `skew_pending_late_` 不会贡献旧样本；本次可顺带清理状态，保留上一段估计的校正值。继续按现有中心化公式计算残差；把均值对折叠成截距会改变浮点舍入，涉及限幅及门限，应另行验证再决定。 [分段重置](source/net/jitter_histogram.cpp#L46) · [残差与拟合](source/net/jitter_histogram.cpp#L156) | `io.network_jitter_ols_*`、乱序、路由突变、时钟变化和分段后的保留值。 |

## 第四批 · 引擎、DSP、播放器及局部清理

| 编号 | 核对结果与实施动作 | 验收重点 |
| --- | --- | --- |
| #9 | `Engine` 有三个并列的堆内对象。合为一个 `Impl`，值成员按 `Graph`、`Runner`、`Clock` 声明，使 `Clock` 先析构并 join。保留周期校验时点和 const 查询行为；可与 #14 共用内部查找逻辑。 [构造和析构](source/core/audio_engine.cpp#L787) | `core.*`，重点检查时钟边界、活动计划回滚、运行中析构。 |
| #10 | 斜坡在一次非空 `process()` 内完成，中途恢复分支不可达。用 `applied_gain_` 表示上一块已应用增益；保留精确过零、目标增益用于最后一帧、无输入吸收最新目标、稳态零增益标记输出不活动。 [斜坡与活动状态](source/plugins/matrix.cpp#L86) | `dsp.matrix_block_ramp`、`dsp.matrix_and_mix_activity`、`dsp.stateful_nodes_rejoin`。 |
| #11 | `network_playback` 是可移除的逐块参数。网络正常播放显式开启 `keep_active`，Player 和 EOS drain 使用 `false`，保留门控发布与原子读取顺序，以及欠载计数和高优先级输出端口语义。复用累加逻辑时仅覆盖实际读取的有效帧。 [槽位读写](source/plugins/playback_slot.h#L32) · [网络 EOS](source/app/net_service.cpp#L713) | `dsp.player_slots`、`io.network_rx_eos`、`io.network_eos_priority` 及 Player 渲染零分配。 |
| #13 | `find_free_voice()` 会等待读线程把空的 `Draining` 声部处理成 Idle，有被另一个播放器 I/O 拖延的路径。在线程锁内先标记 Idle 并认领该声部，只等 `reading_` 指向该声部时的借用结束，再清理文件、队列和路径。保留 stop-all 先取消整组、只等该播放器的在途借用的语义。保留同路径优先回收和 `BUSY` 行为，并用 `first_channels()` 替代两处手工视图。 [声部回收](source/app/player_service.cpp#L337) · [读线程借用](source/app/player_service.cpp#L433) | `public.player_recycles_files`、`public.player_*`；补覆盖另一个声部的读操作被占用时仍可回收已空声部。 |
| #14 | 探测缺失节点确实通过异常实现。为诊断增加内部非抛异常的节点查找，原 `node()` 保留 `EPORT`/`ENODE`/`ETYPE` 路径。拆分单删和全删入口，可复用底层提交过程；保持 clean draft 要求、缺失但曾登记的 meter 返回 `removed=0`、未登记 ID 的错误及提交失败后重试语义。 [探测与删除](source/app/diag_service.cpp#L209) | `io.diag_meters`、`io.diag_request_errors`，外部已删除、非诊断 meter、全部清理与提交失败。 |

### #20 局部改动逐项安排

1. **工作线程状态。** `has_input_` 只由同步 drain 消费，可改为同步循环局部状态；采集路径根据成功返回的帧数更新。保留 FIR 尾部排空、状态原子的 acquire 读取，以及停止和退出通知的发布顺序。与 #6 分开提交。 [同步 drain](source/backend/backend.cpp#L578)
2. **`ChannelMap` 移动。** 默认移动保留源的维度，问题成立。实现 `noexcept` 移动构造与赋值，源回到空映射，处理自移动；确认构造及拷贝仍保证尺寸一致后，移除三处防御性的系数总数校验。`include/` 中的类型保持现有调用形式，增加移动后空映射及复用的检查。 [公开声明](include/audio_plugins.h#L103) · [拷贝 OOM 保证](source/app/channel_map.cpp#L28)
3. **`MuteRule` 匹配。** 通配语义可用显式标志表达，区分空字符串和合法 `0.0.0.0`，保留匹配、去重及诊断输出。原文两个 `IpFilter` 加 token 的布局在常见 ABI 下通常为 20B；若要达到 12B，直接并列存两个 `uint32_t` 地址，再存标志和 token，并实测。随网络批次提交。 [静音规则](source/app/net_service.cpp#L763)
4. **`PlayerService` 值成员。** 构造无显式控制线程依赖；值成员需要明确关闭契约，使构造回滚和正常销毁中 Graph 都在 Player 之前销毁。当前读线程是在控制侧销毁顺序中 join，可显式保留同一关闭时点。安排在 #13 后。 [控制侧销毁顺序](source/app/audio_center.cpp#L36) · [读线程析构](source/app/player_service.cpp#L399)
5. **定时器与热路径。** 暂缓 `noexcept` 与删除两段回滚。仓库的 Asio 1.38.2 `basic_waitable_timer` 没有建议的 `cancel(error_code&)` 重载；`expires_at()` 和 `async_wait()` 也需分别审查。单独设计待处理标志与启动失败的恢复路径后才考虑改签名。周期缓存可独立处理；若复用 `buffered_ms()`，应让 gap 判断沿用已读取的 `available`，保持同次队列采样。 [定时器调用](source/app/net_service.cpp#L1529) · [Asio 声明](vendor/asio-1.38.2/include/asio/basic_waitable_timer.hpp#L409) · [缺包判断](source/app/net_service.cpp#L604)
6. **其他去重。** Push/Pull 创建 helper 随 #8 的转发入口收敛；`Mixer::inspect()` 每份掩码各读一次，保证该掩码在整张表内一致，三份原子值仍各自采样；协议掩码随 #2 的网络整理集中，保留旧协议兼容；ASRC 私有字段后缀在相关文件独立整理。 [Push/Pull 创建](source/app/audio_plugins.cpp#L245) · [Mixer 诊断](source/plugins/mixer.cpp#L186) · [协议头](source/net/net_protocol.h#L86) · [ASRC 状态](source/core/sinc_resampler.h#L43)

## 第五批 · ae-ctl

| 编号 | 核对结果与实施动作 | 验收重点 |
| --- | --- | --- |
| #16 | 八个 `ostream` 重载没有调用者。删除重载，将设备列表渲染从 JSON 视图模块移出，按节点、后端和网络视图提取逻辑。统一事件与节点类型相关的分发前，固定现有字段缺失、格式与回退规则；`Matrix` 和 `Generic` 可先合并共同摘要路径，核对其他入口的 runtime 字段处理后再删枚举。共用空表文案和错误去重。 [重载声明](tools/ae-ctl/diag_view.h#L17) · [节点摘要](tools/ae-ctl/diag_view.cpp#L1182) · [节点标题](tools/ae-ctl/diag_view.cpp#L1301) | `io.ae_ctl_views`、`io.ae_ctl_live`、`io.ae_ctl_devices`、`io.ae_ctl_network`，保持输出顺序、空表、连接摘要及旧诊断字段回退。 |
| #17 | 位置下标配置和逐字形 `Span` 确有维护成本。先引入 `ColumnSpec`，保持宽度下限、收缩顺序、换行和表头样式。把重复 UTF-8 单列字形存为带字形步长的 span，并让 `columns()`/`append_slice()` 按列映射字节后再删除 `\0` 哨兵，否则切片会把整条合并 span 输出。命令分发可消除内部 `Summary` 枚举并拆开 meter 指令，保留 Windows 富文本初始化及管道/重定向二进制 stdout。 [列映射与切片](tools/ae-ctl/term_ui.cpp#L55) · [Windows 输出](tools/ae-ctl/main.cpp#L10) | `io.ae_ctl_terminal`、`io.ae_ctl_meter`、`io.ae_ctl_protocol`；验证切片跨字形边界、窄终端、富文本对齐和 raw dump 字节一致。 |

## 每批验收

- 在 C++14 下构建并运行全量 CTest。网络、诊断和 CLI 需要本机回环可用。先按本批验收重点定位问题，再跑全量；计入实际运行的用例，单独记录硬件跳过。
- 端点与所有权批次全跑 `regression`。保持 `CommandQueue::sync()` 的栈上任务、`NetService::HandlerAllocator`/`HandlerStorage`、WAV 的 `on_bind_ready()`，以及 `AudioCenter::stop()`、析构与音频处理的零堆分配约束。 [现有分配回归清单](tests/CMakeLists.txt#L138)
- 涉及平台的批次覆盖 Windows/WASAPI 和 Linux ALSA 有无 libudev 配置。网络批次额外运行 `AEREBORN_ENABLE_OPUS=OFF`。使用已配置设备运行采集、播放和 USB 热插拔硬件用例。 [实机配置说明](README.md#L122)

```sh
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```
