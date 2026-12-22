# AEReborn

AEReborn 是一个音频图引擎，支持硬件设备、WAV、PCM 数据流、网络音频、混音和运行时路由。引擎内部使用 C++14，对外通过一个动态库提供 C11 接口。C 和 C++ 应用都可以直接使用。

| 使用场景 | 包含的头文件 | 链接目标 |
| --- | --- | --- |
| 创建音频服务、编辑图、传输音频 | [aereborn.h](include/aereborn.h) | `aereborn::aereborn` |
| 在另一个进程按名称控制音频服务 | [aereborn_ctl.h](include/aereborn_ctl.h) | `aereborn::aereborn` |

音频服务只需 `aereborn.h`。控制头文件单向包含它以复用状态码和导出宏。原先链接 `aereborn_ctl` 的程序需要改用 `aereborn` 重新链接。原有 C++ 实现头文件已移入 `source/`，不再作为 SDK 发布。

## 构建

需要 CMake 3.16+ 和支持 C++14 的编译器。启用 Opus 需要 C 编译器，示例和测试使用 C11。CMake 优先使用 `vendor/` 中的 Asio、Opus 和 nlohmann/json，缺失时下载指定版本。只有 `ae-ctl` 使用 nlohmann/json。

Linux 构建必须同时具备 ALSA 和 libudev 的开发包，缺少任一项时 CMake 会在配置阶段报错。Debian / Ubuntu 可用 `sudo apt install libasound2-dev libudev-dev` 安装。交叉编译时，使用目标系统的头文件和库，可通过 `UDEV_INCLUDE_DIR` 和 `UDEV_LIBRARY` 指定 libudev 的头文件目录和库文件路径。Windows 使用 WASAPI，无需这两个开发包。

```sh
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --config Release --parallel
```

默认构建动态库，Linux 与 Windows 的全部产物均统一输出到构建目录下的 `bin/`（例如 `build/release/bin/libaereborn.so` 或 `build/release/bin/aereborn.dll` 及导入库、`ae-ctl` 等）；对外分发时手动拷贝动态库以及 `include/aereborn.h`、`include/aereborn_ctl.h` 即可。

| CMake 选项 | 默认值 | 作用 |
| --- | --- | --- |
| `AEREBORN_BUILD_SHARED` | `ON` | `ON` 构建动态库；`OFF` 构建静态库（适合以子项目源码方式接入） |
| `AEREBORN_BUILD_CLI` | 顶层 `ON` / 子项目 `OFF` | 构建独立的 `ae-ctl`，无需部署音频动态库即可运行 |
| `AEREBORN_ENABLE_OPUS` | `ON` | 将 Opus 静态编入库。关闭后网络只支持 PCM |
| `BUILD_TESTING` | `OFF` | 构建测试并启用 CTest |

只构建库时使用 `-DAEREBORN_BUILD_CLI=OFF`。项目仅支持 Linux 和 Windows。Linux 部署环境需提供 `libasound`、`libudev` 和 `libgcc_s`（跨动态库展开 C++ 异常）运行库（无需 `-dev` 开发包）。Asio 以头文件方式使用，应用无需额外链接这些依赖。

## 外部应用接入

### 方式一：直接使用编译好的动态库和 C 头文件

把 `include/aereborn.h`、`include/aereborn_ctl.h` 与构建产物 `libaereborn.so`（或 Windows 下的 `aereborn.dll` 及导入库）拷贝给调用方即可。

Windows 应用链接对应编译器的导入库，并把 `aereborn.dll` 放到可执行文件旁或系统可搜索的目录。

### 方式二：作为 CMake 子项目接入源码

作为子项目引入时默认关闭 `ae-ctl`。下面的示例选择静态库。

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_audio LANGUAGES C CXX)
set(AEREBORN_BUILD_SHARED OFF CACHE BOOL "" FORCE) # 改为 ON 则链接动态库
add_subdirectory(third_party/AEReborn)
add_executable(my_audio main.c)
target_compile_features(my_audio PRIVATE c_std_11)
target_link_libraries(my_audio PRIVATE aereborn::aereborn)
```

完整接口文档可在仓库根目录执行 `doxygen docs/Doxyfile` 生成，入口为 `build/docs/html/index.html`。

## C11 接口

C 程序只需包含 [`aereborn.h`](include/aereborn.h)。`ae_center *` 管理整张图，`ae_node` 同时表示节点和它的第 0 个端口。要选其他端口，用 `ae_port(mixer, 1)`。`i` 表示音频进入图，`o` 表示从图输出。

下面的函数将双声道 PCM 输入接到输出。传入已创建的宿主，成功后可用 `ae_push` 和 `ae_pull` 传输数据。宿主销毁时会释放所有节点，包括中途创建成功的节点。

```c
#include "aereborn.h"

