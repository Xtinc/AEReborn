#include "algorithm.h"

static void process_block(const void *input, void *output, size_t frames, void *user)
{
    struct algorithm *algo = user;
    /*
     * ae_create_dsp 配置输入和输出的声道数，两端共用 DSP_FORMAT 指定的交错 PCM 格式。
     * 每个采样点占 B 字节。AE_S16LE 占 2 字节，AE_S24_3LE 占 3 字节，
     * AE_S24LE、AE_S32LE 和 AE_F32LE 均占 4 字节。请按所选格式解读和写入样本。
     *
     * frames 是本次回调每个声道的采样点数。两个缓冲区仅在本次回调内有效。
     * input  只读，有效长度为 frames * DSP_INPUT_CHANNELS * B 字节。
     * output 已清零，最多写入 frames * DSP_OUTPUT_CHANNELS * B 字节。
     * 对应缓冲区的声道数为 C 时，第 i 帧第 ch 路的字节偏移为 (i * C + ch) * B，
     * 其中 0 <= i < frames，0 <= ch < C。
     *
     * 例如 48 kHz、30 ms、AE_S16LE 时，1440 帧的 8 路输入占 23040 字节
     * （USB 1–6、左参考、右参考），单声道输出占 2880 字节。
     */
    (void)input;
    (void)output;
    (void)frames;
    (void)algo;
}

ae_status algorithm_create(ae_center *audio, struct algorithm *algo, ae_node *out)
{
    /* 在此初始化厂商算法，将句柄保存到 algo->handle。 */
    return ae_create_dsp(audio, DSP_NAME, SAMPLE_RATE_HZ, DSP_INPUT_CHANNELS, DSP_OUTPUT_CHANNELS,
                         DSP_FORMAT, DSP_PERIOD_MULTIPLIER, process_block, algo, out);
}

void algorithm_close(struct algorithm *algo)
{
    /* 在此调用厂商的释放接口。启动失败时，algo->handle 可能为 NULL。 */
    (void)algo;
}
