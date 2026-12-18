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
| `AEREBORN_BUILD_RENDER_GRAPH` | `OFF` | 开启后通过 Node.js 打包独立的 `render_graph` 可执行文件 |
| `AEREBORN_ENABLE_OPUS` | `ON` | 将 Opus 静态编入库。关闭后网络只支持 PCM |
| `BUILD_TESTING` | `OFF` | 构建测试并启用 CTest |

只构建库时使用 `-DAEREBORN_BUILD_CLI=OFF`。项目仅支持 Linux 和 Windows。Linux 部署环境需提供 `libasound` 和 `libudev` 运行库（无需 `-dev` 开发包）。Asio 以头文件方式使用，应用无需额外链接这些依赖。

## 外部应用接入

### 方式一：直接使用编译好的动态库和 C 头文件

把 `include/aereborn.h`、`include/aereborn_ctl.h` 与构建产物 `libaereborn.so`（或 Windows 下的 `aereborn.dll` 及导入库）拷贝给调用方即可。`examples/` 本身就是一个将 AEReborn 作为外部库引入的独立工程：

```sh
cmake -S examples -B build/examples -DAEREBORN_LIB_DIR="$PWD/build/release/bin"
cmake --build build/examples
```

也可以直接用编译器链接：

```sh
cc -std=c11 examples/board_audio/board_audio_service.c -Iinclude -Lbuild/release/bin -laereborn -lpthread -o build/board_audio_service
LD_LIBRARY_PATH="$PWD/build/release/bin" ./build/board_audio_service 192.168.1.10
```

Windows 应用链接对应编译器的导入库，并把 `aereborn.dll` 放到可执行文件旁或系统可搜索的目录。

### 方式二：作为 CMake 子项目接入源码

作为子项目引入时默认关闭 `ae-ctl` 和 `render_graph`，可按需选择静态库或动态库：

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
| 混音 | `ae_create_mixer(audio, 0, 0, 0, &mix)` 默认有 8 路输入。用 `ae_connect(audio, source, ae_port_auto(mix))` 接入首个空闲端口。 |
| 更新路由 | `ae_start()` 自动提交草稿。运行中改动路由后调用 `ae_commit()`。 |
| 结束使用 | 需要保留图以便重启时调用 `ae_stop(audio)`。彻底退出时先结束外部调用，再用 `ae_destroy(audio)` 一次性停止并释放宿主。 |

混音器、增益、转换器、NLMS、播放器和网络节点的采样率和声道数传零时使用 48000 Hz 和双声道。NLMS 的滤波器长度传零时，每个声道默认使用 64 个抽头。图端口使用 F32P。

建图和控制返回 `ae_status`，成功为 `AE_OK`，仅成功时写入输出参数。引擎和控制客户端都用 `ae_strerror(rc)` 查询错误说明。自动选择输入时，端口全满返回 `AE_INPUTBUSY`，没有输入返回 `AE_EPORT`。`ae_port` 仅用于显式下标，传入 65534 或更大的值会得到无效端口。

Windows 下链接预编译的静态 `aereborn.lib` 时，为示例工程添加 `-DAEREBORN_STATIC=ON`，使 C 头文件关闭 DLL 导入声明。

独立示例工程位于 `examples/`，包含 C11 的[对讲发送](examples/intercom_sender.c)和[对讲接收](examples/intercom_receiver.c)，以及 Linux 下的 C [板卡服务](examples/board_audio/board_audio_service.c)。可使用预编译动态库或源码子项目两种方式构建：

```sh
# 方式一：链接已编译好的动态库
cmake -S examples -B build/examples -DAEREBORN_LIB_DIR="$PWD/build/release/bin"
cmake --build build/examples

# 方式二：作为源码子项目静态链接
cmake -S examples -B build/examples-static -DAEREBORN_SOURCE_DIR="$PWD" -DAEREBORN_BUILD_SHARED=OFF
cmake --build build/examples-static
```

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

[板卡服务](examples/board_audio/board_audio_service.c) 同时打开 `hw:APE,0` 和 `hw:FSCBT1104QI,0` 的采集和播放端点，使用 48 kHz 双声道音频图和 10 ms 处理周期。ALSA 后端协商硬件采样格式。

