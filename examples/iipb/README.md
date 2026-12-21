# IIPB 音频服务

`iipb.c` 负责声卡路由、音频图和服务启停。`algorithm.h` 定义音频参数和算法上下文。`algorithm.c` 通过 `ae_create_dsp` 注册回调，AEReborn 负责线程调度、缓冲和 PCM 转换。

USB 声卡 `hw:Class,0` 采集 6 声道，虚拟声卡 `hw:Default,0` 采集和播放各 4 声道，均使用 48 kHz、S16_LE。DSP 每 10 ms 处理 480 帧，输入 8 声道，输出单声道。以下通道编号从 1 开始。

| 输入 | 去向 |
|---|---|
| `Class.in` 1–6 | DSP 输入 1–6 |
| `Default.in` 1、2 | `hw:APE,0` 左、右扬声器 |
| `Default.in` 3、4 | DSP 输入 7、8，作为左右参考 |
| DSP 单声道输出 | 同时写入 `Default.out` 1、2 |
| `Class.in` 5、6 | 经 `bypass.delay` 延迟一个图周期后送到 `Default.out` 3、4 |

## 构建与运行

在仓库根目录执行。已有与当前头文件匹配的 `build/bin/libaereborn.so` 时可跳过前两条命令。

```sh
cmake -S . -B build -DAEREBORN_BUILD_SHARED=ON
cmake --build build --target aereborn --parallel
cmake -S examples/iipb -B build/iipb-service -DCMAKE_BUILD_TYPE=Release
cmake --build build/iipb-service --parallel
./build/iipb-service/iipb
```

也可单独复制 `iipb` 目录，在该目录中指定外部 SDK，使用 C 编译器构建。

```sh
cmake -S . -B build -DAEREBORN_INCLUDE_DIR=/path/to/include \
    -DAEREBORN_LIBRARY=/path/to/libaereborn.so
cmake --build build
```

部署时可将 `libaereborn.so` 与可执行文件放在同一目录。算法线程申请 `SCHED_FIFO 65`，若系统拒绝则按原调度策略运行。按 Ctrl+C 或发送 SIGTERM 退出。

## 诊断

DSP 名称在 [algorithm.h](algorithm.h) 中用 `DSP_NAME` 指定，示例使用 `"aec"`。改名后重新编译即可。名称不能为空，也不能与其他节点重名。用 `ae-ctl` 连接启动时打印的地址，执行 `watch 500 node @aec` 查看名为 `aec` 的实例。

`ae_create_delay(audio, PERIOD_MS, &delay)` 只指定延迟时间。`route` 将 `bypass` 矩阵接到延迟节点时，节点继承矩阵输出的 48 kHz、4 声道规格。延迟一个图周期（480 帧，10 ms）后，虚拟卡输出的四路对应同一块 USB 输入。如果厂商算法还会缓存音频，将其额外延迟加到 `PERIOD_MS` 上作为延迟参数，图周期保持不变。

执行 `node @bypass.delay` 可查看毫秒数和实际帧数。算法超时时仅第 1、2 路补静音，第 3、4 路和 APE 继续播放。可用 `nodes UserDSP` 查看摘要。

用 `n @bypass` 和 `n @mono` 查看两条支路各自的声道映射。`dump iipb.svg` 导出的图中，`bypass` 显示 `Map [–, –, 5, 6]`，`mono` 显示 `Map [1, 1, –, –]`。两条支路的空位都补零，混音后得到四路播放信号。

## 占位算法与录音

占位算法取 USB 第 1 路作为单声道输出。每次启动后收到第一块输入时会覆盖工作目录中的 `iipb_input.pcm`。该文件为 48 kHz、S16_LE、8 声道交错裸 PCM，每帧依次为 USB 1–6、参考左、参考右。每块 7680 字节，每分钟约 46 MB。占位算法直接调用 `fwrite`，磁盘阻塞可能使算法错过输出期限。

接入实际算法时，在 `CMakeLists.txt` 的 `target_include_directories` 和 `target_link_libraries` 中加入厂商头文件目录和动态库。在 `algorithm.h` 的 `struct algorithm` 中保存厂商句柄，在 `algorithm.c` 中完成初始化与释放，在 `process_block` 中调用算法。输入输出缓冲区只在当次处理期间有效。