ae_status start_stream(ae_center *audio, ae_node *input, ae_node *output)
{
    const ae_spec pcm = {0};
    ae_status rc = ae_create_ipush(audio, pcm, input);
    if (rc != AE_OK) return rc;
    rc = ae_create_opull(audio, pcm, output);
    if (rc != AE_OK) return rc;
    rc = ae_connect(audio, *input, *output);
    if (rc != AE_OK) return rc;
    return ae_start(audio);
}
```

| 常见需求 | 调用与默认值 |
| --- | --- |
| 创建宿主 | `ae_create(NULL, 0, 0, &audio)` 使用回环地址、临时诊断端口和 10 ms 周期。用 `ae_diag_port(audio)` 查询端口。 |
| 使用默认声卡 | `ae_create_odev(audio, NULL, &speaker)`。指定设备时先将 `ae_dev_config` 零初始化。硬件格式为零时自动协商。设备离线时图仍可启动，可用 `ae_set_device_callback` 接收通知。 |
| 传输 PCM | `ae_spec` 各字段独立取默认值。全零为 48000 Hz、双声道、S16LE。`ae_push` 和 `ae_pull` 返回实际传输的帧数，可能小于请求值。帧数无需乘声道数。 |
| 调节音量 | `ae_create_gain(audio, 0, 0, 0.5f, &gain)` 将样本振幅缩放到一半。需要声道映射时用 `ae_create_matrix`，传 `&map` 自定义映射，传 `NULL` 使用双声道单位映射。 |
| 固定延迟 | `ae_create_delay(audio, 10, &delay)` 将所有声道延迟 10 ms。用 `ae_connect` 分别连接上下游。延迟不足整帧时向上取整，0 表示直通。 |
| 混音 | `ae_create_mixer(audio, 0, 0, 0, &mix)` 默认有 8 路输入。用 `ae_connect(audio, source, ae_port_auto(mix))` 接入首个空闲端口。 |
| 更新路由 | `ae_start()` 自动提交草稿。运行中改动路由后调用 `ae_commit()`。 |
| 结束使用 | 需要保留图以便重启时调用 `ae_stop(audio)`。彻底退出时先结束外部调用，再用 `ae_destroy(audio)` 一次性停止并释放宿主。 |

**升级注意：节点删除改为提交生效。** `ae_remove()` 立即从草稿删除节点和连线，名称和控制句柄随即失效。旧计划的 PCM 推拉、回调和设备 I/O 可以继续，直至新计划发布。调用方须在 `ae_commit()` 或 `ae_start()` 成功返回，或 `ae_destroy()` 完成后，才能释放被删除节点的回调上下文、读取已完成的 WAV 录音或复用独占设备和网络令牌。仅调用 `ae_stop()` 不会提交删除。若提交失败，请保留回调上下文并修正草稿后重试。

混音器、增益、转换器、NLMS、播放器和网络节点的采样率和声道数传零时使用 48000 Hz 和双声道。NLMS 的滤波器长度传零时，每个声道默认使用 64 个抽头。图端口使用 F32P。

建图和控制返回 `ae_status`，成功为 `AE_OK`，仅成功时写入输出参数。引擎和控制客户端都用 `ae_strerror(rc)` 查询错误说明。自动选择输入时，端口全满返回 `AE_INPUTBUSY`，没有输入返回 `AE_EPORT`。`ae_port` 仅用于显式下标，传入 65534 或更大的值会得到无效端口。

`examples/board_audio/` 中的[板卡服务和客户端](#linux-板卡双声卡音频服务)直接编译仓库中的 AEReborn 源码。`examples/iipb/` 中的 [IIPB 音频服务](examples/iipb/README.md) 单独链接预编译的 `libaereborn.so`。

### 自定义 DSP 回调

用 `ae_create_dsp(audio, "aec", rate, input_channels, output_channels, format, period_multiplier, callback, user, &node)` 创建单输入、单输出的 UserDSP 节点。图端口使用 F32P，回调接收交错 PCM。采样率、输入声道数、输出声道数、格式分别传零时默认 48000 Hz、2、2、S16LE。

每个节点独立指定周期乘数 `period_multiplier`。传 1 时每个引擎周期回调一次，传 0 返回 `AE_EPARAM`。从旧版升级时，请在 `format` 后补上乘数并重新编译调用方。节点预分配的音频缓冲区总量超过 64 MiB 时返回 `AE_TOOLARGE`。

乘数为 N 时，节点累计 N 个引擎周期的输入，交给独立工作线程处理。回调收到实际累计帧数、只读输入、已清零的输出和用户上下文。输入不活跃时提供静音。结果从下一个引擎周期开始分 N 次输出，启动前 N 个周期补静音。正常延迟为一个 DSP 周期，按总时长向上取整到帧。

| 采样率 | 引擎周期 | 周期乘数 | DSP 周期 | 每次回调帧数 | 延迟帧数 |
|---|---|---|---|---|---|
| 48 kHz | 10 ms | 3 | 30 ms | 1440 | 1440 |
| 44.1 kHz | 5 ms | 2 | 10 ms | 441 | 441 |
| 44.1 kHz | 5 ms | 3 | 15 ms | 661 或 662 | 662 |

工作线程必须在一个引擎周期内完成 PCM 转换和回调。错过期限时，整批输出补静音，过期结果丢弃。每个节点最多处理一批，下一批输入收齐时若工作线程仍忙，则跳过该批输入。其他节点仍按引擎时钟运行。

需要与 UserDSP 对齐时，在并行分支上加入 `Delay`，将 `delay_ms` 设为引擎周期毫秒数乘以周期乘数。若算法内部另有固定延迟，需将其计入补偿时间。可参考 [IIPB 示例](examples/iipb/README.md)。

```c
ae_create_delay(audio, delay_ms, &delay);
ae_connect(audio, source, delay);
ae_connect(audio, delay, sink);
```

首次连接成功时，延迟节点的输入和输出都沿用对端规格。先接上游或下游均可。首次连接前查询 `ae_output_spec` 或直接连接两个规格待定的节点会返回 `AE_ESTATE`。断开连接后规格保持不变，换用不同规格时需重新创建节点。

节点在图准备阶段按声道数和延迟帧数分配环形缓冲区，启动时补静音，每个节点的浮点音频缓存上限为 64 MiB。`ae-ctl` 可查看 `delay_ms` 和 `delay_frames`。

回调须及时返回，不得调用引擎控制或销毁函数。停止、暂停生效、移除生效和销毁会等待执行中的回调返回。C++ 异常使当前节点离线并持续输出静音，重新进入执行计划或重启引擎后可恢复。回调与宿主共用进程，段错误、内存破坏或 `abort()` 仍可能导致进程崩溃。

创建时必须传入非空且在宿主内唯一的名称。传入 NULL 或空字符串返回 `AE_EPARAM`，重名返回 `AE_DUPLICATE`。运行中可通过 `ae_set_name` 改名，不能清空。在 `ae-ctl` 用 `nodes UserDSP` 列出各实例，用 `watch 500 node @aec` 持续查看指定实例。`status` 的告警也会带上名称。计数从本次节点启动开始。

| 字段 | 含义 |
|---|---|
| `state`、`error` | 节点状态和离线原因。离线或正在超时的回调也会出现在 `nodes alerts` 中。 |
| `period_multiplier`、`period_us`、`delay_frames` | 周期乘数、DSP 周期（微秒）和正常延迟（帧）。 |
| `last_us` | 最近一次正常返回的回调耗时（微秒）。 |
| `running_us` | 当前回调已运行时间（微秒）。空闲时为 0，超过图周期时显示 `DSP OVERRUN`。 |
| `missed_outputs` | 本次启动以来未按时取得输出的引擎周期数，不含启动时的首个 DSP 周期。回调过慢或线程调度延迟都会使该值增加。 |

### 网络音频收发

每个音频中心只需配置一次 UDP 服务。下面将已有的 48 kHz 双声道音源 `source` 发往对端的接收节点，省略错误处理。

```c
const ae_net_destination dest = {.ip = "192.168.1.20", .port = 19000, .token = 88};
ae_node tx;
ae_configure_network(audio, "192.168.1.10", 0, NULL);
ae_create_onet(audio, 66, 48000, 2, AE_PCM, &tx);
ae_add_net_destination(audio, tx, dest);
ae_connect(audio, source, tx);
ae_start(audio);
```

对端调用 `ae_configure_network(audio, "192.168.1.20", 19000, NULL)`，用 `ae_create_inet(audio, 88, 48000, 2, &rx)` 创建接收节点，连接播放设备后启动。目标的 `token` 与接收令牌 88 一致。发送令牌 66 用于[区分音频来源](docs/network-receive.md)。运行中可用 `ae_remove_net_destination(audio, tx, dest)` 停止向该目标发送，无需提交音频图。

升级时请用新头文件重新编译所有调用方。`ae_configure_network` 的地址参数移到了端口之前，本地和远程增删目标都改为按值传入 `ae_net_destination`。接收端静音按输出端口控制，同一端口的所有来源一起生效。

### Linux 板卡双声卡音频服务

[板卡服务](examples/board_audio/board_service.c) 同时打开 `hw:APE,0` 和 `hw:FSCBT1104QI,0` 的采集和播放端点，使用 48 kHz 双声道音频图和 10 ms 处理周期。ALSA 后端协商硬件采样格式。

- 发送时，APE 采集双声道，FSCBT1104QI 采集单声道并复制到左右声道。两路相加后乘以 0.5，送到 PCM 发送节点 `tx`（发送令牌 66）。启动时目标列表为空。
- 接收时，`rx` 在 UDP 19000 接收令牌为 88 的音频。播放混音器 `playback` 的输入 0 接 `rx[0]`，输入 1 接本地 `player[0]`，经 `playback_gain` 矩阵（初始增益 1.0）后送到两张声卡，高优先级端口未接入。本地 WAV 不送入网络发送节点。

从仓库根目录运行以下命令。服务和 SDK 各自静态链接 AEReborn，无需部署 `libaereborn.so`。板卡和客户端架构不同时，用各自的工具链和独立的构建目录分别编译。

```sh
cmake -S examples -B build/board -DCMAKE_BUILD_TYPE=Release
cmake --build build/board --target board_service --parallel
# 在板卡上指定本机 IPv4，监听 TCP 17900 和 UDP 19000
./build/board/board_service 192.168.1.10
```

服务支持 Ctrl+C 和 SIGTERM 停止。声卡离线时会自动重试，可用 `ae-ctl 192.168.1.10:17900 -c backends` 检查四个端点的实际状态。重启服务后需要重新下发目标。

### 客户端 SDK 和全功能 demo

[公共头文件](examples/board_audio/include/board_audio_sdk.h) 只依赖标准 C 头文件。交付时手动选取该头文件、构建生成的 SDK 动态库（Linux 下为 `build/client/libboard_audio_sdk.so`，Windows 下还需导入库）和 [demo 源码](examples/board_audio/board_audio_demo.c)。旧客户端应将 `ae_spec`、`ae_status`、`AE_OK` 和 `AE_S16LE` 分别改为 `ba_spec`、`ba_status`、`BA_OK` 和 `BA_S16LE` 后重新编译。错误信息由 `ba_strerror` 提供。

```sh
cmake -S examples -B build/client -DCMAKE_BUILD_TYPE=Release
cmake --build build/client --target board_audio_demo --config Release --parallel