- 发送时，APE 采集双声道，FSCBT1104QI 采集单声道并复制到左右声道。两路相加后乘以 0.5，送到 PCM 发送节点 `tx`（发送令牌 66）。启动时目标列表为空。
- 接收时，`rx` 在 UDP 19000 接收令牌为 88 的音频。播放混音器 `playback` 的输入 0 接 `rx[0]`，输入 1 接本地 `player[0]`，经 `playback_gain` 矩阵（初始增益 1.0）后送到两张声卡，高优先级端口未接入。本地 WAV 不送入网络发送节点。

在 Linux 环境中先构建 `libaereborn.so`，再独立构建 `examples/`。以下假设本板 IPv4 地址为 `192.168.1.10`，对端运行同样的服务，地址为 `192.168.1.20`。

```sh
cmake -S examples -B build/examples -DAEREBORN_LIB_DIR="$PWD/build/release/bin"
cmake --build build/examples --target board_audio_service
./build/examples/board_audio_service 192.168.1.10
```

服务启动时播放器空闲。板卡服务将控制端口绑定到启动时指定的 IPv4 地址。控制进程通过 `ae_ctl_open("192.168.1.10", 17900, &ctl)` 连接后，可复用上面的 `dest`，调用 `ae_ctl_add_net_destination(ctl, "tx", dest)` 添加发送目标，调用 `ae_ctl_play(ctl, "player", "/audio/prompt.wav", 0, false, 1.0f)` 播放一次，调用 `ae_ctl_stop_play(ctl, "player", NULL)` 停止全部播放。SDK 只下发指令和路径，WAV 文件需已在板卡上。

服务支持 Ctrl+C 和 SIGTERM 停止。声卡离线时会自动重试，可用 `./build/bin/ae-ctl 192.168.1.10:17900 -c backends` 检查四个端点的实际状态。重启服务后需要重新下发目标。

### 板卡示例 SDK（`examples/board_audio/`）

[板卡用户 SDK](examples/board_audio/board_audio_sdk.h) 是基于 `aereborn.h` 与 `aereborn_ctl.h` 封装的独立 C11 库，支持在同机或局域网内连接 `board_audio_service`。SDK 预定义了网络令牌、默认 TCP 控制端口（17900）和音频端口（19000），内部自动建立本地网络收发节点，对外提供：

- `ba_create` / `ba_destroy` / `ba_connected`：传 `NULL` 或零初始化配置即可使用默认值（48 kHz 双声道 S16LE），按需设置 `on_capture` 回调及自定义采样率/声道/格式。
- `ba_start_capture` / `ba_stop_capture`：控制后台服务将采集音频推流到 SDK 接收端并经 `on_capture` 回调交付；销毁时自动取消订阅。
- `ba_push`：将本地 PCM 推入 SDK 发送节点，发送到后台服务的 `rx` 播放。
- `ba_play_file` / `ba_stop_file`：控制后台 `player` 播放/停止板卡上的 WAV 文件。
- `ba_set_mute`：控制 `APE` / `FSC` 两张声卡对应输入输出端点的静音（`ba_endpoint`）。
- `ba_set_capture_gain` / `ba_set_playback_gain`：控制采集（`tx_gain`）和播放（`playback_gain`）总增益。

```sh
cmake -S examples -B build/examples -DAEREBORN_LIB_DIR="$PWD/build/release/bin"
cmake --build build/examples
./build/examples/board_audio_demo 192.168.1.10 192.168.1.20
```

示例中第一个地址是板卡的 `service_ip`，第二个是客户端接收采集流的 `local_ip`，最后可追加板卡上的 WAV 路径。省略两个地址时均使用 `127.0.0.1`，适用于以回环地址启动的服务。`ba_config.control_port` 和 `service_udp_port` 为零时分别使用 17900 和 19000。

## 项目结构

