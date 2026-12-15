# AEReborn

AEReborn 是一个 C++14 音频图引擎，提供 C++14 和 [C11](#c11-接口) 两套接口。应用可以连接硬件、WAV 文件、PCM 数据流和网络端点，并在运行期间调整路由、混音和音量。

| 语言 | 引擎头文件 | 远程控制 SDK 头文件 |
| --- | --- | --- |
| C++14 | [aereborn_cpp.h](include/aereborn_cpp.h) | [aereborn_ctl_cpp.h](include/aereborn_ctl_cpp.h) |
| C11 | [aereborn.h](include/aereborn.h) | [aereborn_ctl.h](include/aereborn_ctl.h) |

## C++ 接口

`AudioCenter` 管理连接和图的生命周期。插件函数的首个参数是宿主，节点统一使用 `NodeId`。`i` 表示向图提供音频，`o` 表示从图接收音频。例如，下面的播放器通过默认输出设备播放普通音轨。

```cpp
#include "aereborn_cpp.h"
#include <iostream>

int main()
{
    using namespace aereborn;
    try
    {
        AudioCenter audio(17900);
        const auto player = create_player(audio);
        const auto speaker = create_odev(audio);
        audio.connect(player, speaker);
        audio.start();
        const auto status = play(audio, player, "prompt.wav");
        if (!status)
        {
            std::cerr << status.what() << '\n';
            return 1;
        }
        std::cin.get(); // 按回车停止
        audio.stop();
    }
    catch (const Error &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

| 操作 | 结果 |
| --- | --- |
| 创建节点、配置网络、编辑图、提交和启动 | 失败抛出 `Error`，通过 `code()` 获取原因。`set_paused()` 编辑草稿，需要提交。 |
| 播放、停止播放、增益、静音、优先级和网络目的地控制 | 返回 `RetCode`，用 `if (!status)` 判断失败。这些操作不会提交草稿。 |
| `push()`、`pull()` | 返回实际传输帧数，允许部分传输，无法传输时返回零。 |

完整示例见 [本地广播](examples/local_broadcast.cpp)、[对讲发送](examples/intercom_sender.cpp) 和 [对讲接收](examples/intercom_receiver.cpp)。

### Linux 板卡双声卡音频服务

[板卡服务](examples/board_audio_service.cpp) 同时打开 `hw:APE,0` 和 `hw:FSCBT1104QI,0` 的采集和播放端点，使用 48 kHz 双声道音频图和 10 ms 处理周期。ALSA 后端协商硬件采样格式。

- 发送时，APE 采集双声道，FSCBT1104QI 采集单声道并复制到左右声道。两路相加后乘以 0.5，送到 PCM 发送节点 `tx`（发送令牌 66）。启动时目标列表为空。
- 接收时，`rx` 在 UDP 19000 接收令牌为 88 的音频。播放混音器 `playback` 的输入 0 接 `rx[0]`，输入 1 接本地 `player[0]`。两路普通音频同时混音并送到两张声卡，高优先级端口未接入。本地 WAV 不送入网络发送节点。

在安装了 ALSA 开发库的 Linux 环境中构建。以下假设本板 IPv4 地址为 `192.168.1.10`，对端运行同样的服务，地址为 `192.168.1.20`。

```sh
cmake -S . -B build -DBUILD_EXAMPLES=ON
cmake --build build --target board_audio_service board_audio_ctl
./build/examples/board_audio_service 192.168.1.10
```

服务启动时播放器空闲。板卡上的控制进程通过 SDK 连接 17900 端口后，调用 `ctl.play("player", "/audio/prompt.wav")` 播放一次，调用 `ctl.stop_play("player")` 停止全部播放。SDK 只下发指令和路径，WAV 文件需已在板卡上。

在本板另一终端运行 [SDK 控制示例](examples/board_audio_ctl.cpp)。它通过本机 TCP 17900 操作 `tx`，参数依次为对端 IPv4、UDP 端口和对端接收令牌。双向通话时还需在对端添加本板为目标。

```sh
./build/examples/board_audio_ctl add 192.168.1.20 19000 88
./build/examples/board_audio_ctl remove 192.168.1.20 19000 88
./build/examples/board_audio_ctl clear
```

服务支持 Ctrl+C 和 SIGTERM 停止。声卡离线时会自动重试，可用 `./build/tools/ae-ctl/ae-ctl 17900 -c backends` 检查四个端点的实际状态。重启服务后需要重新下发目标。

### 调用约定

- `create_icallback()` 使用 `ICallback(void *output, frames, spec, user_data)`，应用填充缓冲。`create_ocallback()` 使用 `OCallback(const void *input, frames, spec, user_data)`，应用读取缓冲。
- 网络发送优先级用 `set_net_priority(audio, sender, high)`，接收端静音用 `set_net_muted(audio, receiver, source, muted)`。任意节点端口的静音使用 `set_imute()`（输入端口）和 `set_omute()`（输出端口），混音输入高优继续用 `set_high_priority()`。
- 用 `remove_net_destination(audio, sender, dest)` 删除单个目的地。空目的地返回 `EPARAM`，清空列表请调用 `clear_net_destinations(audio, sender)`。

## C11 接口

C 程序只需包含 [`aereborn.h`](include/aereborn.h)。`ae_center *` 管理整张图，`ae_node` 同时表示节点和它的第 0 个端口。要选其他端口，用 `ae_port(mixer, 1)`。`i` 表示音频进入图，`o` 表示从图输出。

下面的函数将双声道 PCM 输入接到输出。传入已创建的宿主，成功后可用 `ae_push` 和 `ae_pull` 传输数据。宿主销毁时会释放所有节点，包括中途创建成功的节点。

```c
#include "aereborn.h"

ae_status start_stream(ae_center *audio, ae_node *input, ae_node *output)
{
    const ae_spec pcm = {48000, 2, AE_S16LE};
    ae_status rc = ae_create_ipush(audio, pcm, NULL, input);
    if (rc != AE_OK) return rc;
    rc = ae_create_opull(audio, pcm, NULL, output);
    if (rc != AE_OK) return rc;
    rc = ae_connect(audio, *input, *output);
    if (rc != AE_OK) return rc;
    return ae_start(audio);
}
```

- 用 `ae_create(17900, 0, &audio)` 创建监听 `127.0.0.1:17900`、默认 10 ms 周期的宿主（端口传 `0` 由系统分配临时端口）。`ae_start` 自动提交草稿，运行中修改路由后调用 `ae_commit`。结束所有外部调用后用 `ae_destroy(audio)` 停止并释放宿主。
- 建图和控制返回 `ae_status`，成功为 `AE_OK`。错误码与 C++ 的 `RetCode` 一致，`ae_strerror(rc)` 返回静态错误说明。创建函数仅在成功时写入末尾的输出参数。
- `ae_push` 和 `ae_pull` 返回实际传输的帧数，可能小于请求值。`ae_spec` 中的采样率直接填写 Hz，帧数不乘声道数。
- 默认输出设备用 `ae_create_odev(audio, NULL, &speaker)`。需要指定设备时，先把 `ae_dev_config` 零初始化，再填写需要的字段。设备离线时图仍可启动，可以用 `ae_set_device_callback` 接收通知。

完整的 WAV 播放示例见 [`examples/play_wav.c`](examples/play_wav.c)。在仓库内可用以下命令构建并运行。

```sh
cmake -S . -B build
cmake --build build --target play_wav
./build/examples/play_wav tests/data/dukou_excerpt.wav
```

外部工程中保留 `.c` 源文件，启用 C 和 C++ 两种语言，CMake 会用 C 编译应用并用 C++ 链接引擎静态库。

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_audio LANGUAGES C CXX)
set(BUILD_TESTING OFF)
set(BUILD_EXAMPLES OFF)
set(BUILD_TOOLS OFF)
add_subdirectory(AEReborn)
add_executable(my_audio main.c)
set_target_properties(my_audio PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS OFF)
target_link_libraries(my_audio PRIVATE aereborn::aereborn)
```

## 项目结构

| 路径 | 内容 |
| --- | --- |
| `include/` | C++14 的 `aereborn_cpp.h` / `aereborn_ctl_cpp.h` 和 C11 的 `aereborn.h` / `aereborn_ctl.h`。 |
| `source/ctl/` | 独立轻量远程控制 SDK（`aereborn::ctl`）的 C++ 与 C11 实现。 |
| `source/app/` | 公开 API 的实现，以及图、设备、播放器和诊断服务。 |
| `source/core/` | 图草稿、渲染计划、软件时钟、节点接口、控制队列、帧环和重采样。 |
| `source/net/` | 网络节点、收发会话、编解码和音频包协议。 |
| `source/plugins/` | Convert、Matrix、Mixer、Player 和图侧端点。 |
| `source/backend/` | ALSA、WASAPI、WAV、Null、PCM 推拉及回调后端。 |
| `source/diag/` | 图快照和诊断协议。 |
| `tools/ae-ctl/` | 查看运行中引擎的命令行工具。 |
| `tools/render_graph/` | 将 JSON 快照渲染为 SVG 的工具及其布局测试。 |
| `examples/`、`tests/` | 示例、自动化测试、实机测试和测试素材。 |

### 一次修改如何生效

1. `AudioCenter::State` 直接持有命令队列和各服务。宿主和插件共用同一条控制线程。`GraphService` 用一张表管理端点绑定，只有推拉端点需要共享所有权。`push()` 和 `pull()` 在调用线程取得绑定，释放表锁后传输音频。
2. `DraftGraph` 保存节点、连线和暂停状态。`Engine` 从草稿生成渲染计划并准备所需资源。准备失败时保留原计划。诊断探针通过同一个提交入口修改图，提交前失败会回滚探针修改。
3. `start()` 和运行中的 `commit()` 共用端点切换流程。运行中先按新计划顺序启动新增绑定，启动抛出异常时只逆序停止本轮尝试启动的绑定，旧计划继续运行，草稿可重试。成功后在块边界发布，再按旧计划逆序停止退出的绑定，最后按节点 ID 顺序发送启动通知。`remove()` 仍立即解绑，不参与提交回滚。回滚只恢复绑定的运行状态，无法撤销新端点启动期间已经发生的 I/O 或用户回调。
4. 时钟线程按计划处理音频块。后端和网络会话通过缓冲与图交接数据。`ae-ctl` 按需请求快照或操作电平探针，`render_graph` 离线读取 JSON 并生成 SVG。

销毁宿主时先关闭诊断服务，让正在等待控制队列的请求结束。控制线程处理完已接受的命令后，停止设备监听和网络工作线程，再销毁图。此时绑定仍可访问设备、网络和播放器服务，完成解绑后再释放这些服务。

## 构建

需要 CMake 3.16+ 和支持 C++14 的编译器。构建 C 示例和测试需要支持 C11 的编译器。启用 Opus 也需要 C 编译器。在 Linux 上安装 ALSA 开发库可启用硬件端点，再安装 libudev 开发库可启用设备事件监听。Windows 使用 WASAPI。CMake 优先使用 `vendor/` 中的 Asio、Opus 和 nlohmann/json，缺失时下载项目指定的版本。可用 `-DAEREBORN_ENABLE_OPUS=OFF` 构建仅支持 PCM 网络音频的版本。nlohmann/json 用于 `ae-ctl`。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

应用可用 `add_subdirectory()` 接入本项目并链接 `aereborn::aereborn`，然后包含对应语言的头文件。只构建静态库时，在配置命令中加上 `-DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TOOLS=OFF`。

## 工具

### 本机诊断和控制服务

`AudioCenter` 构造时必须传入本机回环控制/诊断端口（监听 `127.0.0.1`，Linux 启用 TCP `SO_REUSEADDR` 以便服务重启后重新绑定原端口，Windows 保持关闭。传 `0` 由系统分配临时端口）。可通过 `AudioCenter::diag_port()`（C 接口为 `ae_diag_port(audio)`）查询实际绑定端口。启动失败时仅记录错误日志且不做重试，服务保持不可用，`diag_port()` 返回 `0`。启动日志会显示 `diag server listening on 127.0.0.1:<port>`。

设置环境变量 `AEREBORN_DIAG=0` 可禁用诊断/控制服务。服务只监听回环地址，没有客户端身份验证。能连接该端口的本机进程可以修改音量、静音状态和网络音频发送目标，也可以控制宿主可读取的 WAV 文件播放。

### 按名称查找

所有节点创建时默认为匿名，创建后可用 `AudioCenter::set_name(node, name)`（C 接口为 `ae_set_name(audio, node, name)`）设置或清除唯一名称（空字符串或 `NULL` 清除名称）。节点名与硬件设备选择器、WAV 路径完全解耦，不会因为同卡全双工或重复打开同一文件而冲突。

名称在同一宿主内必须唯一（冲突返回 `DUPLICATE`），按 UTF-8 字节精确匹配，区分大小写，保留空格，最长 4091 字节，不接受控制字符、双向嵌入、覆盖或隔离控制符。`set_name()` 不标脏草稿，无需提交即可查询。查询空名称返回 `EPARAM`，找不到返回 `ENODE`。删除或改名后原名称可立即复用。

```cpp
using namespace aereborn;
AudioCenter audio(17900);
auto mix = create_mixer(audio);
auto master = create_matrix(audio, BandWidth::Full, ChannelMap::identity(2));
audio.set_name(mix, "main mix");
audio.set_name(master, "master");
audio.connect(mix, master);
set_gain(audio, audio.find_node("master"), 0.75f);
```

C 接口使用 `ae_set_name(audio, mix, "main mix")` 与 `ae_find_node(audio, "main mix", &mix)`。

### 控制 SDK（`aereborn::ctl`）

独立进程只需链接静态库 `aereborn::ctl`，包含 [aereborn_ctl_cpp.h](include/aereborn_ctl_cpp.h) 或 [aereborn_ctl.h](include/aereborn_ctl.h)。宿主先用 `set_name()` 给需要远程控制的节点命名。SDK 在一次请求中发送名称和控制参数，宿主在同一次控制线程任务中查找节点并执行操作。端口从 0 开始编号。

```cpp
#include "aereborn_ctl_cpp.h"

aereborn::RetCode adjust(aereborn::ControlClient &ctl)
{
    auto rc = ctl.set_gain("master", 0.5f);
    if (rc) rc = ctl.set_imute("main mix", 1, true);
    return rc;
}
```

在应用启动时创建并保留 `aereborn::ControlClient ctl`，调用 `ctl.connect(17900)` 连接本机宿主。C 客户端使用 `ae_ctl_connect(ctl, 17900)`，连接后可直接调用 `ae_ctl_set_gain(ctl, "master", 0.5f)` 和 `ae_ctl_set_imute(ctl, "main mix", 1, true)`。

- 首次连接失败会返回 `IOFAILED` 或 `TIMEOUT`。客户端在后台自动重连，退避间隔从 200 毫秒逐步增加至 2 秒。调用 `disconnect()` 或销毁客户端即可停止重连。
- 连接可以长期空闲。连接和单次请求的超时均为 5 秒。重连期间的控制调用返回 `IOFAILED`，客户端不会缓存或重放命令。主动断开后调用返回 `ESTATE`。
- 每次调用都按当前名称匹配。节点删除或改名后，旧名称返回 `ENODE`。同名节点重建后，下一次调用会控制新节点。宿主重启时应为相同用途的节点恢复原名。

**升级提示**　请同时更新宿主、SDK 和 `ae-ctl`，并重新编译调用方。创建函数去掉了名称参数，设备和 WAV 节点也需要显式命名。SDK 已移除按 ID 控制、名称查找、端口查询和最近错误详情接口，连接函数不再接受超时参数。宿主仍可使用 `find_node()` 和节点 ID。

### 临时查看和导出

假设端口是 `12345`，运行 `./build/tools/ae-ctl/ae-ctl 12345` 进入交互界面。下面的命令依次查看状态、列出节点和保存快照。

```text
ae:12345> status
ae:12345> nodes
ae:12345> dump graph.json
ae:12345> quit
```

回到终端后运行 `./build/tools/render_graph/render_graph graph.json`，生成 `graph.svg`。导出后可关闭音频程序，随时重新渲染。在交互界面中单独输入 `dump` 可直接查看原始 JSON。

### ae-ctl

用 `cmake --build build --config Release --target ae-ctl` 构建。启动时只需指定可选的端口、显示模式或单次执行命令（`-c`/`--cmd`），例如 `ae-ctl 12345 -c "dump graph.json"`。也可以直接启动 `ae-ctl`，再输入 `connect <port>`。输入 `help` 或用 `ae-ctl -h` / `--help` 查看命令和简写。交互终端下支持命令历史（上下键）、行内光标编辑与 `Tab` 补全，命令名不区分大小写，节点编号支持可选 `#` 前缀（如 `node #6`）。

`status` 显示引擎耗时、告警、设备与已挂载探针概况。`DIRTY` 表示草稿有待提交的修改。`IN-PLAN` 表示节点在当前执行计划中，设备是否在线需看后端状态。队列为 `-` 表示没有可用读数，`0%` 表示队列为空或占用率四舍五入为零。

用 `find master` 查询 ID。`node`、`watch node`、`gain`、`imute`、`omute`、`netmute`、`play`、`stop` 和 `meter` 支持 `@名称`。名称中有空格或冒号时用双引号包住名称，端口写在引号外。纯数字名称也要加 `@`，例如 `node @123`。

```text
find "main mix"
node @master
gain @master -6dB
imute @"main mix":1 on
```

在交互界面中，`play` 和 `stop` 的文件路径含空格时用双引号包住。反斜杠按原样传递，例如 `play @player "C:\Audio Files\demo.wav"`，停止该文件用 `stop @player "C:\Audio Files\demo.wav"`。

从 `status` 的 `Alerts` 找到节点编号后，输入 `node <id>` 查看路由和具体读数。例如，`#6 Playback` 的设备报错可用 `node 6` 查看实际设备、配置名称和驱动错误。`nodes [filter]` 列出节点，支持按类型名（或前缀）、`net`、`in-plan`、`off-plan`、`paused` 和 `alerts` 过滤；`backends` 列出后端，`graph` 查看执行顺序与路由，`watch [ms] <cmd>`（简写 `w`）按间隔持续刷新只读视图（按 `Space` 暂停/继续，`q` 或 `Ctrl-C` 停止；Rich 交互终端下使用备用屏幕、同步输出与行级差分避免闪烁）。

`net` 只列出网络相关的告警、收发节点和活跃来源。`buf` 表示当前/目标缓冲时长，`jit(p50/p99)` 同时显示中位数和 P99。对接收节点使用 `node <id>` 可查看全部来源、缓冲明细（`jb`/`po`）、`wsola(exp/cmp)` 实际伸缩次数和静音规则。

控制命令可在运行中调整节点状态且不提交草稿：`gain <id> <value>` 设置 `Matrix` 的线性增益（也支持 `dB` 后缀，如 `gain 3 -6dB` 或 `gain 3 0`）；`imute <id>[:port] on|off` 与 `omute <id>[:port] on|off` 分别对任意节点的输入或输出端口执行硬切换静音（省略端口默认为 `0`，不自动推导方向）；`netmute <id> <session_ip|*> <gateway_ip|*> <send_token> on|off` 用于增删 `NetRx` 的远端来源静音规则（`*` 表示通配任意地址）。

手动添加的 `meter` 探针会在断开后继续测量，可用 `meters`（简写 `ms`）汇总查看全部探针的电平条与读数，或用 `node <id>` 查看电平与异常详情。用 `unmeter <id>` 移除指定探针，或用 `unmeter all` 移除该宿主的全部诊断探针。

默认使用 ASCII 界面。加上 `-r`/`--rich` 或 `--color=always` 可启用 ANSI 高亮、UTF-8 分隔线、进度条以及中文等可打印 UTF-8 文本显示，`--color=auto` 会在交互终端自动启用（遵循 `NO_COLOR`）。Rich 模式下可用 `clear`（简写 `cls`）清屏，交互终端下会自动适配当前窗口宽度。所有模式均保留 `dump` 的原始 JSON 字节。

在交互界面输入 `devices`（简写 `dev`），可直接列出本机的 ALSA 硬件 PCM 或 WASAPI 活动端点，无需连接诊断服务。按 `DIRECTION` 列选中所需设备后，将 `SELECTOR` 列的值填入 `DevConfig::name`。应用也可以直接调用 `enumerate_devices()` 获取这份列表。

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

打包后的程序内置运行时，可在对应系统和架构上直接执行。省略目标路径时，程序在 JSON 同目录生成同名 SVG。支持 `--help` 和 `--licenses`。也可直接用 `node tools/render_graph/render_graph.js INPUT.json [OUTPUT.svg]` 渲染交互命令 `dump` 保存的快照。卡片标题同时显示名称和编号。SVG 中有名称的卡片带有 `data-name` 属性。快照的可选 `positions` 也支持用 `"@master": [30, 40]` 指定卡片位置，同一张卡片优先采用编号对应的位置。名称取自快照顶层的 `name` 字段，重名时请用编号定位。图中每张卡片的 `#编号` 对应 `ae-ctl` 的节点 ID。例如看到 `#3 Matrix` 时，可输入 `node 3` 查看详情。线路宽度反映声道数，图例只列出当前图使用的样式。`Empty` 表示端口没有连接，`Off-plan` 表示有连接但未进入当前执行计划。

两个工具共用 [混合场景快照](tests/data/mixed_snapshot.json) 做回归测试。

## 音频图与运行约定

网络接收的数据流、播放状态机和调速参数见[网络音频接收与自适应缓冲](docs/network-receive.md)。

- **节点与端口**。用 `NodeId` 标识节点，端口下标从零开始。`connect(source, mix[1])` 将第一个输出接到第二个混音输入，`disconnect(mix[1])` 断开该输入。每个输入只接一条线，缺少输入时补静音。连接双方的采样率、声道数和格式必须一致。公开 DSP 节点使用 F32P。`Convert` 转换采样率，`Matrix` 应用声道映射和增益，`Mixer` 对多路输入求和。
- **草稿与提交**。图编辑写入草稿，`commit()` 校验并发布执行计划。`start()` 提交待处理的草稿并启动图。运行中的计划在音频块边界切换，准备失败时保留当前计划。公开控制接口串行派发到控制线程，可以阻塞。建图和启动错误通过 `Error::code()` 查询，析构前应结束对实例的外部调用。
- **时钟与缓冲**。每个引擎由一条软件时钟线程推进，支持 5、10 和 20 ms 周期，默认 10 ms。支持 8、11.025、16、22.05、24、32、44.1 和 48 kHz 采样率。端口按累计帧位置计算每块帧数，例如 44.1 kHz 在 5 ms 周期交替处理 221 和 220 帧。渲染侧使用预分配缓冲，硬件和文件 I/O 通过有界队列交接，异步硬件后端按队列水位补偿设备时钟漂移。
- **PCM 端点**。硬件、WAV、回调和推拉端点在图侧使用 F32P，并在后端交接 PCM。回调和推拉接口接收交错小端 PCM，推拉返回实际传输帧数。硬件、推拉和播放器的缓冲由引擎周期推导。应用 PCM 回调在端点工作线程执行，批次用精确帧数指定。传入零时使用对应采样率下最大的引擎块帧数，例如 44.1 kHz 和 5 ms 对应 221 帧。
- **网络音频**。发送端 `create_onet()` 默认使用 PCM。传入 `NetCodec::Opus` 可发送 8、16、24 或 48 kHz 的单声道或双声道音频。引擎支持的其他采样率可在发送节点前用 `create_convert()` 转为 Opus 支持的采样率。发送端的 UDP 负载上限为 1400 字节（含音频协议头）。接收端按包头识别编码，可同时接收 PCM 和 Opus，每个包最多承载 20 ms 音频。
- **设备与恢复**。设备标志通过 `DevConfig::flags` 设置，ALSA 默认使用 MMAP，需要 RW 时设置 `MEMCPY`。裸 ALSA 卡名对应 `DEV=0`，其他子设备可写完整 PCM 名。ALSA 硬件采样格式可通过 `DevConfig::format` 指定；默认 `F32P`（C 接口传 `0`）时按 `S16LE → S24LE → S24_3LE → S32LE → F32LE` 的顺序自动协商，优先选择低位深格式，指定具体交错 PCM 格式时仅按该格式打开（WASAPI 始终使用共享模式混音格式并忽略该字段）。Linux 按引擎周期请求硬件 I/O。固定 USB 设备、创建时无法确认总线的固定设备、ALSA 默认设备、`HOTPLUG` 槽位和 Windows 硬件端点的请求周期下限为 10 ms。ALSA 的 USB 缓冲以至少 4 个周期、约 20 ms 为协商目标，并接受设备支持的较小缓冲。硬件队列以图块帧数、I/O 批次帧数和相位滑过所需帧数中的最大值为底线，再加 Linux 3 ms 或 Windows 6 ms 的调度余量。采集达到该目标后开始读队列，播放还会为首批设备读取预留额外帧。可通过 `ChannelMap` 配置主映射和备用映射，两者的硬件声道数须不同。`channels` 默认为 `0`，此时图侧声道数由 `primary_map` 推导，未设置 `primary_map` 时使用双声道。设备状态回调由控制线程执行。`RECOVERSOFT` 可在设备或 I/O 失败后重连，`RECOVERHARD` 还处理超时和定期重开。`HOTPLUG` 使用空设备名创建按方向匹配的 USB 槽位，与固定恢复模式互斥。设备离线时保留图连接，受影响的分支补静音或丢弃输出。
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
- 端点沿用 `idev`、`odev` 等方向缩写。少量可选参数直接给默认值，例如 `play(audio, player, path)`。只在多个字段需要共同表达一项配置时定义公开结构体。
- 内部类直接持有状态与依赖。仅在需要隔离公开头文件的实现依赖，或能显著简化所有权和编译依赖时采用 PImpl。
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