# Linux 下直接运行构建出的 demo
./build/client/board_audio_demo 192.168.1.10 192.168.1.20 /audio/prompt.wav
```

三个参数依次是板卡 IPv4、板卡能访问的客户端 IPv4、板卡上已有的 WAV 文件路径。回环测试时服务和客户端地址都填 `127.0.0.1`。客户端使用动态分配的 UDP 端口接收采集流。

demo 检查连接、开启采集并降低增益，推送一秒 500 Hz 双声道 PCM，再循环播放板卡 WAV，依次静音和恢复四个端点，最后停止文件和采集。

采集回调直接写入当前工作目录的 `capture.pcm`，每次运行都会覆盖同名文件。文件为 48 kHz、双声道交错、S16LE 裸 PCM，可用 `ffplay -f s16le -ar 48000 -ac 2 capture.pcm` 试听。

建议在刚启动的独占服务上演示，程序会修改全局设置，正常结束时四个端点均解除静音，采集和播放增益分别恢复到启动值 0.5 和 1.0。

## 项目结构

| 路径 | 内容 |
| --- | --- |
| `include/` | 仅包含音频服务与控制客户端的两个公共 C 头文件。 |
| `examples/board_audio/` | 面向板卡业务进程的独立 C11 封装 SDK 与示例。 |
| `examples/iipb/` | USB 采集、四声道虚拟声卡路由与用户 DSP 回调示例。 |
| `cmake/` | 第三方依赖声明（Asio、Opus、nlohmann/json）。 |
| `source/app/` | C 接口、宿主生命周期、图、设备、网络、播放器和诊断服务。 |
| `source/core/` | 音频基础类型、图草稿、渲染计划、软件时钟、节点接口、控制队列、帧环和重采样。 |
| `source/net/` | 网络节点、收发会话、编解码和音频包协议。 |
| `source/plugins/` | Convert、Matrix、Mixer、Delay、UserDSP、Player 和图侧端点。 |
| `source/backend/` | 设备枚举与热插拔监听、ALSA、WASAPI、WAV、Null、PCM 推拉及回调后端。 |
| `source/diag/` | 图快照、诊断协议、TCP 控制客户端与自动重连。 |
| `tools/ae-ctl/` | 查看运行中的引擎，编辑路由，提交执行计划，导出 JSON 快照或 SVG 音频图。 |
| `tests/` | 自动化测试、实机测试和测试素材。 |

### 一次修改如何生效

1. `AudioCenter` 直接持有命令队列和各服务。宿主和插件共用同一条控制线程。`GraphService` 统一注册端点。普通绑定由该服务独占，推拉绑定单独登记，允许在调用期间共享所有权。`push()` 和 `pull()` 在调用线程取得绑定，释放表锁后传输音频。
2. `GraphService` 持有可编辑的 [Graph](source/core/graph.h) 和独立的 [Engine](source/core/audio_engine.h)。节点、连线和暂停状态写入草稿。连接时检查端口、格式、输入占用和环路。诊断探针通过同一个提交入口修改图，发布前失败会回滚探针修改。
3. 提交有改动的草稿时，控制线程调用 [compile()](source/core/graph_compiler.cpp)。编译器从未暂停的终点反向遍历依赖，共享上游只排入一次，暂停或不可达的节点不进入计划。编译器按引擎创建时确定的固定周期准备节点、分配缓冲区并生成 [RenderPlan](source/core/render_plan.h)。编译失败时原计划继续运行。无改动时复用已发布的计划。
4. `start()` 和运行中的 `commit()` 先按新计划顺序启动需要加入的端点。首次启动或重启时，`Engine::start()` 在时钟线程创建成功后、首个块执行前安装计划。运行中由 `Engine::submit()` 在块边界切换计划。发布成功后，按旧计划逆序停止退出的端点，解绑待删除端点，最后按节点 ID 顺序发送启动通知。端点启动或时钟创建失败时，逆序停止本轮尝试启动的端点，保留原计划和草稿供重试。回滚无法撤销启动期间已经发生的 I/O 或用户回调。
5. 时钟线程按计划中的步骤调用 `Node::process()`，无需访问草稿。计划持有节点实例和音频缓冲区。跨计划保留的节点延续处理状态，退出又重新进入的节点会重置。增益和端口静音通过共享运行状态更新，无需重新编译。后端和网络会话通过缓冲与图交接数据。

停机时按当前计划的逆序停止端点。暂停、未接入计划的端点不会收到重复的停止请求。销毁宿主时先关闭诊断服务，让正在等待控制队列的请求结束。控制线程处理完已接受的命令后，停止设备监听和网络工作线程，再销毁图。此时绑定仍可访问设备、网络和播放器服务，完成解绑后再释放这些服务。

## 工具

### 诊断和控制服务

`ae_create(diag_ip, diag_port, period_ms, out)` 在指定 IPv4 地址监听 TCP。传入 `NULL` 或空串时绑定 `127.0.0.1`，传入 `0.0.0.0` 时监听所有 IPv4 网卡。端口传 0 时由系统分配，用 `ae_diag_port(audio)` 查询实际端口。绑定或监听失败时，`ae_create()` 返回 `AE_IOFAILED`，输出指针保持不变。创建成功的实例始终有非零诊断端口。

**控制协议使用明文且没有身份验证。** 跨机部署时请绑定受控内网地址，用防火墙限制来源。能连接该端口的客户端可以改线、暂停节点、提交执行计划、修改音量、静音状态和网络音频发送目标，也可以控制宿主可读取的 WAV 文件播放。

### 按名称控制

UserDSP 必须在创建时命名。其他节点默认为匿名，可用 `ae_set_name(audio, node, name)` 命名，传入 NULL 或空字符串可清除。名称在同一宿主内唯一，区分大小写，最多 4091 个 UTF-8 字节，不接受控制字符和双向嵌入、覆盖或隔离控制符。改名无需提交，用 `ae_find_node(audio, name, &node)` 可立即查找。

控制程序只需包含 `aereborn_ctl.h`。以下示例假设本机服务监听 17900，且已把一个矩阵节点命名为 `master`。

```c
#include <aereborn_ctl.h>