| 路径 | 内容 |
| --- | --- |
| `include/` | 仅包含音频服务与控制客户端的两个公共 C 头文件。 |
| `examples/board_audio/` | 面向板卡业务进程的独立 C11 封装 SDK 与示例。 |
| `cmake/` | 第三方依赖声明（Asio、Opus、nlohmann/json）。 |
| `source/app/` | C 接口、宿主生命周期、图、设备、网络、播放器和诊断服务。 |
| `source/core/` | 音频基础类型、图草稿、渲染计划、软件时钟、节点接口、控制队列、帧环和重采样。 |
| `source/net/` | 网络节点、收发会话、编解码和音频包协议。 |
| `source/plugins/` | Convert、Matrix、Mixer、Player 和图侧端点。 |
| `source/backend/` | 设备枚举与热插拔监听、ALSA、WASAPI、WAV、Null、PCM 推拉及回调后端。 |
| `source/diag/` | 图快照、诊断协议、TCP 控制客户端与自动重连。 |
| `tools/ae-ctl/` | 查看运行中引擎的命令行工具。 |
| `tools/render_graph/` | 将 JSON 快照渲染为 SVG 的工具及其布局测试。 |
| `examples/`、`tests/` | 示例、自动化测试、实机测试和测试素材。 |

### 一次修改如何生效

1. `AudioCenter` 直接持有命令队列和各服务。宿主和插件共用同一条控制线程。`GraphService` 统一注册端点。普通绑定由图独占，推拉绑定单独登记，允许在调用期间共享所有权。`push()` 和 `pull()` 在调用线程取得绑定，释放表锁后传输音频。
2. `DraftGraph` 保存节点、连线和暂停状态。`Engine` 从草稿生成渲染计划并准备所需资源。准备失败时保留原计划。诊断探针通过同一个提交入口修改图，提交前失败会回滚探针修改。
3. `start()` 和运行中的 `commit()` 共用端点切换流程。运行中先按新计划顺序启动新增绑定，启动抛出异常时只逆序停止本轮尝试启动的绑定，旧计划继续运行，草稿可重试。成功后在块边界发布，再按旧计划逆序停止退出的绑定，最后按节点 ID 顺序发送启动通知。`remove()` 仍立即解绑，不参与提交回滚。回滚只恢复绑定的运行状态，无法撤销新端点启动期间已经发生的 I/O 或用户回调。
4. 时钟线程按计划处理音频块。后端和网络会话通过缓冲与图交接数据。`ae-ctl` 按需请求快照或操作电平探针，`render_graph` 离线读取 JSON 并生成 SVG。

销毁宿主时先关闭诊断服务，让正在等待控制队列的请求结束。控制线程处理完已接受的命令后，停止设备监听和网络工作线程，再销毁图。此时绑定仍可访问设备、网络和播放器服务，完成解绑后再释放这些服务。

## 工具

### 诊断和控制服务

`ae_create(diag_ip, diag_port, period_ms, out)` 在指定 IPv4 地址监听 TCP。传入 `NULL` 或空串时绑定 `127.0.0.1`，传入 `0.0.0.0` 时监听所有 IPv4 网卡。端口传 0 时由系统分配，用 `ae_diag_port(audio)` 查询实际端口。绑定或监听失败时，`ae_create()` 返回 `AE_IOFAILED`，输出指针保持不变。创建成功的实例始终有非零诊断端口。

**控制协议使用明文且没有身份验证。** 跨机部署时请绑定受控内网地址，用防火墙限制来源。能连接该端口的客户端可以修改音量、静音状态和网络音频发送目标，也可以控制宿主可读取的 WAV 文件播放。

### 按名称控制

节点默认为匿名。服务使用 `ae_set_name(audio, node, name)` 设置名称，传入 NULL 或空字符串可清除。名称在同一宿主内唯一，区分大小写，最多 4091 个 UTF-8 字节，不接受控制字符和双向嵌入、覆盖或隔离控制符。改名无需提交，用 `ae_find_node(audio, name, &node)` 可立即查找。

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

假设端口是 `12345`，运行 `./build/tools/ae-ctl/ae-ctl 12345` 进入交互界面。下面的命令依次查看状态、列出节点和保存快照。

