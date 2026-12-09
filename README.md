# AEReborn

AEReborn 是一个 C++14 音频图引擎。应用通过 `AudioCenter` 搭建音频图，连接硬件、WAV 文件和应用 PCM 数据流，并在运行期间调整路由、混音和音量。

## 项目结构

| 路径 | 内容 |
| --- | --- |
| `include/` | 公开头文件。 `audio_types.h` 定义采样规格、句柄和错误，`audio_center.h` 定义图宿主，`audio_plugins.h` 提供插件和端点接口。 |
| `source/app/` | 公开 API 的实现，以及图、设备、播放器和诊断服务。 |
| `source/core/` | 渲染计划、软件时钟、节点接口、控制队列、帧环和重采样。 |
| `source/plugins/` | Convert、Matrix、Mixer、Player 和图侧端点。 |
| `source/backend/` | ALSA、WASAPI、WAV、Null、PCM 推拉及回调后端。 |
| `source/diag/` | 图快照和诊断协议。 |
| `tools/ae-ctl/` | 查看运行中引擎的命令行工具。 |
| `tools/render_graph/` | 将 JSON 快照渲染为 SVG 的工具及其布局测试。 |
| `examples/`、`tests/` | 示例、自动化测试、实机测试和测试素材。 |

## 构建

需要 CMake 3.16+ 和支持 C++14 的编译器。默认启用的 Opus 还需要 C 编译器。在 Linux 上安装 ALSA 开发库可启用硬件端点，再安装 libudev 开发库可启用设备事件监听。Windows 使用 WASAPI。CMake 优先使用 `vendor/` 中的 Asio、Opus 和 nlohmann/json，缺失时下载项目指定的版本。可用 `-DAEREBORN_ENABLE_OPUS=OFF` 构建仅支持 PCM 网络音频的版本。nlohmann/json 用于 `ae-ctl`。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

应用可用 `add_subdirectory()` 接入本项目并链接 `aereborn::aereborn`，然后直接包含 `audio_center.h` 或 `audio_plugins.h`。只构建静态库时，在配置命令中加上 `-DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TOOLS=OFF`。

## 工具

### ae-ctl

```sh
cmake --build build --config Release --target ae-ctl
./build/tools/ae-ctl/ae-ctl
```

每个 `AudioCenter` 会尝试启动本地诊断服务。启动成功后，日志中的 `diag server listening on 127.0.0.1:<port>` 给出端口。运行 `ae-ctl <port>` 直接连接，或者从工具内执行 `connect <port>`。用 `status` 查看引擎状态，`nodes`、`node <id>` 和 `backends` 查看节点及后端，`graph` 查看执行顺序与路由，`dump snapshot.json` 保存原始快照。运行 `help` 可查看全部命令。

默认使用 ASCII 界面。加上 `-r` 或 `--rich` 可启用 ANSI 高亮与 UTF-8 分隔线和进度条，例如 `ae-ctl --rich <port>`。此模式下可用 `clear`（简写 `cls`）清屏。两种模式均保留 `dump` 的原始 JSON 字节。

运行 `ae-ctl dev` 或在交互界面输入 `devices`（简写 `dev`），可直接列出本机的 ALSA 硬件 PCM 或 WASAPI 活动端点，无需连接诊断服务。按 `DIRECTION` 列选中所需设备后，将 `SELECTOR` 列的值填入 `DevConfig::name`。应用也可以直接调用 `enumerate_devices()` 获取这份列表。

Visual Studio 等多配置生成器将程序写入配置子目录，例如 `build/tools/ae-ctl/Release/ae-ctl.exe`。

### render_graph

在 Linux 或 Windows 上使用 Node.js 18+ 和 npm 构建。Windows 打包还需 Windows SDK 中的 `mt.exe`。PowerShell 中可用 `npm.cmd` 执行 npm 命令。

```sh
cmake -S . -B build
npm --prefix tools/render_graph ci
cmake --build build --target render_graph
./build/tools/render_graph/render_graph tools/render_graph/fixtures/sankey_reference.json build/reference.svg
```

已有旧版 `build/` 时也需要先执行配置命令，更新其中的 `render_graph` 目标。构建结束会打印产物的完整路径。程序位于构建目录的 `tools/render_graph/` 下，Windows 文件名为 `render_graph.exe`。