ae_status adjust(void)
{
    ae_ctl *ctl = NULL;
    ae_status rc = ae_ctl_open(NULL, 17900, &ctl);
    if (rc == AE_OK) rc = ae_ctl_set_gain(ctl, "master", 0.5f);
    ae_ctl_destroy(ctl);
    return rc;
}
```

`ae_ctl_open(ip, port, out)` 和 `ae_ctl_connect(ctl, ip, port)` 接受单播 IPv4 地址，`NULL` 或空串默认连接 `127.0.0.1`。目标为 `0.0.0.0`、组播、广播、非法地址或端口为零时返回 `AE_EPARAM`，不会启动重连。

需要持续控制时，保留客户端直到应用退出。每次请求在服务端查找当前名称并执行命令，端口从 0 开始编号。

- `ae_ctl_open` 首次连接失败时释放客户端。需要在首次失败后继续重试时，用 `ae_ctl_create` 创建客户端，再调用 `ae_ctl_connect`。连接成功后断线或分步连接失败时，客户端在后台按原 IP 和端口自动重连，退避间隔从 200 毫秒逐步增加至 2 秒。调用 `ae_ctl_disconnect()` 或销毁客户端即可停止重连。
- 双方均启用 TCP 保活，连接可以长期空闲。连接和单次请求的超时均为 5 秒。重连期间的控制调用返回 `AE_IOFAILED`，客户端不会缓存或重放命令。主动断开后调用返回 `AE_ESTATE`。
- 每次调用都按当前名称匹配。节点删除或改名后，旧名称返回 `AE_ENODE`。同名节点重建后，下一次调用会控制新节点。宿主重启时应为相同用途的节点恢复原名。

### 临时查看和导出

假设本机诊断端口是 `12345`，运行 `./build/bin/ae-ctl 127.0.0.1:12345` 进入交互界面。下面的命令依次查看状态、列出节点、保存快照和导出音频图。

```text
ae:12345> status
ae:12345> nodes
ae:12345> dump graph.json
ae:12345> dump graph.svg
ae:12345> quit
```

单独输入 `dump` 会在终端打印原始 JSON。指定文件时，`.svg` 后缀（不区分大小写）会让 `ae-ctl` 自动布局并保存 SVG，其他后缀或无后缀均保存原始 JSON。每次 `dump` 都向服务请求一次新快照。文件保存在运行 `ae-ctl` 的机器上，含空格的路径可用引号包围。

也可用单次命令直接导出图片。

```sh
./build/bin/ae-ctl 127.0.0.1:12345 -c "dump graph.svg"
```

SVG 从左向右排列音频图，未进入执行计划的节点单独放在下方。卡片的 `#编号` 对应节点 ID，例如 `#3 Matrix` 可用 `node 3` 查看详情。有名称的卡片带有 `data-name` 属性。线路宽度反映声道数，图例只列出当前图使用的样式。`Empty` 表示端口没有连接，`Off-plan` 表示有连接但未进入当前执行计划。图底部标注生成该图的 AEReborn 工具版本和 UTC 导出时间。