```text
ae:12345> status
ae:12345> nodes
ae:12345> dump graph.json
ae:12345> quit
```

回到终端后运行 `./build/tools/render_graph/render_graph graph.json`，生成 `graph.svg`。导出后可关闭音频程序，随时重新渲染。在交互界面中单独输入 `dump` 可直接查看原始 JSON。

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
| `dump graph.json --with-log` | 分两次请求保存快照和同目录的 `graph.log.json` |

快照中的 `engine.journal_seq` 是最后写入的序号，`journal_errors` 是仍保留的错误数。诊断协议的 `REQ_EXEC` 支持 `log [since_seq]` 和 `log-clear`。查询只返回序号大于游标的记录，下一次使用 `next_seq - 1` 作为游标。`dropped` 表示上次清空以来因容量不足而覆盖的条数。

### ae-ctl

用 `cmake --build build --config Release --target ae-ctl` 构建。启动时可指定目标地址和端口、显示模式或单次执行命令（`-c`/`--cmd`），例如 `ae-ctl 12345 -c "dump graph.json"`。也可以直接启动 `ae-ctl`，再输入 `connect 192.168.1.10:17900`。启动参数和交互命令均可只传端口，默认连接本机。输入 `help` 或用 `ae-ctl -h` / `--help` 查看命令和简写。交互终端下支持命令历史（上下键）、行内光标编辑与 `Tab` 补全，命令名不区分大小写，节点编号支持可选 `#` 前缀（如 `node #6`）。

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

`net` 只列出网络相关的告警、收发节点和活跃来源。`buf` 表示当前/目标缓冲时长，`jit(p50/p99)` 同时显示中位数和 P99。对接收节点使用 `node <id>` 可查看全部来源、缓冲明细（`jb`/`po`）和 `wsola(exp/cmp)` 实际伸缩次数。

控制命令可在运行中调整节点状态，无需提交草稿。`gain <id> <value>` 设置 `Matrix` 的线性增益，也支持 `dB` 后缀。`imute <id>[:port] on|off` 和 `omute <id>[:port] on|off` 分别控制输入和输出端口静音，省略端口时默认为 0。对 `NetRx` 使用 `omute` 时，端口 0 控制普通音频，端口 1 控制高优先级音频。

手动添加的 `meter` 探针会在断开后继续测量，可用 `meters`（简写 `ms`）汇总查看全部探针的电平条与读数，或用 `node <id>` 查看电平与异常详情。用 `unmeter <id>` 移除指定探针，或用 `unmeter all` 移除该宿主的全部诊断探针。

默认使用 ASCII 界面。加上 `-r`/`--rich` 或 `--color=always` 可启用 ANSI 高亮、UTF-8 分隔线、进度条以及中文等可打印 UTF-8 文本显示，`--color=auto` 会在交互终端自动启用（遵循 `NO_COLOR`）。Rich 模式下可用 `clear`（简写 `cls`）清屏，交互终端下会自动适配当前窗口宽度。所有模式均保留 `dump` 的原始 JSON 字节。

在交互界面输入 `devices`（简写 `dev`），可直接列出本机的 ALSA 硬件 PCM 或 WASAPI 活动端点，无需连接诊断服务。按 `DIRECTION` 列选中所需设备后，将 `SELECTOR` 列的值填入 `ae_dev_config.name`。应用也可以直接调用 `ae_enumerate_devices()` 获取这份列表。

Visual Studio 等多配置生成器将程序写入配置子目录，例如 `build/bin/Release/ae-ctl.exe`。

### render_graph

在 Linux 或 Windows 上使用 Node.js 18+ 和 npm 构建。Windows 打包还需 Windows SDK 中的 `mt.exe`。PowerShell 中可用 `npm.cmd` 执行 npm 命令。

```sh
npm --prefix tools/render_graph ci
cmake -S . -B build -DAEREBORN_BUILD_RENDER_GRAPH=ON
cmake --build build --target render_graph
./build/bin/render_graph tools/render_graph/fixtures/sankey_reference.json build/reference.svg
```

已有旧版 `build/` 时也需要先执行配置命令，更新其中的 `render_graph` 目标。构建结束会打印产物的完整路径。程序位于构建目录的 `bin/` 下，Windows 文件名为 `render_graph.exe`。