也可直接运行 `npm --prefix tools/render_graph run build:exe`，产物写入 `build/tools/render_graph/`。打包时会下载并校验 QuickJS-ng 0.18.0，缓存保存在构建目录的 `quickjs-ng-0.18.0/` 下。使用本地 QuickJS-ng 时，在 npm 打包命令后追加 `-- /absolute/path/to/qjs`，并把 `LICENSE` 和 `LICENSE.mimalloc` 放在 qjs 同一目录。

打包后的程序内置运行时，可在对应系统和架构上直接执行。省略目标路径时，程序在 JSON 同目录生成同名 SVG。支持 `--help` 和 `--licenses`。也可直接用 `node tools/render_graph/render_graph.js INPUT.json [OUTPUT.svg]` 运行脚本。示例 `wave_test` 接收两份 48 kHz 双声道 WAV，启动时将 `complex_public_scene.json` 写入工作目录，运行期间可输入 `json` 更新快照。

## 音频图与运行约定

- **节点与端口**。用 `NodeId` 标识节点，端口下标从零开始。`connect(source, mix[1])` 将第一个输出接到第二个混音输入，`disconnect(mix[1])` 断开该输入。每个输入只接一条线，缺少输入时补静音。连接双方的采样率、声道数和格式必须一致。公开 DSP 节点使用 F32P。`Convert` 转换采样率，`Matrix` 应用声道映射和增益，`Mixer` 对多路输入求和。
- **草稿与提交**。图编辑写入草稿，`commit()` 校验并发布执行计划。`start()` 提交待处理的草稿并启动图。运行中的计划在音频块边界切换，准备失败时保留当前计划。公开控制接口串行派发到控制线程，可以阻塞。建图和启动错误通过 `Error::code()` 查询，析构前应结束对实例的外部调用。
- **时钟与缓冲**。每个引擎由一条软件时钟线程推进，支持 5、10 和 20 ms 周期，默认 10 ms。支持 8、11.025、16、22.05、24、32、44.1 和 48 kHz 采样率。端口按累计帧位置计算每块帧数，例如 44.1 kHz 在 5 ms 周期交替处理 221 和 220 帧。渲染侧使用预分配缓冲，硬件和文件 I/O 通过有界队列交接，异步硬件后端按队列水位补偿设备时钟漂移。
- **PCM 端点**。硬件、WAV、回调和推拉端点在图侧使用 F32P，并在后端交接 PCM。回调和推拉接口接收交错小端 PCM，推拉返回实际传输帧数。硬件、推拉和播放器的缓冲由引擎周期推导。应用 PCM 回调在端点工作线程执行，批次用精确帧数指定。传入零时使用对应采样率下最大的引擎块帧数，例如 44.1 kHz 和 5 ms 对应 221 帧。
- **网络音频**。发送端 `create_onet()` 默认使用 PCM。传入 `NetCodec::Opus` 可发送 8、16、24 或 48 kHz 的单声道或双声道音频。引擎支持的其他采样率可在发送节点前用 `create_convert()` 转为 Opus 支持的采样率。发送端的 UDP 负载上限为 1400 字节（含音频协议头）。接收端按包头识别编码，可同时接收 PCM 和 Opus，每个包最多承载 20 ms 音频。
- **设备与恢复**。设备标志通过 `DevConfig::flags` 设置，ALSA 默认使用 MMAP，需要 RW 时设置 `MEMCPY`。裸 ALSA 卡名对应 `DEV=0`，其他子设备可写完整 PCM 名。Linux 按引擎周期请求硬件 I/O。固定 USB 设备、创建时无法确认总线的固定设备、ALSA 默认设备、`HOTPLUG` 槽位和 Windows 硬件端点的请求周期下限为 10 ms。ALSA 的 USB 缓冲以至少 4 个周期、约 20 ms 为协商目标，并接受设备支持的较小缓冲。硬件队列以图块帧数、I/O 批次帧数和相位滑过所需帧数中的最大值为底线，再加 Linux 3 ms 或 Windows 6 ms 的调度余量。采集达到该目标后开始读队列，播放还会为首批设备读取预留额外帧。可通过 `ChannelMap` 配置主映射和备用映射，两者的硬件声道数须不同。`channels` 默认为 `0`，此时图侧声道数由 `primary_map` 推导，未设置 `primary_map` 时使用双声道。设备状态回调由控制线程执行。`RECOVERSOFT` 可在设备或 I/O 失败后重连，`RECOVERHARD` 还处理超时和定期重开。`HOTPLUG` 使用空设备名创建按方向匹配的 USB 槽位，与固定恢复模式互斥。设备离线时保留图连接，受影响的分支补静音或丢弃输出。
- **WAV 播放与录制**。一个图宿主可创建多个独立 Player，调用 `play(audio, player, path)` 选定节点并按需传入本次播放的非负增益。单声道 WAV 会复制到播放器的各声道。读盘以约 10 ms 音频为一批，缓冲达到补帧水位后开播，短音频可在读完后直接播放。普通和高优音轨分别从 `player[0]`、`player[1]` 输出。配置了高优输入的 Mixer 会在一块内压低普通输入，在高优消失后恢复。`stop_play(audio, player)` 停止该节点的全部音轨。单文件 WAV 输出在创建时覆盖已有目标文件，编号分卷会跳过已有文件。
- **诊断**。在 `ae-ctl` 中用 `dump` 获取版本化快照，用 `meter` 在运行中的输出端口挂载电平探针。快照包括草稿节点、端口、连接、后端状态和已提交的 `plan_order`。`in_plan` 标记节点实例或连接是否属于当前计划。队列水位是估计值，`underrun` 和 `overflow` 分别计入采集缺帧和播放丢帧。