Matrix 卡片的 `Map` 按输出声道顺序列出来源。声道从 1 开始编号，`–` 表示补零，`Mix` 表示加权或混合。例如 `Map [–, –, 5, 6]` 表示前两路输出静音，第 3、4 路取自输入第 5、6 路。超过 8 路时分行标注输出范围，单位矩阵省略这行。悬停在卡片上或执行 `n @bypass` 可查看逐路公式。节点整体增益单独显示。

JSON 中的 `weights` 与 `ae_map.weights` 使用相同的行优先顺序，每个输出声道占一行，行内按输入声道排列。旧版服务未提供此字段时，工具只显示原有规格和增益。

### 查看已发布的渲染计划

```sh
./build/bin/ae-ctl 127.0.0.1:12345 -c plan
```

`plan` 按执行顺序列出每个节点的输入、输出缓冲区和未参与执行的节点。编号从 B1 开始，按端口顺序显示。`S` 表示共享静音缓冲区，用于未接入有效来源的输入。编译器在最后一个消费者读完后，才将对应的存储分给后续步骤。同一步的输出不会覆盖自己的输入。运行时静音和活动标志仍按逻辑端口独立维护。

诊断 JSON 快照已升级到 v2。请同步更新 `ae-ctl`，自定义工具应按 `render_plan.steps` 数组中的 `node` 顺序读取执行计划，旧字段 `plan_order` 已删除。首次发布前快照不含 `render_plan`。即使草稿有待提交修改，步骤表仍来自已发布的计划。JSON 快照的 `render_plan` 中，`compile_ns` 是编译耗时，不含等待块边界的时间。`buffers` 是可复用的音频缓冲区数量。`audio_bytes` 包含 `silence_bytes` 所示的共享静音区，不含节点私有内存和计划元数据。`steps` 中的缓冲区编号 0 表示静音。

### 内存诊断日志

库自身不向控制台打印运行日志。宿主通过 `ae_diag_port(audio)` 获取端口，通过 `ae_status` 处理同步调用失败。每个实例保留最近 256 条事件，实例销毁后日志随之释放。系统音频驱动可能自行输出错误。

| ae-ctl 命令 | 用途 |
| --- | --- |
| `log` 或 `lg 100` | 默认显示最近 50 条，也可指定数量 |
| `log err` | 查看警告和错误。可用 `log err 10` 限制数量 |
| `log #2` | 查看节点 2 的记录。`node 2` 也会附上最近 5 条 |
| `log device` | 按模块筛选，支持 graph、device、net、player、wav、diag |
| `log follow [err\|#id\|module]` | 每 500 毫秒增量流式输出（支持过滤），按 q 或 Ctrl+C 退出 |
| `log clear` | 清空该实例的记录和计数，保留递增序号 |
| `log save graph.log.json` | 将当前保留的全部日志保存为 JSON，不受终端默认显示 50 条的限制 |