也可直接运行 `npm --prefix tools/render_graph run build:exe`，产物写入 `build/tools/render_graph/`。打包时会下载并校验 QuickJS-ng 0.18.0，缓存保存在构建目录的 `quickjs-ng-0.18.0/` 下。使用本地 QuickJS-ng 时，在 npm 打包命令后追加 `-- /absolute/path/to/qjs`，并把 `LICENSE` 和 `LICENSE.mimalloc` 放在 qjs 同一目录。

打包后的程序内置运行时，可在对应系统和架构上直接执行。省略目标路径时，程序在 JSON 同目录生成同名 SVG。支持 `--help` 和 `--licenses`。也可直接用 `node tools/render_graph/render_graph.js INPUT.json [OUTPUT.svg]` 渲染交互命令 `dump` 保存的快照。卡片标题同时显示名称和编号。SVG 中有名称的卡片带有 `data-name` 属性。快照的可选 `positions` 也支持用 `"@master": [30, 40]` 指定卡片位置，同一张卡片优先采用编号对应的位置。名称取自快照顶层的 `name` 字段，重名时请用编号定位。图中每张卡片的 `#编号` 对应 `ae-ctl` 的节点 ID。例如看到 `#3 Matrix` 时，可输入 `node 3` 查看详情。线路宽度反映声道数，图例只列出当前图使用的样式。`Empty` 表示端口没有连接，`Off-plan` 表示有连接但未进入当前执行计划。

两个工具共用 [混合场景快照](tests/data/mixed_snapshot.json) 做回归测试。

## 音频图与运行约定

网络接收的数据流、播放状态机和调速参数见[网络音频接收与自适应缓冲](docs/network-receive.md)。