## 编码约束

### 命名

名称用能清楚表达用途的最短写法。缩写要能从组合词或局部上下文读懂。同一个值在相邻函数中沿用同一术语。区分计数和索引，例如 `conn_count` 和 `conn_index`。短循环可用 `i` 和 `ch`，跨多个步骤使用的变量应写明角色。

| 场景 | 写法 |
| --- | --- |
| 连接 | 单独指一个连接时用 `connection`，组合词可用 `conn`，如 `conn_id`。 |
| 端口 | 使用 `NodeId` 和从零开始的下标，例如 `mix[1]`。`connect(from, to)` 先写输出，后写输入。 |
| 数据块 | `I` / `O` 表示输入和输出，`B` / `F` 表示字节视图和平面浮点视图。沿用 `IBBlock`、`OBBlock`、`IFBlock` 和 `OFBlock`。 |
| 声道 | 循环索引用 `ch`，声道数用 `channels`，按方向区分时用 `input_channels`、`output_channels`。 |
| 采样率 | 端口使用 `BandWidth` 类型和 `bandwidth` 字段，单位为 Hz。重采样内部可用 `src_fs`、`dst_fs`。 |
| 数据单位 | 使用 `frames`、`samples` 和 `bytes`，必要时写出 `frame_offset`、`byte_offset` 或 `period_ms`。 |

- 成对变量使用相同的方向词、后缀和缩写程度。成对类型和接口用等长的区分词，保持词位和后缀一致，例如 `NodeId` / `ConnId`、`byte_view()` / `f32p_view()`。视图名称应体现访问方式或样本格式。
- 局部变量、参数、函数和文件名用 `snake_case`，私有成员加 `_` 后缀。类型和采样率枚举值用 `PascalCase`，例如 `BandWidth::CDQuality`。状态、周期和 PCM 格式用大写名称，例如 `RetCode::EPORT`、`BlockPeriod::INR_05MS` 和 `SampleFormat::S24_3LE`。
- 同一组件的头文件和实现沿用相同主文件名，成对模块使用对称名称。C++ 测试用例文件以 `_tests.cpp` 结尾。

### 类型与接口

- 使用 C++14 和 `aereborn` 命名空间。优先复用现有类型，只有需要表达独立的含义、约束、所有权或生命周期时才引入新类型。普通计数和索引沿用现有整数类型。
- 应用通过 `aereborn::aereborn` 链接静态库，目标只公开 `include/`。库内测试和示例需要内部头文件时，显式将 `source/` 加到目标的私有搜索路径。
- 每项规格保留一个定义来源。`source/core/audio_primitives.h` 提供内部校验和位宽计算，样本位深与存储字节数从 `SampleFormat` 推导。端口声明采样率、声道数和格式，Engine 持有推进周期。
- 节点操作接收端口下标为零的 `NodeId`。连接保留两端的端口下标，遍历图时用 `base()` 取得节点句柄。
- 函数名和参数顺序应体现数据方向。公开接口集中表达调用方需要配置、传递或查询的内容，底层辅助函数和临时状态留在所属实现内。用普通函数和直接的成员状态复用共同逻辑。模板用于有编译期差异的场景，例如固定端口数。采样率和处理周期作为运行时规格传递。
- 在类及其公开接口的声明处使用 `///` 格式的 Doxygen 注释。用 `@brief` 说明职责，按需用 `@param`、`@return`、`@pre` 和 `@note` 记录参数、结果和调用约定。借用缓冲或跨线程调用时，注明所有权、有效期和线程约束。