快照中的 `engine.journal_seq` 是最后写入的序号，`journal_errors` 是仍保留的错误数。诊断协议的 `REQ_EXEC` 支持 `log [since_seq]` 和 `log-clear`。查询只返回序号大于游标的记录，下一次使用 `next_seq - 1` 作为游标。`dropped` 表示上次清空以来因容量不足而覆盖的条数。

### ae-ctl

用 `cmake --build build --config Release --target ae-ctl` 构建。启动时必须提供 `IPv4:端口`，端口范围为 1–65535。本机示例为 `ae-ctl 127.0.0.1:12345`，单次执行命令可用 `ae-ctl 127.0.0.1:12345 -c "dump graph.json"`（`-c` 也可写成 `--cmd`）。切换目标时同样要写全地址，例如 `connect 192.168.1.10:17900`。输入 `help` 查看命令和简写，或直接运行 `ae-ctl -h` / `ae-ctl --help`，无需提供地址。交互终端下支持命令历史（上下键）、行内光标编辑与 `Tab` 补全，命令名不区分大小写，节点编号支持可选 `#` 前缀（如 `node #6`）。

`status` 显示引擎耗时、告警、设备与已挂载探针概况。`DIRTY` 表示草稿有待提交的修改。`IN-PLAN` 表示节点在当前执行计划中，设备是否在线需看后端状态。队列为 `-` 表示没有可用读数，`0%` 表示队列为空或占用率四舍五入为零。

用 `find master` 查询 ID。`node`、`watch node`、`gain`、`imute`、`omute`、`play`、`stop` 和 `meter` 支持 `@名称`。名称中有空格或冒号时用双引号包住名称，端口写在引号外。纯数字名称也要加 `@`，例如 `node @123`。

```text
find "main mix"
node @master
gain @master -6dB
imute @"main mix":1 on
```

在交互界面中，`play` 和 `stop` 的文件路径含空格时用双引号包住。反斜杠按原样传递，例如 `play @player "C:\Audio Files\demo.wav"`，停止该文件用 `stop @player "C:\Audio Files\demo.wav"`。

从 `status` 的 `Alerts` 找到节点编号后，输入 `node <id>` 查看路由和具体读数。例如，`#6 Playback` 的设备报错可用 `node 6` 查看实际设备、配置名称和驱动错误。`nodes [filter]` 列出节点，支持按类型名（或前缀）、`net`、`in-plan`、`off-plan`、`paused` 和 `alerts` 过滤；`backends` 列出后端，`graph` 查看执行顺序与路由，`watch [ms] <cmd>`（简写 `w`）按间隔持续刷新只读视图（按 `Space` 暂停/继续，`q` 或 `Ctrl-C` 停止；Rich 交互终端下使用备用屏幕、同步输出与行级差分避免闪烁）。

`net` 列出网络告警、收发节点和活跃来源。`#11[2]` 对应 `node 11` 的来源 `[2]`，告警也沿用这个序号。`ip` 是会话地址，`gw` 仅在网关地址与其不同时显示。`buf` 表示当前/目标缓冲时长，`jit` 按 P50/P99 显示抖动。用 `node <id>` 查看全部来源、缓冲明细（`jb`/`po`）和 `wsola(exp/cmp)` 实际伸缩次数。

音量、静音和播放控制立即生效，无需提交草稿。`gain <id> <value>` 设置 `Matrix` 的线性增益，也支持 `dB` 后缀。`imute <id>[:port] on|off` 和 `omute <id>[:port] on|off` 分别控制输入和输出端口静音，省略端口时默认为 0。对 `NetRx` 使用 `omute` 时，端口 0 控制普通音频，端口 1 控制高优先级音频。

**改线和暂停节点**需要在同一个交互会话中操作。用 `link <输出> <输入>` 接到空闲输入，用 `unlink <输入>` 断开指定输入，用 `pause <节点> on|off` 暂停或恢复节点。端口默认取 0。下面把节点 10 的输入 2 换接到节点 8 的输出 0。

```text
unlink 10:2
link 8 10:2
diff
commit
```

提示符中的 `*` 表示本地有待提交的修改。`diff` 查看变更，`discard` 放弃全部暂存修改。`graph` 和 `dump` 仍读取宿主快照。只有显式 `unlink` 的输入会断开，其他连接保持原样。提交成功后整批变更在音频块边界一起生效。若宿主有未提交的草稿或计划版本已变，服务端会拒绝提交。详见[改线和提交](docs/ae-ctl-routing.md)。

手动添加的 `meter` 探针会在断开后继续测量，可用 `meters`（简写 `ms`）汇总查看全部探针的电平条与读数，或用 `node <id>` 查看电平与异常详情。用 `unmeter <id>` 移除指定探针，或用 `unmeter all` 移除该宿主的全部诊断探针。

默认使用 ASCII 界面。加上 `-r`/`--rich` 可启用 ANSI 高亮、UTF-8 分隔线、进度条以及中文等可打印 UTF-8 文本显示。Rich 模式下可用 `clear`（简写 `cls`）清屏，交互终端下会自动适配当前窗口宽度。所有模式下，`dump` 的 JSON 输出均保留原始字节。

在交互界面输入 `devices`（简写 `dev`），可直接列出本机的 ALSA 硬件 PCM 或 WASAPI 活动端点，断开连接后仍可使用。按 `DIRECTION` 列选中所需设备后，将 `SELECTOR` 列的值填入 `ae_dev_config.name`。应用也可以直接调用 `ae_enumerate_devices()` 获取这份列表。

