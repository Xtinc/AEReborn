#include "audio_plugins.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{

using namespace aereborn;

void dump_json_now(const AudioCenter &audio)
{
    const auto snapshot = audio.dump_json();
    const char *path = "complex_public_scene.json";
    std::ofstream out(path, std::ios::binary);
    out << snapshot;
    out.close();
    if (!out)
        throw std::runtime_error(std::string("Failed to write ") + path);
    std::cout << "Diagnostic snapshot written to " << path << '\n';
}

void print_help()
{
    std::cout << "\nEngine is running continuously. Commands:\n"
              << "  json         - dump_json() to complex_public_scene.json\n"
              << "  gain <val>   - set master_gain (e.g. gain 0.5)\n"
              << "  high         - toggle high priority on main_mix[1] (voice)\n"
              << "  mute         - toggle mute on main_mix[2] (extra)\n"
              << "  pause        - toggle pause on rec_paused + live commit()\n"
              << "  q / quit     - stop engine and finalize WAV files\n";
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc < 3)
    {
        std::cerr << "Usage: " << argv[0] << " <bgm.wav> <voice.wav> [extra.wav] (48 kHz stereo inputs)\n";
        return 1;
    }

    try
    {
        const std::string bgm_path = argv[1];
        const std::string voice_path = argv[2];
        const std::string extra_path = argc >= 4 ? argv[3] : argv[1];

        const std::string out_master_path = "scene_out_master_48k.wav";
        const std::string out_monitor_path = "scene_out_monitor_16k.wav";
        const std::string out_segment_path = "scene_out_segment_44k.wav";
        const std::string out_paused_path = "scene_out_paused_48k.wav";

        AudioCenter audio(BlockPeriod::INR_10MS);

        // =====================================================================
        // 1. 创建节点。示例总线使用 48 kHz 双声道，输入 WAV 循环播放。
        // =====================================================================
        const auto src_bgm = create_iwav(audio, bgm_path, -1);
        const auto src_voice = create_iwav(audio, voice_path, -1);
        const auto src_extra = create_iwav(audio, extra_path, -1);
        const PortSpec stereo{BandWidth::Full, 2, SampleFormat::F32P};
        for (const auto source : {src_bgm, src_voice, src_extra})
            if (audio.output_spec(source) != stereo)
                throw std::runtime_error("wave_test expects 48 kHz stereo input WAV files");

        // 子总线（48kHz 2ch）+ 自定义 ChannelMap（左右互换并衰减右声道）
        const auto sub_mix = create_mixer(audio, BandWidth::Full, 2, 2);
        const auto sub_map = ChannelMap::select(2, {1, 0}).scale_output(1, 0.85f);
        const auto sub_fx = create_matrix(audio, BandWidth::Full, sub_map, 0.90f);

        // 主总线（48kHz 2ch，4 路输入，slot 3 留空）
        const auto main_mix = create_mixer(audio, BandWidth::Full, 2, 4);
        const auto master_gain = create_matrix(audio, BandWidth::Full, ChannelMap::identity(2), 0.60f);

        // 显式单声道混缩矩阵
        const auto mono_down = create_matrix(audio, BandWidth::Full, ChannelMap::to_mono(2));
        const auto monitor_convert =
            create_convert(audio, {BandWidth::Full, 1, SampleFormat::F32P}, {BandWidth::Wide, 1, SampleFormat::F32P});
        const auto segment_convert = create_convert(audio, stereo, {BandWidth::CDQuality, 2, SampleFormat::F32P});

        // 4 路异构输出（标准录盘 / 16k 单声道监听 / 44.1k 分段录盘 / 可暂停支路）
        // 单文件 create_owav 独占打开，输入检查通过后清理旧输出。
        for (const auto &p : {out_master_path, out_monitor_path, out_paused_path})
            std::remove(p.c_str());
        const auto rec_master = create_owav(audio, out_master_path, PortSpec(BandWidth::Full, 2, SampleFormat::S16LE));
        const auto rec_monitor = create_owav(audio, out_monitor_path, PortSpec(BandWidth::Wide, 1, SampleFormat::S16LE));
        const auto rec_segment = create_owav(audio,
            out_segment_path, PortSpec(BandWidth::CDQuality, 2, SampleFormat::F32LE), std::chrono::seconds(2));
        const auto rec_paused = create_owav(audio, out_paused_path, PortSpec(BandWidth::Full, 2, SampleFormat::S24_3LE));
        // =====================================================================
        // 2. 连接同规格端口。监听和分段录制经过上面显式创建的转换节点。
        // =====================================================================
        audio.connect(src_bgm, sub_mix[0]);
        audio.connect(sub_mix, sub_fx);
        audio.connect(sub_fx, main_mix[0]);
        audio.connect(sub_fx, rec_paused);

        audio.connect(src_voice, main_mix[1]);
        audio.connect(src_extra, main_mix[2]);

        audio.connect(main_mix, master_gain);
        audio.connect(master_gain, rec_master);
        audio.connect(master_gain, mono_down);
        audio.connect(mono_down, monitor_convert);
        audio.connect(monitor_convert, rec_monitor);
        audio.connect(master_gain, segment_convert);
        audio.connect(segment_convert, rec_segment);

        // =====================================================================
        // 3. 初始混音策略与启动（引擎进入持续运行态）
        // =====================================================================
        bool voice_high = true;
        bool extra_muted = true;
        bool branch_paused = true;

        set_high_priority(audio, main_mix[1], voice_high);
        set_muted(audio, main_mix[2], extra_muted);

        audio.start(); // Plan #1 启动

        // 稍微等几个 tick 进入稳态后，演示运行期热暂停（Plan #2），再输出首次完整诊断
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        audio.set_paused(rec_paused, branch_paused);
        audio.commit();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        dump_json_now(audio);
        print_help();

        // =====================================================================
        // 4. 引擎在后台持续运行，主线程按用户输入实时控制与诊断
        // =====================================================================
        std::string line;
        while (std::cout << "\naereborn> " << std::flush && std::getline(std::cin, line))
        {
            std::istringstream iss(line);
            std::string cmd;
            if (!(iss >> cmd))
                continue;

            if (cmd == "q" || cmd == "quit")
            {
                break;
            }
            else if (cmd == "json")
            {
                dump_json_now(audio);
            }
            else if (cmd == "gain")
            {
                float g = 1.0f;
                if (!(iss >> g))
                {
                    std::cout << "Usage: gain <float>\n";
                    continue;
                }
                try
                {
                    set_gain(audio, master_gain, g);
                    std::cout << "Gain set to " << g << '\n';
                }
                catch (const Error &error)
                {
                    std::cerr << error.what() << '\n';
                }
            }
            else if (cmd == "high")
            {
                voice_high = !voice_high;
                set_high_priority(audio, main_mix[1], voice_high);
                std::cout << "voice high_priority=" << (voice_high ? "true" : "false") << '\n';
            }
            else if (cmd == "mute")
            {
                extra_muted = !extra_muted;
                set_muted(audio, main_mix[2], extra_muted);
                std::cout << "extra muted=" << (extra_muted ? "true" : "false") << '\n';
            }
            else if (cmd == "pause")
            {
                branch_paused = !branch_paused;
                audio.set_paused(rec_paused, branch_paused);
                audio.commit();
                std::cout << "rec_paused=" << (branch_paused ? "paused" : "resumed") << " (committed)\n";
            }
            else
            {
                print_help();
            }
        }

        // 正常退出：排空队列并在析构时回填所有 WAV 文件头长度
        std::cout << "Stopping engine...\n";
        audio.stop();
        return 0;
    }
    catch (const Error &error)
    {
        std::cerr << "Audio error (" << static_cast<int>(error.code()) << "): " << error.what() << '\n';
        return 1;
    }
    catch (const std::exception &ex)
    {
        std::cerr << "Error: " << ex.what() << '\n';
        return 1;
    }
}