### 错误处理与资源管理

- 构造、节点创建、网络初始化、图编辑、提交和启动用 `aereborn::Error` 报告失败，调用方通过 `Error::code()` 取得状态码。`play()`、`stop_play()`、增益、静音、优先级和网络目的地控制返回 `RetCode`。用 `if (!status)` 检查失败，用 `status.what()` 获取通用原因。`play()` 返回 `OK` 表示请求已接受，后续读盘失败写入播放器日志。分配、线程创建以及自定义节点抛出的异常直接传播给调用方。
- 后端驱动用 `RetCode` 或 `Result<T>` 报告状态，确认成功后再读 `value()`。绑定和启动的控制边界用 `throw_if_error()` 或 `value_or_throw()` 转换错误，工作线程通过 `last_error()` 报告终止原因。`on_open()` 在控制侧运行，资源准备异常可向上抛出。
- 工作线程 I/O 钩子、实时渲染、DSP、后端停止和解绑使用 `noexcept`。I/O 返回设备错误，DSP 和队列返回处理结果，内部前置条件用断言检查。`push()` 和 `pull()` 同样使用 `noexcept`，返回实际传输的帧数，无法传输时返回零。设备通知和诊断保留异步状态码，回调必须正常返回。公开停机和析构使用 `noexcept`，停机的同步派发无需堆分配。
- 在建立约束的入口校验数据，例如连接时检查完整端口规格与输入占用，Matrix 构造时检查矩阵尺寸，绑定时检查设备缓冲长度和占用状态。资源准备成功后再发布可用状态。失败时通过资源所有权和作用域清理回滚，保留调用方可以重试的状态。

### 音频处理

- 时钟每次推进一个固定的引擎周期，节点按端口规格写满当期输出块。每个输入只接一个来源，连接只读借用上游输出。Mixer 完成多路混音，Matrix 的行对应输出声道，列对应输入声道。
- 普通 DSP 使用平面 IEEE float32（F32P），其他模块和 PCM 算法明确声明实际格式。Convert 负责格式和采样率转换，Matrix 负责声道映射和增益。设备节点保持固定的图侧规格，硬件后端在 PCM 边界应用显式声道映射。同采样率的 float32 透传和单位增益的单路复制保留样本位表示。
- 在 `prepare()` 中分配缓冲并准备滤波资源。渲染路径使用已校验的数据，避免堆分配、日志、阻塞 I/O 和锁等待。

## 测试与验证

- 业务接口和分支应有明确的调用需求，测试沿实际入口验证业务契约。改动集中在受影响的接口和实现，沿用周围代码风格，注释优先说明约束和原因。优先复用已有测试，在具体回归缺少覆盖时补充用例。
- 音频测试检查实际帧数、声道数和输出值。路由测试使用测试源，经 Convert、Mixer、Matrix 和测试收端验证显式连接，设备交接使用 Capture / Playback。格式转换用独立的字节参照，混音和重采样用独立的数值参照。各场景独立注册到 CTest，共用准备和断言工具以及路由驱动逻辑。
- CTest 按 `core`、`dsp`、`bus`、`io`、`public` 和 `regression` 分组。用 `ctest --test-dir build -C Release -L public --output-on-failure` 验证公共接口。Python 3 可用时，CTest 也会运行 `ae-ctl` 的集成测试。渲染器测试用 `npm --prefix tools/render_graph test` 运行。
- 实机用例带 `hardware` 标签，缺少设备配置时跳过。Linux 用 `AEREBORN_ALSA_CAPTURE_PCM` 或 `AEREBORN_ALSA_PLAYBACK_PCM` 指定 PCM，Windows 用 `AEREBORN_WASAPI_CAPTURE_ID` 或 `AEREBORN_WASAPI_PLAYBACK_ID` 指定端点。USB 插拔测试在 Linux 上需要 libudev，可将 `AEREBORN_USB_HOTPLUG` 设为 `capture` 或 `playback`，再用 `ctest --test-dir build -C Release -R '^io.usb_hotplug_hardware$' -V` 按提示操作。MSVC 的分配回归测试使用 Release。