Visual Studio 等多配置生成器将程序写入配置子目录，例如 `build/bin/Release/ae-ctl.exe`。

## 音频图与运行约定

网络接收的数据流、播放状态机和调速参数见[网络音频接收与自适应缓冲](docs/network-receive.md)。

- **节点与端口**。用 `ae_node` 标识节点，端口下标从零开始。`ae_connect(audio, source, ae_port(mix, 1))` 将第一个输出接到第二个混音输入，`ae_disconnect(audio, ae_port(mix, 1))` 断开该输入。每个输入只接一条线，缺少输入时补静音。连接双方的采样率、声道数和格式必须一致。公开 DSP 节点使用 F32P。`Convert` 转换采样率，`Matrix` 应用声道映射和增益，`Mixer` 对多路输入求和。
- **草稿与提交**。图编辑写入草稿，`ae_commit()` 校验并发布执行计划。`ae_start()` 提交待处理的草稿并启动图。运行中的计划在音频块边界切换，准备失败时保留当前计划。公开控制接口串行派发到控制线程，可以阻塞。建图和启动错误通过返回值 `ae_status` 查询，销毁前应结束对实例的外部调用。
- **时钟与缓冲**。每个引擎由一条软件时钟线程推进，支持 5、10 和 20 ms 周期，默认 10 ms。支持 8、11.025、16、22.05、24、32、44.1 和 48 kHz 采样率。端口按累计帧位置计算每块帧数，例如 44.1 kHz 在 5 ms 周期交替处理 221 和 220 帧。渲染侧使用预分配缓冲，硬件和文件 I/O 通过有界队列交接，异步硬件后端按队列水位补偿设备时钟漂移。
- **PCM 端点**。硬件、WAV、回调和推拉端点在图侧使用 F32P，并在后端交接 PCM。回调和推拉接口接收交错小端 PCM，推拉返回实际传输帧数。硬件、推拉和播放器的缓冲由引擎周期推导。应用 PCM 回调在端点工作线程执行，批次用精确帧数指定。传入零时使用对应采样率下最大的引擎块帧数，例如 44.1 kHz 和 5 ms 对应 221 帧。
- **网络音频**。发送端 `ae_create_onet()` 传入 `AE_PCM` 时发送 PCM。传入 `AE_OPUS` 可发送 8、16、24 或 48 kHz 的单声道或双声道音频。引擎支持的其他采样率可在发送节点前用 `ae_create_convert()` 转为 Opus 支持的采样率。发送端的 UDP 负载上限为 1400 字节（含音频协议头）。接收端按包头识别编码，可同时接收 PCM 和 Opus，每个包最多承载 20 ms 音频。
- **设备与恢复**。设备标志通过 `ae_dev_config.flags` 设置，ALSA 默认使用 MMAP，需要 RW 时设置 `AE_MEMCPY`。裸 ALSA 卡名对应 `DEV=0`，其他子设备可写完整 PCM 名。ALSA 硬件采样格式可通过 `ae_dev_config.format` 指定；默认 `F32P`（C 接口传 `0`）时按 `S16LE → S24LE → S24_3LE → S32LE → F32LE` 的顺序自动协商，优先选择低位深格式，指定具体交错 PCM 格式时仅按该格式打开（WASAPI 始终使用共享模式混音格式并忽略该字段）。Linux 按引擎周期请求硬件 I/O。固定 USB 设备、创建时无法确认总线的固定设备、ALSA 默认设备、`AE_HOTPLUG` 槽位和 Windows 硬件端点的请求周期下限为 10 ms。ALSA 的 USB 缓冲以至少 4 个周期、约 20 ms 为协商目标，并接受设备支持的较小缓冲。硬件队列以图块帧数、I/O 批次帧数和相位滑过所需帧数中的最大值为底线，再加 Linux 2 ms 或 Windows 4 ms 的调度余量。采集达到该目标后开始读队列，播放还会为首批设备读取预留额外帧。可通过 `ae_map` 配置主映射和备用映射，两者的硬件声道数须不同。`channels` 默认为 `0`，此时图侧声道数由 `primary_map` 推导，未设置 `primary_map` 时使用双声道。设备状态回调由控制线程执行。`AE_RECOVERSOFT` 可在设备或 I/O 失败后重连，`AE_RECOVERHARD` 还处理超时和定期重开。`AE_HOTPLUG` 使用空设备名创建按方向匹配的 USB 槽位，与固定恢复模式互斥。设备离线时保留图连接，受影响的分支补静音或丢弃输出。
- **WAV 播放与录制**。一个图宿主可创建多个独立 Player，调用 `ae_play(audio, player, path, 0, false, 1.0f)` 选定节点并按需传入本次播放的非负增益。单声道 WAV 会复制到播放器的各声道。读盘以约 10 ms 音频为一批，缓冲达到补帧水位后开播，短音频可在读完后直接播放。普通和高优音轨分别从 `player`、`ae_port(player, 1)` 输出。配置了高优输入的 Mixer 会在一块内压低普通输入，在高优消失后恢复。`ae_stop_play(audio, player, NULL)` 停止该节点的全部音轨。单文件 WAV 输出在创建时覆盖已有目标文件，编号分卷会跳过已有文件。
- **诊断**。在 `ae-ctl` 中用 `dump` 获取版本化快照，用 `meter` 在运行中的输出端口挂载电平探针。快照包括草稿节点、端口、连接、后端状态和已提交的 `render_plan.steps`。`in_plan` 标记节点实例或连接是否属于当前计划。队列水位是估计值，`underrun` 和 `overflow` 分别计入采集缺帧和播放丢帧。

