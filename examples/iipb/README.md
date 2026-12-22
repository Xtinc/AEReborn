# IIPB 音频服务

`iipb.c` 负责声卡路由、音频图、WAV 录制和服务启停。`algorithm.h` 定义音频参数和 DSP 名称。`algorithm.c` 通过 `ae_create_dsp` 注册回调，AEReborn 负责线程调度、缓冲和 PCM 转换。

USB 声卡 `hw:Class,0` 以 48 kHz、S16_LE 采集 6 声道，虚拟声卡 `hw:Default,0` 以 48 kHz、S32_LE 采集和播放各 4 声道。DSP 回调的输入和输出共用 [algorithm.h](algorithm.h) 中的 `DSP_FORMAT`，示例设为 `AE_S16LE`。声卡和 WAV 的格式分别配置。当前 DSP 每 30 ms 处理 1440 帧，输入 8 声道，输出单声道。以下通道编号从 1 开始。

| 输入 | 去向 |
|---|---|
| `Class.in` 1–6 | DSP 输入 1–6 |
| `Default.in` 1、2 | `hw:APE,0` 左、右扬声器 |
| `Default.in` 3、4 | DSP 输入 7、8，作为左右参考 |
| DSP 单声道输出 | 同时写入 `Default.out` 1、2 |
| `Class.in` 5、6 | 经 `bypass.delay` 延迟一个 DSP 周期后送到 `Default.out` 3、4 |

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

用 `n @Default.in` 和 `n @Default.out` 检查虚拟卡。设备端的 `Backend` 应显示 `48k/4ch S32LE`，图内为 `48k/4ch F32P`。虚拟卡的 48 帧硬件周期（1 ms）由 ALSA 后端处理，引擎每 10 ms 推进一次，DSP 每 30 ms 回调一次。

DSP 名称在 [algorithm.h](algorithm.h) 中用 `DSP_NAME` 指定，示例使用 `"aec"`。改名后重新编译即可。名称不能为空，也不能与其他节点重名。用 `ae-ctl` 连接启动时打印的地址，执行 `watch 500 node @aec` 查看名为 `aec` 的实例。

在 [algorithm.h](algorithm.h) 中，`SAMPLE_RATE_HZ` 为 48000，`ENGINE_PERIOD_MS` 为 10，周期乘数 `DSP_PERIOD_MULTIPLIER` 为 3。乘数必须大于零，设为 1 即每个引擎周期处理一次。无论乘数是多少，算法线程都要在一个引擎周期内完成处理。

`DSP_PERIOD_MS` 由引擎周期和乘数相乘得到。`ae_create_delay(audio, DSP_PERIOD_MS, &delay)` 让 USB 旁路延迟 30 ms（1440 帧），虚拟卡四路输出对应同一段 USB 输入。修改乘数后，旁路延迟同步变化。如果厂商算法还会缓存音频，将其额外延迟加到旁路延迟上。

执行 `node @bypass.delay` 可查看毫秒数和实际帧数。算法超时时仅第 1、2 路补静音，第 3、4 路和 APE 继续播放。可用 `nodes UserDSP` 查看摘要。

用 `n @bypass` 和 `n @mono` 查看两条支路各自的声道映射。`dump iipb.svg` 导出的图中，`bypass` 显示 `Map [–, –, 5, 6]`，`mono` 显示 `Map [1, 1, –, –]`。两条支路的空位都补零，混音后得到四路播放信号。

## 占位算法与录音

每次启动时，两个 WAV 节点会在工作目录创建或覆盖以下文件。按 Ctrl+C 或发送 SIGTERM 正常退出，等待录音写完。

| 文件 | 录音来源 | 格式 |
|---|---|---|
| `iipb_input.wav` | `inputs` 混音器送往 DSP 的信号，依次为 USB 1–6、参考左、参考右 | 48 kHz，8 声道，S16_LE |
| `iipb_output.wav` | DSP 单声道输出经 `output.convert` 重采样 | 44.1 kHz，单声道，S16_LE |

只有输出录音分支重采样，虚拟卡播放仍为 48 kHz。`process_block` 暂时留空，引擎在每次回调前清零输出，因此输出录音和虚拟卡第 1、2 路为静音。USB 旁路和 APE 扬声器仍正常工作。

## 接入厂商算法

沿用当前音频规格时，只需修改 `CMakeLists.txt` 和 `algorithm.c`。例如将 `vendor.h` 和 `libvendor.so` 放入示例的 `vendor/` 目录，在 `CMakeLists.txt` 末尾添加以下两行。

```cmake
target_include_directories(iipb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_link_libraries(iipb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/libvendor.so")
```

在 `algorithm.c` 包含厂商头文件，按厂商接口填入以下三处。

| 函数 | 接入方式 |
|---|---|
| `algorithm_create` | 在 `ae_create_dsp` 前初始化算法，将句柄保存到 `algo->handle`。初始化失败时返回 `AE_FAILED`，跳过节点注册。 |
| `process_block` | 使用同一个句柄处理 `input`，将结果写入 `output`。按本次 `frames` 和配置的声道数计算长度。缓冲区仅在本次回调期间有效。 |
| `algorithm_close` | 释放已创建的句柄。若尚未创建句柄，直接返回。 |

主线程在正常退出和启动失败时都会先调用 `ae_destroy`，等 DSP 回调退出后再调用 `algorithm_close`。即使节点注册或后续建图失败，已保存的句柄也统一在这里释放。

若算法需要其他 PCM 格式，调整 `algorithm.h` 中的 `DSP_FORMAT`。若声道布局变化，还需同步调整 `iipb.c` 中的输入和播放映射。