- **节点与端口**。用 `ae_node` 标识节点，端口下标从零开始。`ae_connect(audio, source, ae_port(mix, 1))` 将第一个输出接到第二个混音输入，`ae_disconnect(audio, ae_port(mix, 1))` 断开该输入。每个输入只接一条线，缺少输入时补静音。连接双方的采样率、声道数和格式必须一致。公开 DSP 节点使用 F32P。`Convert` 转换采样率，`Matrix` 应用声道映射和增益，`Mixer` 对多路输入求和。
- **草稿与提交**。图编辑写入草稿，`ae_commit()` 校验并发布执行计划。`ae_start()` 提交待处理的草稿并启动图。运行中的计划在音频块边界切换，准备失败时保留当前计划。公开控制接口串行派发到控制线程，可以阻塞。建图和启动错误通过返回值 `ae_status` 查询，销毁前应结束对实例的外部调用。
- **时钟与缓冲**。每个引擎由一条软件时钟线程推进，支持 5、10 和 20 ms 周期，默认 10 ms。支持 8、11.025、16、22.05、24、32、44.1 和 48 kHz 采样率。端口按累计帧位置计算每块帧数，例如 44.1 kHz 在 5 ms 周期交替处理 221 和 220 帧。渲染侧使用预分配缓冲，硬件和文件 I/O 通过有界队列交接，异步硬件后端按队列水位补偿设备时钟漂移。
- **PCM 端点**。硬件、WAV、回调和推拉端点在图侧使用 F32P，并在后端交接 PCM。回调和推拉接口接收交错小端 PCM，推拉返回实际传输帧数。硬件、推拉和播放器的缓冲由引擎周期推导。应用 PCM 回调在端点工作线程执行，批次用精确帧数指定。传入零时使用对应采样率下最大的引擎块帧数，例如 44.1 kHz 和 5 ms 对应 221 帧。
- **网络音频**。发送端 `ae_create_onet()` 传入 `AE_PCM` 时发送 PCM。传入 `AE_OPUS` 可发送 8、16、24 或 48 kHz 的单声道或双声道音频。引擎支持的其他采样率可在发送节点前用 `ae_create_convert()` 转为 Opus 支持的采样率。发送端的 UDP 负载上限为 1400 字节（含音频协议头）。接收端按包头识别编码，可同时接收 PCM 和 Opus，每个包最多承载 20 ms 音频。
- **设备与恢复**。设备标志通过 `ae_dev_config.flags` 设置，ALSA 默认使用 MMAP，需要 RW 时设置 `AE_MEMCPY`。裸 ALSA 卡名对应 `DEV=0`，其他子设备可写完整 PCM 名。ALSA 硬件采样格式可通过 `ae_dev_config.format` 指定；默认 `F32P`（C 接口传 `0`）时按 `S16LE → S24LE → S24_3LE → S32LE → F32LE` 的顺序自动协商，优先选择低位深格式，指定具体交错 PCM 格式时仅按该格式打开（WASAPI 始终使用共享模式混音格式并忽略该字段）。Linux 按引擎周期请求硬件 I/O。固定 USB 设备、创建时无法确认总线的固定设备、ALSA 默认设备、`AE_HOTPLUG` 槽位和 Windows 硬件端点的请求周期下限为 10 ms。ALSA 的 USB 缓冲以至少 4 个周期、约 20 ms 为协商目标，并接受设备支持的较小缓冲。硬件队列以图块帧数、I/O 批次帧数和相位滑过所需帧数中的最大值为底线，再加 Linux 2 ms 或 Windows 4 ms 的调度余量。采集达到该目标后开始读队列，播放还会为首批设备读取预留额外帧。可通过 `ae_map` 配置主映射和备用映射，两者的硬件声道数须不同。`channels` 默认为 `0`，此时图侧声道数由 `primary_map` 推导，未设置 `primary_map` 时使用双声道。设备状态回调由控制线程执行。`AE_RECOVERSOFT` 可在设备或 I/O 失败后重连，`AE_RECOVERHARD` 还处理超时和定期重开。`AE_HOTPLUG` 使用空设备名创建按方向匹配的 USB 槽位，与固定恢复模式互斥。设备离线时保留图连接，受影响的分支补静音或丢弃输出。
- **WAV 播放与录制**。一个图宿主可创建多个独立 Player，调用 `ae_play(audio, player, path, 0, false, 1.0f)` 选定节点并按需传入本次播放的非负增益。单声道 WAV 会复制到播放器的各声道。读盘以约 10 ms 音频为一批，缓冲达到补帧水位后开播，短音频可在读完后直接播放。普通和高优音轨分别从 `player`、`ae_port(player, 1)` 输出。配置了高优输入的 Mixer 会在一块内压低普通输入，在高优消失后恢复。`ae_stop_play(audio, player, NULL)` 停止该节点的全部音轨。单文件 WAV 输出在创建时覆盖已有目标文件，编号分卷会跳过已有文件。
- **诊断**。在 `ae-ctl` 中用 `dump` 获取版本化快照，用 `meter` 在运行中的输出端口挂载电平探针。快照包括草稿节点、端口、连接、后端状态和已提交的 `plan_order`。`in_plan` 标记节点实例或连接是否属于当前计划。队列水位是估计值，`underrun` 和 `overflow` 分别计入采集缺帧和播放丢帧。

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
- CTest 按 `app`、`core`、`dsp`、`bus`、`io`、`public` 和 `regression` 分组。用 `ctest --test-dir build -C Release -L public --output-on-failure` 验证公共接口。Python 3 可用时，CTest 也会运行 `ae-ctl` 的集成测试。渲染器测试用 `npm --prefix tools/render_graph test` 运行。
- 实机用例带 `hardware` 标签，缺少设备配置时跳过。Linux 用 `AEREBORN_ALSA_CAPTURE_PCM` 或 `AEREBORN_ALSA_PLAYBACK_PCM` 指定 PCM，Windows 用 `AEREBORN_WASAPI_CAPTURE_ID` 或 `AEREBORN_WASAPI_PLAYBACK_ID` 指定端点。USB 插拔测试可将 `AEREBORN_USB_HOTPLUG` 设为 `capture` 或 `playback`，再用 `ctest --test-dir build -C Release -R '^io.usb_hotplug_hardware$' -V` 按提示操作。MSVC 的分配回归测试使用 Release。