## 内部 C++ 编码约束

以下规则适用于内部实现。C 接口层捕获异常并转换为状态码。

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
- 端点沿用 `idev`、`odev` 等方向缩写。少量可选参数直接给默认值，例如 `play(audio, player, path)`。只在多个字段需要共同表达一项配置时定义公开结构体。
- C 接口使用不透明句柄。内部的 `AudioCenter` 与 `ControlClient` 直接管理各自的状态，设备和 PCM 回调沿用 C 接口签名。
- 应用通过 `aereborn::aereborn` 链接动态库，目标只公开 `include/`。示例和公共接口测试只使用公开的 C 接口。
- 每项规格保留一个定义来源。`source/core/audio_primitives.h` 提供内部校验和位宽计算，样本位深与存储字节数从 `SampleFormat` 推导。端口声明采样率、声道数和格式，Engine 持有推进周期。
- 节点操作接收端口下标为零的 `NodeId`。连接保留两端的端口下标，遍历图时用 `base()` 取得节点句柄。
- 函数名和参数顺序应体现数据方向。公开接口集中表达调用方需要配置、传递或查询的内容，底层辅助函数和临时状态留在所属实现内。用普通函数和直接的成员状态复用共同逻辑。模板用于有编译期差异的场景，例如固定端口数。采样率和处理周期作为运行时规格传递。
- 在类及其公开接口的声明处使用 `///` 格式的 Doxygen 注释。用 `@brief` 说明职责，按需用 `@param`、`@return`、`@pre` 和 `@note` 记录参数、结果和调用约定。借用缓冲或跨线程调用时，注明所有权、有效期和线程约束。

### 错误处理与资源管理

- 内部服务通过 `aereborn::Error` 报告操作失败。C 接口在统一的异常处理入口返回对应的 `ae_status`，其他异常返回 `AE_FAILED`。`ae_play()` 返回 `AE_OK` 表示请求已接受，后续读盘失败写入实例的诊断日志。
- 后端驱动用 `RetCode` 或 `Result<T>` 报告状态，确认成功后再读 `value()`。绑定和启动的控制边界用 `throw_if_error()` 或 `value_or_throw()` 转换错误，工作线程通过 `last_error()` 报告终止原因。`on_open()` 在控制侧运行，资源准备异常可向上抛出。
- 工作线程 I/O 钩子、实时渲染、DSP、后端停止和解绑使用 `noexcept`。I/O 返回设备错误，DSP 和队列返回处理结果，内部前置条件用断言检查。`push()` 和 `pull()` 同样使用 `noexcept`，返回实际传输的帧数，无法传输时返回零。设备通知和诊断保留异步状态码，回调必须正常返回。公开停机和析构使用 `noexcept`，停机的同步派发无需堆分配。
- 在建立约束的入口校验数据，例如连接时检查完整端口规格与输入占用，Matrix 构造时检查矩阵尺寸，绑定时检查设备缓冲长度和占用状态。资源准备成功后再发布可用状态。失败时通过资源所有权和作用域清理回滚，保留调用方可以重试的状态。

### 音频处理

- 时钟每次推进一个固定的引擎周期，节点按端口规格写满当期输出块。每个输入只接一个来源，连接只读借用上游输出。Mixer 完成多路混音，Matrix 的行对应输出声道，列对应输入声道。
- 普通 DSP 使用平面 IEEE float32（F32P），其他模块和 PCM 算法明确声明实际格式。Convert 负责格式和采样率转换，Matrix 负责声道映射和增益。设备节点保持固定的图侧规格，硬件后端在 PCM 边界应用显式声道映射。同采样率的 float32 透传和单位增益的单路复制保留样本位表示。
- 在 `prepare()` 中分配缓冲并准备滤波资源。渲染路径使用已校验的数据，避免堆分配、日志、阻塞 I/O 和锁等待。

## 测试与验证

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release -LE hardware --output-on-failure
```

- 业务接口和分支应有明确的调用需求，测试沿实际入口验证业务契约。改动集中在受影响的接口和实现，沿用周围代码风格，注释优先说明约束和原因。优先复用已有测试，在具体回归缺少覆盖时补充用例。
- 音频测试检查实际帧数、声道数和输出值。路由测试使用测试源，经 Convert、Mixer、Matrix 和测试收端验证显式连接，设备交接使用 Capture / Playback。格式转换用独立的字节参照，混音和重采样用独立的数值参照。各场景独立注册到 CTest，共用准备和断言工具以及路由驱动逻辑。
- CTest 按 `app`、`core`、`dsp`、`bus`、`io`、`public` 和 `regression` 分组。用 `ctest --test-dir build -C Release -L public --output-on-failure` 验证公共接口。检测到 Python 3 时，CTest 也会运行 `ae-ctl` 的集成测试，可用 `ctest --test-dir build -C Release -L svg --output-on-failure` 单独验证 SVG 导出。
- 实机用例带 `hardware` 标签，缺少设备配置时跳过。Linux 用 `AEREBORN_ALSA_CAPTURE_PCM` 或 `AEREBORN_ALSA_PLAYBACK_PCM` 指定 PCM，Windows 用 `AEREBORN_WASAPI_CAPTURE_ID` 或 `AEREBORN_WASAPI_PLAYBACK_ID` 指定端点。USB 插拔测试可将 `AEREBORN_USB_HOTPLUG` 设为 `capture` 或 `playback`，再用 `ctest --test-dir build -C Release -R '^io.usb_hotplug_hardware$' -V` 按提示操作。MSVC 的分配回归测试使用 Release。
